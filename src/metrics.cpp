#include "metrics.hpp"

#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <iphlpapi.h>
#include <netioapi.h>
#include <pdh.h>
#include <pdhmsg.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cwctype>
#include <limits>
#include <map>
#include <mutex>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace sysdash {
namespace {

using SteadyClock = std::chrono::steady_clock;

struct NetworkSample {
    double downloadMBps{-1.0};
    double receiveCapacityMBps{-1.0};
};

std::uint64_t FileTimeValue(const FILETIME& value) noexcept {
    ULARGE_INTEGER combined{};
    combined.LowPart = value.dwLowDateTime;
    combined.HighPart = value.dwHighDateTime;
    return combined.QuadPart;
}

std::wstring Lowercase(std::wstring value) {
    std::transform(value.begin(), value.end(), value.begin(),
        [](wchar_t character) { return static_cast<wchar_t>(std::towlower(character)); });
    return value;
}

bool HasVirtualAdapterMarker(const MIB_IF_ROW2& row) {
    std::wstring identity(row.Alias);
    identity.push_back(L' ');
    identity += row.Description;
    identity = Lowercase(std::move(identity));

    static constexpr std::wstring_view markers[] = {
        L"virtual", L"vpn", L"tunnel", L"loopback", L"hyper-v", L"hyperv",
        L"vethernet", L"wsl", L"tap-windows", L"wireguard", L"tailscale",
        L"zerotier", L"npcap", L"vmware", L"virtualbox"
    };
    return std::any_of(std::begin(markers), std::end(markers),
        [&identity](std::wstring_view marker) { return identity.find(marker) != std::wstring::npos; });
}

bool IsConnectedPhysicalAdapter(const MIB_IF_ROW2& row) {
    if (!row.InterfaceAndOperStatusFlags.HardwareInterface ||
        row.OperStatus != IfOperStatusUp ||
        row.AdminStatus != NET_IF_ADMIN_STATUS_UP ||
        row.InterfaceAndOperStatusFlags.NotMediaConnected ||
        row.Type == IF_TYPE_SOFTWARE_LOOPBACK ||
        row.Type == IF_TYPE_TUNNEL) {
        return false;
    }

    return !HasVirtualAdapterMarker(row);
}

std::wstring EngineIdentity(std::wstring_view instance) {
    // GPU Engine instances commonly look like:
    // pid_1234_luid_0x00000000_0x0000_phys_0_eng_0_engtype_3D
    // The process prefix changes for each client; the LUID and engine suffix
    // identify the physical engine whose process counters should be combined.
    constexpr std::wstring_view luidMarker = L"_luid_";
    const auto luid = instance.find(luidMarker);
    if (luid != std::wstring_view::npos) {
        return std::wstring(instance.substr(luid + 1));
    }
    return std::wstring(instance);
}

} // namespace

struct MetricsCollector::State {
    struct CpuBaseline {
        std::uint64_t idle{};
        std::uint64_t kernel{};
        std::uint64_t user{};
        bool valid{};
    } cpu;

    struct NetworkBaseline {
        std::uint64_t octets{};
        SteadyClock::time_point sampledAt{};
    };

    PDH_HQUERY gpuQuery{};
    PDH_HCOUNTER gpuCounter{};
    SteadyClock::time_point gpuRetryAt{};
    bool gpuPrimed{};
    std::map<std::uint64_t, NetworkBaseline> network;
    SteadyClock::time_point gpuSampledAt{};
    SteadyClock::time_point networkSampledAt{};
    double latestGpuPercent{-1.0};
    double latestDownloadMBps{-1.0};
    double latestDownloadCapacityMBps{-1.0};
    std::mutex sampleMutex;

    ~State() {
        CloseGpuQuery();
    }

    void CloseGpuQuery() noexcept {
        gpuCounter = nullptr;
        gpuPrimed = false;
        if (gpuQuery) {
            PdhCloseQuery(gpuQuery);
            gpuQuery = nullptr;
        }
    }

    bool OpenGpuQuery(SteadyClock::time_point now) {
        CloseGpuQuery();
        // Some systems do not publish the GPU Engine provider (for example,
        // certain virtual machines). Avoid retrying the full PDH setup every
        // sampling tick when the provider or counter is missing.
        gpuRetryAt = now + std::chrono::seconds(30);

        if (PdhOpenQueryW(nullptr, 0, &gpuQuery) != ERROR_SUCCESS) {
            return false;
        }
        // PdhAddEnglishCounterW translates this path on localized Windows.
        // The wildcard counter remains live, while the formatted-array API
        // reports whichever process/engine instances exist at each sample.
        if (PdhAddEnglishCounterW(gpuQuery,
                L"\\GPU Engine(*)\\Utilization Percentage",
                0, &gpuCounter) != ERROR_SUCCESS) {
            CloseGpuQuery();
            return false;
        }

        // Prime rate-based PDH counters. Do not immediately collect again in
        // this same sample: it would produce a near-zero measurement window.
        if (PdhCollectQueryData(gpuQuery) != ERROR_SUCCESS) {
            CloseGpuQuery();
            return false;
        }

        gpuPrimed = true;
        gpuRetryAt = SteadyClock::time_point{};
        return true;
    }

    double SampleCpu() {
        FILETIME idleTime{};
        FILETIME kernelTime{};
        FILETIME userTime{};
        if (!GetSystemTimes(&idleTime, &kernelTime, &userTime)) {
            cpu.valid = false;
            return -1.0;
        }

        const CpuBaseline current{
            FileTimeValue(idleTime),
            FileTimeValue(kernelTime),
            FileTimeValue(userTime),
            true
        };
        if (!cpu.valid || current.idle < cpu.idle || current.kernel < cpu.kernel || current.user < cpu.user) {
            cpu = current;
            return -1.0;
        }

        const std::uint64_t idleDelta = current.idle - cpu.idle;
        const std::uint64_t kernelDelta = current.kernel - cpu.kernel;
        const std::uint64_t userDelta = current.user - cpu.user;
        cpu = current;

        // Kernel time includes idle time. Guard malformed counter deltas and
        // zero-length samples before dividing.
        if (kernelDelta > UINT64_MAX - userDelta) {
            return -1.0;
        }
        const std::uint64_t totalDelta = kernelDelta + userDelta;
        if (totalDelta == 0 || idleDelta > totalDelta) {
            return -1.0;
        }

        const double busy = 100.0 * static_cast<double>(totalDelta - idleDelta) /
            static_cast<double>(totalDelta);
        return std::clamp(busy, 0.0, 100.0);
    }

    void SampleMemory(MetricsSnapshot& result) const noexcept {
        MEMORYSTATUSEX memory{};
        memory.dwLength = sizeof(memory);
        if (!GlobalMemoryStatusEx(&memory)) {
            return;
        }
        result.memoryTotalBytes = memory.ullTotalPhys;
        result.availableMemoryBytes = memory.ullAvailPhys;
        result.memoryUsedBytes = memory.ullTotalPhys >= memory.ullAvailPhys
            ? memory.ullTotalPhys - memory.ullAvailPhys
            : 0;
    }

    double SampleGpu(SteadyClock::time_point now) {
        if (!gpuQuery) {
            if (now < gpuRetryAt || !OpenGpuQuery(now)) {
                return -1.0;
            }
            return -1.0;
        }
        if (PdhCollectQueryData(gpuQuery) != ERROR_SUCCESS) {
            CloseGpuQuery();
            gpuRetryAt = now + std::chrono::seconds(30);
            return -1.0;
        }
        if (!gpuPrimed) {
            gpuPrimed = true;
            return -1.0;
        }

        // The wildcard query keeps the process and engine instance set live.
        // Its result buffer can grow if a new process appears between the
        // sizing and retrieval calls, so retry the two-call pattern briefly.
        std::vector<std::byte> valuesBuffer;
        DWORD itemCount = 0;
        bool valuesReady = false;
        for (int attempt = 0; attempt < 3; ++attempt) {
            DWORD bufferSize = 0;
            PDH_STATUS status = PdhGetFormattedCounterArrayW(
                gpuCounter, PDH_FMT_DOUBLE, &bufferSize, &itemCount, nullptr);
            if (status != PDH_MORE_DATA && status != ERROR_SUCCESS) {
                return -1.0;
            }
            if (bufferSize == 0) {
                return -1.0;
            }

            valuesBuffer.resize(bufferSize);
            status = PdhGetFormattedCounterArrayW(
                gpuCounter, PDH_FMT_DOUBLE, &bufferSize, &itemCount,
                reinterpret_cast<PPDH_FMT_COUNTERVALUE_ITEM_W>(valuesBuffer.data()));
            if (status == ERROR_SUCCESS) {
                valuesReady = true;
                break;
            }
            if (status != PDH_MORE_DATA) {
                return -1.0;
            }
        }

        if (!valuesReady || itemCount == 0) {
            return -1.0;
        }

        const auto* values = reinterpret_cast<const PDH_FMT_COUNTERVALUE_ITEM_W*>(valuesBuffer.data());
        std::map<std::wstring, double> totalsByEngine;
        for (DWORD index = 0; index < itemCount; ++index) {
            const auto& value = values[index].FmtValue;
            if ((value.CStatus != PDH_CSTATUS_VALID_DATA && value.CStatus != PDH_CSTATUS_NEW_DATA) ||
                !std::isfinite(value.doubleValue) || value.doubleValue < 0.0) {
                continue;
            }
            const wchar_t* const instanceName = values[index].szName;
            if (instanceName == nullptr || *instanceName == L'\0') {
                continue;
            }
            totalsByEngine[EngineIdentity(instanceName)] += value.doubleValue;
        }
        if (totalsByEngine.empty()) {
            return -1.0;
        }

        double busiestEngine = 0.0;
        for (const auto& [engine, total] : totalsByEngine) {
            (void)engine;
            busiestEngine = std::max(busiestEngine, std::clamp(total, 0.0, 100.0));
        }
        return busiestEngine;
    }

    NetworkSample SampleNetwork(SteadyClock::time_point now) {
        MIB_IF_TABLE2* table = nullptr;
        const NETIO_STATUS tableStatus = GetIfTable2(&table);
        if (tableStatus != NO_ERROR || table == nullptr) {
            if (table != nullptr) {
                FreeMibTable(table);
            }
            network.clear();
            return {};
        }

        std::map<std::uint64_t, NetworkBaseline> next;
        double totalMegabytesPerSecond = 0.0;
        double connectedCapacityMBps = 0.0;
        double activeCapacityMBps = 0.0;
        std::size_t rateCount = 0;
        std::size_t activeAdapterCount = 0;
        bool activeCapacityUnknown = false;
        for (ULONG index = 0; index < table->NumEntries; ++index) {
            const MIB_IF_ROW2& row = table->Table[index];
            if (!IsConnectedPhysicalAdapter(row)) {
                continue;
            }

            const bool linkSpeedKnown = row.ReceiveLinkSpeed > 0 &&
                row.ReceiveLinkSpeed != (std::numeric_limits<ULONG64>::max)();
            const double linkCapacityMBps = linkSpeedKnown
                ? static_cast<double>(row.ReceiveLinkSpeed) / 8'000'000.0 : 0.0;
            if (linkCapacityMBps > 0.0) connectedCapacityMBps += linkCapacityMBps;

            const std::uint64_t identity = row.InterfaceLuid.Value;
            const auto previous = network.find(identity);
            NetworkBaseline current{row.InOctets, now};
            if (previous != network.end() && row.InOctets >= previous->second.octets) {
                const double elapsed = std::chrono::duration<double>(now - previous->second.sampledAt).count();
                if (elapsed > 0.0) {
                    const auto deltaBytes = row.InOctets - previous->second.octets;
                    totalMegabytesPerSecond += static_cast<double>(deltaBytes) / elapsed / 1'000'000.0;
                    ++rateCount;
                    if (deltaBytes > 0) {
                        ++activeAdapterCount;
                        if (linkCapacityMBps > 0.0) activeCapacityMBps += linkCapacityMBps;
                        else activeCapacityUnknown = true;
                    }
                }
            }
            next.emplace(identity, current);
        }
        FreeMibTable(table);

        network.swap(next);
        if (network.empty()) {
            return {0.0, 0.0};
        }
        const double capacity = activeAdapterCount == 0
            ? connectedCapacityMBps
            : activeCapacityUnknown ? -1.0 : activeCapacityMBps;
        const double validCapacity = capacity > 0.0 ? capacity : -1.0;
        return {rateCount == 0 ? -1.0 : totalMegabytesPerSecond, validCapacity};
    }
};

MetricsCollector::MetricsCollector() : state_(std::make_unique<State>()) {}
MetricsCollector::~MetricsCollector() = default;

MetricsSnapshot MetricsCollector::Sample() {
    std::lock_guard<std::mutex> lock(state_->sampleMutex);
    MetricsSnapshot result{};
    const auto now = SteadyClock::now();
    result.cpuPercent = state_->SampleCpu();
    state_->SampleMemory(result);
    if (state_->gpuSampledAt.time_since_epoch().count() == 0 ||
        now - state_->gpuSampledAt >= std::chrono::seconds(1)) {
        state_->latestGpuPercent = state_->SampleGpu(now);
        state_->gpuSampledAt = now;
    }
    if (state_->networkSampledAt.time_since_epoch().count() == 0 ||
        now - state_->networkSampledAt >= std::chrono::seconds(1)) {
        const NetworkSample network = state_->SampleNetwork(now);
        state_->latestDownloadMBps = network.downloadMBps;
        state_->latestDownloadCapacityMBps = network.receiveCapacityMBps;
        state_->networkSampledAt = now;
    }
    result.gpuPercent = state_->latestGpuPercent;
    result.downloadMBps = state_->latestDownloadMBps;
    result.downloadCapacityMBps = state_->latestDownloadCapacityMBps;
    return result;
}

} // namespace sysdash
