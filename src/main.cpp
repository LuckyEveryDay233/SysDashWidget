#include "memory_optimizer.hpp"
#include "metrics.hpp"
#include "renderer.hpp"
#include "chart_motion.hpp"
#include "settings.hpp"
#include "window_shell.hpp"
#include "widget_layout.hpp"
#include "desktop_layer.hpp"

#include <windows.h>
#include <objbase.h>
#include <shellapi.h>

#include <array>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <limits>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace {

constexpr int kExportArgumentError = 2;
constexpr int kComInitializationError = 3;
constexpr int kExportError = 4;

struct CommandLine final {
    std::vector<std::wstring> arguments;

    explicit CommandLine() {
        int count = 0;
        LPWSTR* values = CommandLineToArgvW(GetCommandLineW(), &count);
        if (!values) return;
        arguments.reserve(static_cast<std::size_t>(count));
        for (int index = 0; index < count; ++index) arguments.emplace_back(values[index]);
        LocalFree(values);
    }
};

bool VerifyChartMotion() {
    sysdash::HistoryTimeline timeline;
    timeline.Push({10.0, 20.0, 30.0, 40.0}, 0);
    timeline.Push({11.0, 21.0, 31.0, 41.0}, 250);
    if (timeline.Count() != 1 || timeline.Values()[0].back() != 11.0) return false;
    timeline.Push({12.0, 22.0, 32.0, 42.0}, 1000);
    if (timeline.Count() != 2 || timeline.Values()[0][10] != 11.0) return false;
    timeline.Push({13.0, 23.0, 33.0, 43.0}, 4000);
    if (timeline.Count() != 5 || timeline.Values()[0][8] != 12.0 ||
        timeline.Values()[0][9] != -1.0 || timeline.Values()[0][10] != -1.0) return false;
    timeline.Push({0.0, 0.0, 0.0, 0.0}, 20000);
    if (timeline.Count() != 12 || timeline.Values()[0][10] != -1.0 ||
        timeline.Values()[0].back() != 0.0) return false;

    sysdash::MetricHistory raw{};
    for (auto& row : raw) row.fill(-1.0);
    raw[0].back() = 10.0;
    sysdash::ChartAnimation once, jittered;
    (void)once.Advance(raw, 0);
    (void)jittered.Advance(raw, 0);
    raw[0].back() = 90.0;
    (void)once.Advance(raw, 1);
    (void)jittered.Advance(raw, 1);
    const double midpoint = once.Advance(raw, 34)[0].back();
    (void)jittered.Advance(raw, 12);
    (void)jittered.Advance(raw, 23);
    const double sameTime = jittered.Advance(raw, 34)[0].back();
    if (midpoint <= 10.0 || midpoint >= 90.0 || std::abs(midpoint - sameTime) > 1e-9 ||
        !once.Moving() || raw[0].back() != 90.0) return false;
    if (once.Advance(raw, 2000)[0].back() != 90.0 || once.Moving()) return false;
    raw[0].back() = -1.0;
    if (once.Advance(raw, 2033)[0].back() != -1.0 || once.Moving()) return false;
    raw[0].back() = 0.0;
    if (once.Advance(raw, 2066)[0].back() != 0.0 || once.Moving()) return false;
    if (once.Advance(raw, 3000)[0].back() != 0.0) return false;
    raw[0].back() = 50.0;
    if (once.Advance(raw, 3001, true)[0].back() != 50.0 || once.Moving()) return false;
    raw[0].back() = 80.0;
    once.ResumeAt(1000000);
    const double resumedStart = once.Advance(raw, 1000000)[0].back();
    const double resumedMiddle = once.Advance(raw, 1000050)[0].back();
    if (resumedStart != 50.0 || resumedMiddle <= resumedStart || resumedMiddle >= 80.0 ||
        !once.Moving() || raw[0].back() != 80.0) return false;

    const double lowNetworkRing = sysdash::NetworkRingFraction(0.3, 12.5);
    const double slowLinkRing = sysdash::NetworkRingFraction(0.3, 1.25);
    if (sysdash::NetworkRingFraction(0.0, 12.5) != 0.0 ||
        sysdash::NetworkRingFraction(-1.0, 12.5) != 0.0 ||
        sysdash::NetworkRingFraction(0.3, -1.0) != 0.0 ||
        sysdash::NetworkRingFraction(0.3, std::numeric_limits<double>::quiet_NaN()) != 0.0 ||
        lowNetworkRing < 0.0239 || lowNetworkRing > 0.0241 ||
        slowLinkRing < 0.239 || slowLinkRing > 0.241 ||
        !(slowLinkRing > lowNetworkRing) ||
        sysdash::NetworkRingFraction(12.5, 12.5) != 1.0 ||
        sysdash::NetworkRingFraction(1000.0, 12.5) != 1.0) return false;

    sysdash::WaveTrace wave;
    wave.Push({10.0, 20.0, 30.0, 40.0}, 740);
    wave.Push({90.0, 20.0, 30.0, 40.0}, 990);
    wave.now = 1020;
    const double priorX = wave.Position(990);
    wave.Push({10.0, 20.0, 30.0, 40.0}, 1240);
    if (wave.count != 3 || wave.samples[1].values[0] != 90.0 ||
        wave.Position(990) >= priorX || wave.Position(1240) != 1.0 ||
        std::abs(wave.Position(990) - (1.0 - 250.0 / 12000.0)) > 1e-9) return false;
    return true;
}

double MemoryPercent(const sysdash::MetricsSnapshot& sample) noexcept {
    if (sample.memoryTotalBytes == 0) return -1.0;
    return 100.0 * static_cast<double>(sample.memoryUsedBytes) /
        static_cast<double>(sample.memoryTotalBytes);
}

bool VerifyNetworkDisplay() {
    using Unit = sysdash::NetworkRateUnit;
    auto unit = Unit::BytesPerSecond;
    const auto expect = [&](double mbps, const wchar_t* value, const wchar_t* suffix, Unit next) {
        const auto display = sysdash::FormatNetworkRate(mbps, unit);
        return display.value == value && display.suffix == suffix && unit == next;
    };

    return expect(-1.0, L"--", L"", Unit::BytesPerSecond) &&
        expect(0.0, L"0", L"B/s", Unit::BytesPerSecond) &&
        expect(0.0000005, L"<1", L"B/s", Unit::BytesPerSecond) &&
        expect(0.000528, L"528", L"B/s", Unit::BytesPerSecond) &&
        expect(0.000999, L"999", L"B/s", Unit::BytesPerSecond) &&
        expect(0.001, L"1.0", L"KB/s", Unit::KilobytesPerSecond) &&
        expect(0.00095, L"0.95", L"KB/s", Unit::KilobytesPerSecond) &&
        expect(0.000949, L"949", L"B/s", Unit::BytesPerSecond) &&
        expect(0.0036, L"3.6", L"KB/s", Unit::KilobytesPerSecond) &&
        expect(0.0285, L"28.5", L"KB/s", Unit::KilobytesPerSecond) &&
        expect(0.386, L"386", L"KB/s", Unit::KilobytesPerSecond) &&
        expect(0.999, L"999", L"KB/s", Unit::KilobytesPerSecond) &&
        expect(1.0, L"1.00", L"MB/s", Unit::MegabytesPerSecond) &&
        expect(1.28, L"1.28", L"MB/s", Unit::MegabytesPerSecond) &&
        expect(12.56, L"12.6", L"MB/s", Unit::MegabytesPerSecond) &&
        expect(-1.0, L"--", L"", Unit::MegabytesPerSecond) &&
        expect(std::numeric_limits<double>::quiet_NaN(), L"--", L"", Unit::MegabytesPerSecond) &&
        expect(std::numeric_limits<double>::infinity(), L"--", L"", Unit::MegabytesPerSecond) &&
        expect(0.95, L"0.95", L"MB/s", Unit::MegabytesPerSecond) &&
        expect(0.949, L"949", L"KB/s", Unit::KilobytesPerSecond) &&
        expect(1.28, L"1.28", L"MB/s", Unit::MegabytesPerSecond) &&
        expect(0.000528, L"528", L"B/s", Unit::BytesPerSecond) &&
        expect(1.28, L"1.28", L"MB/s", Unit::MegabytesPerSecond) &&
        expect(0.0, L"0", L"B/s", Unit::BytesPerSecond);
}

int ExportCurrentMetrics(const std::wstring& path, bool diagnostics) {
    sysdash::MetricsCollector collector;
    sysdash::MetricHistory history{};
    sysdash::WaveTrace wave;
    const auto epoch = std::chrono::steady_clock::now();
    sysdash::MetricsSnapshot latest{};
    std::ofstream samples;
    std::filesystem::path destination(path);
    if (diagnostics) {
        std::filesystem::create_directories(destination);
        samples.open(destination / L"metrics.csv", std::ios::trunc);
        if (!samples) return kExportError;
        samples << "sample,cpu_percent,memory_used_bytes,memory_total_bytes,available_memory_bytes,gpu_percent,download_MBps,receive_link_capacity_MBps\n";
        samples << std::fixed << std::setprecision(4);
    }

    for (std::size_t index = 0; index < history.front().size(); ++index) {
        latest = collector.Sample();
        history[0][index] = latest.cpuPercent;
        history[1][index] = MemoryPercent(latest);
        history[2][index] = latest.gpuPercent;
        history[3][index] = latest.downloadMBps;
        wave.Push({history[0][index], history[1][index], history[2][index], history[3][index]},
            static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::milliseconds>(
                std::chrono::steady_clock::now() - epoch).count()));
        if (diagnostics) {
            samples << index << ',' << latest.cpuPercent << ',' << latest.memoryUsedBytes << ','
                << latest.memoryTotalBytes << ',' << latest.availableMemoryBytes << ','
                << latest.gpuPercent << ',' << latest.downloadMBps << ','
                << latest.downloadCapacityMBps << '\n';
            const auto percentValid = [](double value) {
                return std::isfinite(value) && (value == -1.0 || (value >= 0.0 && value <= 100.0));
            };
            if (!percentValid(latest.cpuPercent) || !percentValid(latest.gpuPercent) ||
                latest.memoryTotalBytes == 0 ||
                latest.memoryUsedBytes > latest.memoryTotalBytes ||
                latest.availableMemoryBytes != latest.memoryTotalBytes - latest.memoryUsedBytes ||
                !std::isfinite(latest.downloadMBps) ||
                (latest.downloadMBps < 0.0 && latest.downloadMBps != -1.0) ||
                !std::isfinite(latest.downloadCapacityMBps) ||
                (latest.downloadCapacityMBps < 0.0 && latest.downloadCapacityMBps != -1.0)) {
                return 5;
            }
        }
        if (index + 1 < history.front().size()) {
            std::this_thread::sleep_for(std::chrono::seconds(1));
        }
    }

    sysdash::Renderer renderer;
    sysdash::Settings settings{};
    if (diagnostics) {
        static constexpr sysdash::ChartStyle charts[] = {
            sysdash::ChartStyle::Bars, sysdash::ChartStyle::Donut, sysdash::ChartStyle::Wave
        };
        for (int theme = 0; theme < 3; ++theme) {
            settings.colorTheme = theme == 0 ? sysdash::ColorTheme::Daylight
                : theme == 1 ? sysdash::ColorTheme::Midnight : sysdash::ColorTheme::System;
            for (std::size_t chart = 0; chart < std::size(charts); ++chart) {
                settings.chartStyle = charts[chart];
                const auto fileName = L"widget-" + std::to_wstring(chart) + L"-" +
                    std::to_wstring(theme) + L".png";
                if (!renderer.ExportPng((destination / fileName).wstring(), settings, latest,
                    history, history.front().size(), false, L"", false, &wave)) {
                    return kExportError;
                }
            }
        }
        settings.chartStyle = sysdash::ChartStyle::Bars;
        settings.colorTheme = sysdash::ColorTheme::Daylight;
        if (!renderer.ExportPng((destination / L"widget-memory-busy.png").wstring(), settings, latest,
            history, history.front().size(), true, L"请求授权…") ||
            !renderer.ExportPng((destination / L"widget-memory-complete.png").wstring(), settings, latest,
                history, history.front().size(), false, L"完成 +128 MB") ||
            !renderer.ExportPng((destination / L"widget-memory-hover.png").wstring(), settings, latest,
                history, history.front().size(), false, L"", true)) {
            return kExportError;
        }

        // Render the actual last sample so the RAM preview reflects this machine.
        if (!renderer.ExportPng((destination / L"widget-ram-current-sample.png").wstring(), settings,
            latest, history, history.front().size(), false, L"")) {
            return kExportError;
        }

        // Exercise the same readout as the live widget at deterministic rates.
        // Use a copy so neither the measured CSV nor the captured history changes.
        const std::array<std::pair<const wchar_t*, double>, 6> networkExamples{{
            {L"idle", 0.0}, {L"bytes", 0.000528}, {L"kilobytes", 0.3},
            {L"megabytes", 1.28}, {L"wide", 125000.0}, {L"missing", -1.0},
        }};
        auto example = latest;
        settings.chartStyle = sysdash::ChartStyle::Wave;
        settings.colorTheme = sysdash::ColorTheme::Daylight;
        for (const auto& [name, rate] : networkExamples) {
            example.downloadMBps = rate;
            const auto fileName = std::wstring(L"widget-net-") + name + L".png";
            if (!renderer.ExportPng((destination / fileName).wstring(), settings, example,
                history, history.front().size(), false, L"", false, &wave)) {
                return kExportError;
            }
        }
        settings.chartStyle = sysdash::ChartStyle::Donut;
        auto ringHistory = history;
        example.downloadMBps = 0.3;
        example.downloadCapacityMBps = 12.5;
        ringHistory[3].back() = 0.3;
        if (!renderer.ExportPng((destination / L"widget-net-ring-300kb-100mbps.png").wstring(), settings,
            example, ringHistory, ringHistory.front().size(), false, L"", false, &wave)) {
            return kExportError;
        }
        example.downloadMBps = 12.5;
        example.downloadCapacityMBps = 12.5;
        ringHistory[3].back() = 12.5;
        if (!renderer.ExportPng((destination / L"widget-net-ring-full-link.png").wstring(), settings,
            example, ringHistory, ringHistory.front().size(), false, L"", false, &wave)) {
            return kExportError;
        }
        return samples.good() ? 0 : kExportError;
    }
    return renderer.ExportPng(path, settings, latest, history, history.front().size(),
        false, L"") ? 0 : kExportError;
}

} // namespace

int WINAPI wWinMain(HINSTANCE instance, HINSTANCE, PWSTR, int) {
    // The elevated helper must exit before COM, settings, tray, or window setup.
    if (const auto helperExit = sysdash::RunElevatedMemoryHelperIfRequested()) {
        return *helperExit;
    }

    const CommandLine commandLine;
    const HRESULT comResult = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    const bool ownsComApartment = SUCCEEDED(comResult);
    if (FAILED(comResult) && comResult != RPC_E_CHANGED_MODE) {
        return kComInitializationError;
    }
    struct ComApartment final {
        bool initialized;
        ~ComApartment() { if (initialized) CoUninitialize(); }
    } comApartment{ownsComApartment};

    if (commandLine.arguments.size() >= 2 && (commandLine.arguments[1] == L"--export-png" ||
        commandLine.arguments[1] == L"--diagnose")) {
        if (commandLine.arguments.size() != 3 || commandLine.arguments[2].empty()) {
            return kExportArgumentError;
        }
        try {
            return ExportCurrentMetrics(commandLine.arguments[2], commandLine.arguments[1] == L"--diagnose");
        } catch (...) {
            return kExportError;
        }
    }

    if (commandLine.arguments.size() == 2 && commandLine.arguments[1] == L"--chart-motion-test") {
        return VerifyChartMotion() ? 0 : 6;
    }

    if (commandLine.arguments.size() == 2 && commandLine.arguments[1] == L"--network-display-test") {
        return VerifyNetworkDisplay() ? 0 : 6;
    }

    if (commandLine.arguments.size() == 2 && commandLine.arguments[1] == L"--settings-compatibility-test") {
        return sysdash::SettingsStore::VerifyLegacySettingsCompatibility() ? 0 : 6;
    }

    if (commandLine.arguments.size() == 2 && commandLine.arguments[1] == L"--desktop-layer-test") {
        const bool policy = sysdash::desktop_layer::VerifyPolicy();
        std::wstring diagnostic;
        const bool placement = sysdash::desktop_layer::VerifyHiddenPlacement(instance, &diagnostic);
        std::error_code error;
        std::filesystem::create_directories(L"out/verification", error);
        std::wofstream report(L"out/verification/desktop-layer.txt");
        report << L"Policy: " << policy << L"\nPlacement: " << placement << L"\n" << diagnostic;
        return policy && placement ? 0 : 10;
    }

    if (commandLine.arguments.size() == 3 && commandLine.arguments[1] == L"--settings-ui-test" &&
        !commandLine.arguments[2].empty()) {
        sysdash::WindowShell shell;
        if (!shell.Create(instance, sysdash::Settings{}, true, 2500)) return 7;
        return shell.VerifySettingsUi(commandLine.arguments[2]) ? 0 : 9;
    }

    if (commandLine.arguments.size() == 2 && commandLine.arguments[1] == L"--memory-ui-test") {
        sysdash::Settings settings{};
        settings.desktopPinned = true;
        settings.clickThrough = true;
        sysdash::WindowShell shell;
        if (!shell.Create(instance, settings, true, 2500)) return 7;
        return shell.VerifyMemoryOptimizationUi() ? 0 : 8;
    }

    const bool hiddenPerformanceTest = commandLine.arguments.size() == 3 &&
        commandLine.arguments[1] == L"--hidden-performance-test";
    const bool hiddenSmokeTest = hiddenPerformanceTest || (commandLine.arguments.size() == 2 &&
        commandLine.arguments[1] == L"--hidden-smoke-test");
    if (commandLine.arguments.size() > 1 && !hiddenSmokeTest) {
        return kExportArgumentError;
    }

    sysdash::Settings settings = hiddenSmokeTest
        ? sysdash::Settings{}
        : sysdash::SettingsStore::Load();
    if (hiddenPerformanceTest) {
        const std::wstring& style = commandLine.arguments[2];
        if (style == L"bars") settings.chartStyle = sysdash::ChartStyle::Bars;
        else if (style == L"ring") settings.chartStyle = sysdash::ChartStyle::Donut;
        else if (style == L"wave") settings.chartStyle = sysdash::ChartStyle::Wave;
        else return kExportArgumentError;
    }
    sysdash::WindowShell shell;
    if (!shell.Create(instance, settings, hiddenSmokeTest, hiddenPerformanceTest ? 23000U : 2500U)) {
        return 1;
    }
    return shell.Run() ? 0 : 1;
}
