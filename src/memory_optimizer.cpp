/*
 * Adapted from PCL-CE v2.14.6 PCL.Core memory optimization code.
 * Copyright 2025 PCL Community.
 * SysDashWidget changes: C++ implementation, IPC/UAC helper, validation, and error handling.
 * Licensed under the Apache License, Version 2.0; see LICENSE-APACHE.
 */

#include "memory_optimizer.hpp"

#include <windows.h>
#include <shellapi.h>
#include <sddl.h>
#include <bcrypt.h>
#include <processthreadsapi.h>
#include <memoryapi.h>
#include <winternl.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cwchar>
#include <iterator>
#include <string>
#include <string_view>
#include <type_traits>
#include <vector>

namespace sysdash {
namespace {

constexpr wchar_t kHelperFlag[] = L"--elevated-memory-helper";
constexpr DWORD kHelperTimeoutMs = 120000;
constexpr ULONG kSystemMemoryListInformation = 80;
constexpr ULONG kSystemFileCacheInformationEx = 81;
constexpr ULONG kSystemCombinePhysicalMemoryInformation = 130;
constexpr ULONG kSystemRegistryReconciliationInformation = 155;
constexpr LONG kStatusNotImplemented = static_cast<LONG>(0xC0000002L);
constexpr LONG kStatusInvalidInfoClass = static_cast<LONG>(0xC0000003L);
constexpr LONG kStatusNotSupported = static_cast<LONG>(0xC00000BBL);

using NtSetSystemInformationFn = LONG(NTAPI*)(ULONG, PVOID, ULONG);
using RtlAdjustPrivilegeFn = LONG(NTAPI*)(ULONG, BOOLEAN, BOOLEAN, PBOOLEAN);
using RtlNtStatusToDosErrorFn = ULONG(NTAPI*)(LONG);

struct FileCacheInformationEx {
    SIZE_T currentSize{};
    SIZE_T peakSize{};
    ULONG pageFaultCount{};
    SIZE_T minimumWorkingSet{};
    SIZE_T maximumWorkingSet{};
    SIZE_T currentSizeIncludingTransitionInPages{};
    SIZE_T peakSizeIncludingTransitionInPages{};
    ULONG transitionRepurposeCount{};
    ULONG flags{};
};

static_assert(sizeof(void*) == 8, "The memory helper supports x64 builds only.");
static_assert(sizeof(FileCacheInformationEx) == 64);
static_assert(offsetof(FileCacheInformationEx, minimumWorkingSet) == 24);
static_assert(offsetof(FileCacheInformationEx, flags) == 60);

struct CombinePhysicalMemoryInformationEx {
    HANDLE handle{};
    SIZE_T pagesCombined{};
    ULONG flags{};
};

struct WireAction {
    std::uint32_t action{};
    std::uint32_t status{};
    std::int32_t ntStatus{};
    std::uint32_t win32Error{};
};

struct WireResult {
    std::uint32_t magic{0x4D445953}; // SYDM
    std::uint32_t version{1};
    std::uint32_t outcome{};
    std::uint32_t flags{};
    std::uint64_t beforeAvailableBytes{};
    std::uint64_t afterAvailableBytes{};
    std::uint64_t positiveDeltaBytes{};
    std::uint32_t win32Error{};
    std::uint32_t reserved{};
    WireAction actions[7]{};
};

static_assert(std::is_trivially_copyable_v<WireResult>);
static_assert(sizeof(WireResult) == 160);

class Handle final {
public:
    explicit Handle(HANDLE value = nullptr) noexcept : value_(value) {}
    ~Handle() { if (value_ && value_ != INVALID_HANDLE_VALUE) CloseHandle(value_); }
    Handle(const Handle&) = delete;
    Handle& operator=(const Handle&) = delete;
    Handle(Handle&& other) noexcept : value_(other.release()) {}
    Handle& operator=(Handle&& other) noexcept {
        if (this != &other) {
            if (value_ && value_ != INVALID_HANDLE_VALUE) CloseHandle(value_);
            value_ = other.release();
        }
        return *this;
    }
    HANDLE get() const noexcept { return value_; }
    HANDLE release() noexcept { HANDLE result = value_; value_ = nullptr; return result; }
private:
    HANDLE value_;
};

class LocalMemory final {
public:
    explicit LocalMemory(HLOCAL value = nullptr) noexcept : value_(value) {}
    ~LocalMemory() { if (value_) LocalFree(value_); }
    LocalMemory(const LocalMemory&) = delete;
    LocalMemory& operator=(const LocalMemory&) = delete;
    HLOCAL get() const noexcept { return value_; }
private:
    HLOCAL value_;
};

class Module final {
public:
    explicit Module(HMODULE value = nullptr) noexcept : value_(value) {}
    ~Module() { if (value_) FreeLibrary(value_); }
    Module(const Module&) = delete;
    Module& operator=(const Module&) = delete;
    HMODULE get() const noexcept { return value_; }
private:
    HMODULE value_;
};

bool GetAvailableMemory(std::uint64_t& available) noexcept {
    MEMORYSTATUSEX status{};
    status.dwLength = sizeof(status);
    if (!GlobalMemoryStatusEx(&status)) return false;
    available = status.ullAvailPhys;
    return true;
}

std::wstring CurrentExecutablePath() {
    std::wstring path(32768, L'\0');
    const DWORD length = GetModuleFileNameW(nullptr, path.data(), static_cast<DWORD>(path.size()));
    if (!length || length >= path.size()) return {};
    path.resize(length);
    return path;
}

std::wstring ProcessImagePath(DWORD processId) {
    Handle process(OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, processId));
    if (!process.get()) return {};
    std::wstring path(32768, L'\0');
    DWORD length = static_cast<DWORD>(path.size());
    if (!QueryFullProcessImageNameW(process.get(), 0, path.data(), &length)) return {};
    path.resize(length);
    return path;
}

bool EqualPathInsensitive(std::wstring left, std::wstring right) {
    const auto lower = [](wchar_t ch) { return static_cast<wchar_t>(towlower(ch)); };
    std::transform(left.begin(), left.end(), left.begin(), lower);
    std::transform(right.begin(), right.end(), right.begin(), lower);
    return left == right;
}

bool RandomHex(std::size_t byteCount, std::wstring& output) {
    std::vector<UCHAR> bytes(byteCount);
    if (BCryptGenRandom(nullptr, bytes.data(), static_cast<ULONG>(bytes.size()), BCRYPT_USE_SYSTEM_PREFERRED_RNG) < 0) return false;
    static constexpr wchar_t hex[] = L"0123456789abcdef";
    output.clear();
    output.reserve(byteCount * 2);
    for (UCHAR byte : bytes) {
        output.push_back(hex[(byte >> 4) & 0x0f]);
        output.push_back(hex[byte & 0x0f]);
    }
    return true;
}

bool GetCurrentUserSidString(std::wstring& sidString) {
    Handle token;
    HANDLE rawToken = nullptr;
    if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &rawToken)) return false;
    token = Handle(rawToken);
    DWORD needed = 0;
    GetTokenInformation(token.get(), TokenUser, nullptr, 0, &needed);
    if (!needed) return false;
    std::vector<std::byte> storage(needed);
    if (!GetTokenInformation(token.get(), TokenUser, storage.data(), needed, &needed)) return false;
    const auto* user = reinterpret_cast<const TOKEN_USER*>(storage.data());
    LPWSTR text = nullptr;
    if (!ConvertSidToStringSidW(user->User.Sid, &text)) return false;
    LocalMemory textOwner(text);
    sidString.assign(text);
    return true;
}

bool WriteExact(HANDLE pipe, const void* buffer, DWORD bytes) noexcept {
    const auto* cursor = static_cast<const std::byte*>(buffer);
    DWORD total = 0;
    while (total < bytes) {
        DWORD written = 0;
        if (!WriteFile(pipe, cursor + total, bytes - total, &written, nullptr) || written == 0) return false;
        total += written;
    }
    return true;
}

bool ReadExact(HANDLE pipe, void* buffer, DWORD bytes) noexcept {
    auto* cursor = static_cast<std::byte*>(buffer);
    DWORD total = 0;
    while (total < bytes) {
        DWORD read = 0;
        if (!ReadFile(pipe, cursor + total, bytes - total, &read, nullptr) || read == 0) return false;
        total += read;
    }
    return true;
}

DWORD RemainingTime(ULONGLONG deadline) noexcept {
    const ULONGLONG now = GetTickCount64();
    return static_cast<DWORD>(std::min<ULONGLONG>(deadline > now ? deadline - now : 0, MAXDWORD));
}

// A server-side pipe operation must observe the same deadline as the helper
// process. PIPE_WAIT plus OVERLAPPED avoids the nonblocking-pipe polling mode.
bool FinishPipeOperation(HANDLE pipe, HANDLE process, OVERLAPPED& operation,
    ULONGLONG deadline, DWORD& transferred) noexcept {
    const HANDLE waits[]{operation.hEvent, process};
    const DWORD wait = WaitForMultipleObjects(2, waits, FALSE, RemainingTime(deadline));
    if (wait == WAIT_OBJECT_0) return GetOverlappedResult(pipe, &operation, &transferred, FALSE) != FALSE;
    const DWORD failure = wait == WAIT_TIMEOUT ? WAIT_TIMEOUT :
        wait == WAIT_OBJECT_0 + 1 ? ERROR_PROCESS_ABORTED : GetLastError();
    // Drain the cancellation before the stack-allocated OVERLAPPED is released.
    CancelIoEx(pipe, &operation);
    GetOverlappedResult(pipe, &operation, &transferred, TRUE);
    SetLastError(failure);
    return false;
}

bool ConnectPipe(HANDLE pipe, HANDLE process, ULONGLONG deadline) noexcept {
    Handle event(CreateEventW(nullptr, TRUE, FALSE, nullptr));
    if (!event.get()) return false;
    OVERLAPPED operation{};
    operation.hEvent = event.get();
    if (ConnectNamedPipe(pipe, &operation)) return true;
    const DWORD error = GetLastError();
    if (error == ERROR_PIPE_CONNECTED) return true;
    if (error != ERROR_IO_PENDING) return false;
    DWORD transferred = 0;
    return FinishPipeOperation(pipe, process, operation, deadline, transferred);
}

bool TransferExact(HANDLE pipe, HANDLE process, void* buffer, DWORD bytes,
    bool write, ULONGLONG deadline) noexcept {
    Handle event(CreateEventW(nullptr, TRUE, FALSE, nullptr));
    if (!event.get()) return false;
    auto* cursor = static_cast<std::byte*>(buffer);
    DWORD total = 0;
    while (total < bytes) {
        OVERLAPPED operation{};
        operation.hEvent = event.get();
        ResetEvent(event.get());
        DWORD transferred = 0;
        const BOOL complete = write ? WriteFile(pipe, cursor + total, bytes - total, &transferred, &operation) :
            ReadFile(pipe, cursor + total, bytes - total, &transferred, &operation);
        if (!complete) {
            if (GetLastError() != ERROR_IO_PENDING ||
                !FinishPipeOperation(pipe, process, operation, deadline, transferred)) return false;
        }
        if (!transferred) {
            SetLastError(ERROR_BROKEN_PIPE);
            return false;
        }
        total += transferred;
    }
    return true;
}

bool NtSuccess(LONG status) noexcept { return status >= 0; }

WireAction RunAction(MemoryAction action, NtSetSystemInformationFn setInformation, RtlNtStatusToDosErrorFn statusToError) noexcept {
    WireAction result{};
    result.action = static_cast<std::uint32_t>(action);
    if (!setInformation) {
        result.status = static_cast<std::uint32_t>(MemoryActionStatus::Unsupported);
        result.ntStatus = kStatusNotImplemented;
        return result;
    }

    LONG status = kStatusNotImplemented;
    switch (action) {
    case MemoryAction::EmptyWorkingSets:
    case MemoryAction::FlushModifiedList:
    case MemoryAction::PurgeStandbyList:
    case MemoryAction::PurgeLowPriorityStandbyList: {
        ULONG command = 0;
        switch (action) {
        case MemoryAction::EmptyWorkingSets: command = 2; break;
        case MemoryAction::FlushModifiedList: command = 3; break;
        case MemoryAction::PurgeStandbyList: command = 4; break;
        case MemoryAction::PurgeLowPriorityStandbyList: command = 5; break;
        default: break;
        }
        status = setInformation(kSystemMemoryListInformation, &command, sizeof(command));
        break;
    }
    case MemoryAction::FlushFileCache: {
        FileCacheInformationEx information{};
        information.minimumWorkingSet = static_cast<SIZE_T>(-1);
        information.maximumWorkingSet = static_cast<SIZE_T>(-1);
        status = setInformation(kSystemFileCacheInformationEx, &information, sizeof(information));
        break;
    }
    case MemoryAction::RegistryReconciliation:
        status = setInformation(kSystemRegistryReconciliationInformation, nullptr, 0);
        break;
    case MemoryAction::CombinePhysicalMemory: {
        CombinePhysicalMemoryInformationEx information{};
        status = setInformation(kSystemCombinePhysicalMemoryInformation, &information, sizeof(information));
        break;
    }
    default:
        result.status = static_cast<std::uint32_t>(MemoryActionStatus::Unsupported);
        result.ntStatus = kStatusInvalidInfoClass;
        return result;
    }

    result.ntStatus = status;
    if (NtSuccess(status)) {
        result.status = static_cast<std::uint32_t>(MemoryActionStatus::Succeeded);
    } else if (status == kStatusNotImplemented || status == kStatusInvalidInfoClass || status == kStatusNotSupported) {
        result.status = static_cast<std::uint32_t>(MemoryActionStatus::Unsupported);
    } else {
        result.status = static_cast<std::uint32_t>(MemoryActionStatus::Failed);
        result.win32Error = statusToError ? statusToError(status) : ERROR_GEN_FAILURE;
    }
    return result;
}

WireResult PerformActions() noexcept {
    WireResult result{};
    std::uint64_t before = 0;
    if (GetAvailableMemory(before)) {
        result.beforeAvailableBytes = before;
        result.flags |= 0x1;
    }

    HMODULE rawNtDll = LoadLibraryW(L"ntdll.dll");
    Module ntDll(rawNtDll);
    auto setInformation = ntDll.get() ? reinterpret_cast<NtSetSystemInformationFn>(GetProcAddress(ntDll.get(), "NtSetSystemInformation")) : nullptr;
    auto adjustPrivilege = ntDll.get() ? reinterpret_cast<RtlAdjustPrivilegeFn>(GetProcAddress(ntDll.get(), "RtlAdjustPrivilege")) : nullptr;
    auto statusToError = ntDll.get() ? reinterpret_cast<RtlNtStatusToDosErrorFn>(GetProcAddress(ntDll.get(), "RtlNtStatusToDosError")) : nullptr;
    if (adjustPrivilege) {
        BOOLEAN wasEnabled = FALSE;
        (void)adjustPrivilege(5, TRUE, FALSE, &wasEnabled);  // SeIncreaseQuotaPrivilege
        (void)adjustPrivilege(13, TRUE, FALSE, &wasEnabled); // SeProfileSingleProcessPrivilege
    }

    constexpr std::array<MemoryAction, 7> actions{
        MemoryAction::EmptyWorkingSets,
        MemoryAction::FlushFileCache,
        MemoryAction::FlushModifiedList,
        MemoryAction::PurgeStandbyList,
        MemoryAction::PurgeLowPriorityStandbyList,
        MemoryAction::RegistryReconciliation,
        MemoryAction::CombinePhysicalMemory,
    };
    for (std::size_t index = 0; index < actions.size(); ++index) result.actions[index] = RunAction(actions[index], setInformation, statusToError);

    std::uint64_t after = 0;
    if (GetAvailableMemory(after)) {
        result.afterAvailableBytes = after;
        result.flags |= 0x2;
    }
    result.positiveDeltaBytes = after > before ? after - before : 0;
    result.outcome = static_cast<std::uint32_t>(MemoryOptimizationOutcome::Completed);
    return result;
}

bool ParseHelperCommandLine(std::wstring& pipeName, std::wstring& nonce, DWORD& parentPid) {
    int count = 0;
    LocalMemory argsOwner(CommandLineToArgvW(GetCommandLineW(), &count));
    if (!argsOwner.get() || count != 5) return false;
    auto** args = reinterpret_cast<LPWSTR*>(argsOwner.get());
    if (std::wstring_view(args[1]) != kHelperFlag) return false;
    constexpr wchar_t pipePrefix[] = L"--pipe=";
    constexpr wchar_t noncePrefix[] = L"--nonce=";
    constexpr wchar_t parentPrefix[] = L"--parent=";
    auto strip = [](const wchar_t* value, const wchar_t* prefix, std::size_t size) -> std::wstring {
        return std::wstring_view(value).substr(0, size) == prefix ? std::wstring(value + size) : std::wstring{};
    };
    pipeName = strip(args[2], pipePrefix, std::size(pipePrefix) - 1);
    nonce = strip(args[3], noncePrefix, std::size(noncePrefix) - 1);
    const std::wstring parent = strip(args[4], parentPrefix, std::size(parentPrefix) - 1);
    if (pipeName.rfind(L"\\\\.\\pipe\\SysDashWidget.Memory.", 0) != 0 || nonce.size() != 64 || parent.empty()) return false;
    wchar_t* end = nullptr;
    const unsigned long parsed = wcstoul(parent.c_str(), &end, 10);
    if (!end || *end != L'\0' || parsed == 0 || parsed > MAXDWORD) return false;
    parentPid = static_cast<DWORD>(parsed);
    return true;
}

bool ValidateParentPipe(HANDLE pipe, DWORD expectedPid) {
    ULONG serverPid = 0;
    if (!GetNamedPipeServerProcessId(pipe, &serverPid) || serverPid != expectedPid) return false;
    const std::wstring ownPath = CurrentExecutablePath();
    const std::wstring parentPath = ProcessImagePath(expectedPid);
    return !ownPath.empty() && !parentPath.empty() && EqualPathInsensitive(ownPath, parentPath);
}

std::wstring QuoteArgument(std::wstring_view value) {
    std::wstring quoted(L"\"");
    for (wchar_t ch : value) {
        if (ch == L'\"') quoted.push_back(L'\\');
        quoted.push_back(ch);
    }
    quoted.push_back(L'\"');
    return quoted;
}

void InitializeFailedActions(MemoryOptimizationResult& result) noexcept {
    constexpr std::array<MemoryAction, 7> actions{
        MemoryAction::EmptyWorkingSets, MemoryAction::FlushFileCache, MemoryAction::FlushModifiedList,
        MemoryAction::PurgeStandbyList, MemoryAction::PurgeLowPriorityStandbyList,
        MemoryAction::RegistryReconciliation, MemoryAction::CombinePhysicalMemory,
    };
    for (std::size_t index = 0; index < actions.size(); ++index) {
        result.actions[index].action = actions[index];
        result.actions[index].status = MemoryActionStatus::Failed;
        result.actions[index].win32Error = ERROR_GEN_FAILURE;
    }
}

} // namespace

MemoryOptimizationResult RunElevatedMemoryOptimization() noexcept {
    MemoryOptimizationResult result{};
    InitializeFailedActions(result);
    static std::atomic_flag busy = ATOMIC_FLAG_INIT;
    if (busy.test_and_set(std::memory_order_acquire)) {
        result.outcome = MemoryOptimizationOutcome::LaunchFailed;
        result.win32Error = ERROR_BUSY;
        return result;
    }
    struct ClearBusy final {
        std::atomic_flag& flag;
        ~ClearBusy() { flag.clear(std::memory_order_release); }
    } clearBusy{busy};
    try {
        if (GetAvailableMemory(result.beforeAvailableBytes)) result.beforeAvailableValid = true;
        std::wstring random;
        std::wstring sid;
        if (!RandomHex(32, random) || !GetCurrentUserSidString(sid)) {
            result.outcome = MemoryOptimizationOutcome::LaunchFailed;
            result.win32Error = GetLastError();
            return result;
        }
        const std::wstring pipeName = L"\\\\.\\pipe\\SysDashWidget.Memory." + random;
        const std::wstring nonce = random;
        const std::wstring sddl = L"D:P(A;;GA;;;SY)(A;;GA;;;" + sid + L")";
        PSECURITY_DESCRIPTOR rawDescriptor = nullptr;
        if (!ConvertStringSecurityDescriptorToSecurityDescriptorW(sddl.c_str(), SDDL_REVISION_1, &rawDescriptor, nullptr)) {
            result.outcome = MemoryOptimizationOutcome::LaunchFailed;
            result.win32Error = GetLastError();
            return result;
        }
        LocalMemory descriptor(rawDescriptor);
        SECURITY_ATTRIBUTES security{sizeof(security), rawDescriptor, FALSE};
        Handle pipe(CreateNamedPipeW(pipeName.c_str(), PIPE_ACCESS_DUPLEX | FILE_FLAG_OVERLAPPED,
            PIPE_TYPE_BYTE | PIPE_READMODE_BYTE | PIPE_WAIT | PIPE_REJECT_REMOTE_CLIENTS,
            1, 4096, 4096, 0, &security));
        if (pipe.get() == INVALID_HANDLE_VALUE) {
            result.outcome = MemoryOptimizationOutcome::LaunchFailed;
            result.win32Error = GetLastError();
            return result;
        }

        const std::wstring executable = CurrentExecutablePath();
        if (executable.empty()) {
            result.outcome = MemoryOptimizationOutcome::LaunchFailed;
            result.win32Error = ERROR_FILE_NOT_FOUND;
            return result;
        }
        std::wstring parameters = std::wstring(kHelperFlag) + L" --pipe=" + QuoteArgument(pipeName) +
            L" --nonce=" + QuoteArgument(nonce) + L" --parent=" + std::to_wstring(GetCurrentProcessId());
        SHELLEXECUTEINFOW execute{};
        execute.cbSize = sizeof(execute);
        execute.fMask = SEE_MASK_NOCLOSEPROCESS | SEE_MASK_FLAG_NO_UI;
        execute.hwnd = nullptr;
        execute.lpVerb = L"runas";
        execute.lpFile = executable.c_str();
        execute.lpParameters = parameters.c_str();
        execute.nShow = SW_HIDE;
        if (!ShellExecuteExW(&execute)) {
            result.win32Error = GetLastError();
            result.outcome = result.win32Error == ERROR_CANCELLED ? MemoryOptimizationOutcome::Cancelled : MemoryOptimizationOutcome::LaunchFailed;
            return result;
        }
        Handle elevatedProcess(execute.hProcess);

        const ULONGLONG deadline = GetTickCount64() + kHelperTimeoutMs;
        if (!ConnectPipe(pipe.get(), elevatedProcess.get(), deadline)) {
            result.win32Error = GetLastError();
            result.outcome = result.win32Error == WAIT_TIMEOUT ? MemoryOptimizationOutcome::TimedOut :
                MemoryOptimizationOutcome::ProtocolError;
            TerminateProcess(elevatedProcess.get(), result.win32Error);
            return result;
        }

        ULONG clientPid = 0;
        if (!GetNamedPipeClientProcessId(pipe.get(), &clientPid) || clientPid != GetProcessId(elevatedProcess.get())) {
            result.outcome = MemoryOptimizationOutcome::ProtocolError;
            result.win32Error = ERROR_INVALID_OWNER;
            return result;
        }
        if (!TransferExact(pipe.get(), elevatedProcess.get(), const_cast<wchar_t*>(nonce.data()),
            static_cast<DWORD>(nonce.size() * sizeof(wchar_t)), true, deadline)) {
            result.outcome = MemoryOptimizationOutcome::ProtocolError;
            result.win32Error = GetLastError();
            return result;
        }
        // Read while the helper is alive so that a synchronous helper write can
        // never depend on fitting the whole result into the pipe's buffer.
        WireResult wire{};
        if (!TransferExact(pipe.get(), elevatedProcess.get(), &wire, sizeof(wire), false, deadline)) {
            result.win32Error = GetLastError();
            result.outcome = result.win32Error == WAIT_TIMEOUT ? MemoryOptimizationOutcome::TimedOut :
                MemoryOptimizationOutcome::ProtocolError;
            TerminateProcess(elevatedProcess.get(), result.win32Error);
            return result;
        }
        const DWORD waitResult = WaitForSingleObject(elevatedProcess.get(), RemainingTime(deadline));
        if (waitResult == WAIT_TIMEOUT) {
            result.outcome = MemoryOptimizationOutcome::TimedOut;
            result.win32Error = WAIT_TIMEOUT;
            TerminateProcess(elevatedProcess.get(), WAIT_TIMEOUT);
            return result;
        }
        if (waitResult != WAIT_OBJECT_0) {
            result.outcome = MemoryOptimizationOutcome::HelperFailed;
            result.win32Error = GetLastError();
            return result;
        }
        if (wire.magic != 0x4D445953 || wire.version != 1 ||
            wire.outcome != static_cast<std::uint32_t>(MemoryOptimizationOutcome::Completed)) {
            result.outcome = MemoryOptimizationOutcome::ProtocolError;
            result.win32Error = GetLastError() ? GetLastError() : ERROR_INVALID_DATA;
            return result;
        }
        result.outcome = static_cast<MemoryOptimizationOutcome>(wire.outcome);
        result.beforeAvailableBytes = wire.beforeAvailableBytes;
        result.afterAvailableBytes = wire.afterAvailableBytes;
        result.positiveDeltaBytes = wire.positiveDeltaBytes;
        result.beforeAvailableValid = (wire.flags & 0x1) != 0;
        result.afterAvailableValid = (wire.flags & 0x2) != 0;
        result.win32Error = wire.win32Error;
        for (std::size_t index = 0; index < result.actions.size(); ++index) {
            const auto expectedAction = result.actions[index].action;
            if (wire.actions[index].action != static_cast<std::uint32_t>(expectedAction) ||
                wire.actions[index].status > static_cast<std::uint32_t>(MemoryActionStatus::Unsupported)) {
                result.outcome = MemoryOptimizationOutcome::ProtocolError;
                result.win32Error = ERROR_INVALID_DATA;
                InitializeFailedActions(result);
                return result;
            }
            result.actions[index].action = static_cast<MemoryAction>(wire.actions[index].action);
            result.actions[index].status = static_cast<MemoryActionStatus>(wire.actions[index].status);
            result.actions[index].ntStatus = wire.actions[index].ntStatus;
            result.actions[index].win32Error = wire.actions[index].win32Error;
        }
    } catch (...) {
        result.outcome = MemoryOptimizationOutcome::HelperFailed;
        result.win32Error = ERROR_NOT_ENOUGH_MEMORY;
    }
    return result;
}

std::optional<int> RunElevatedMemoryHelperIfRequested() noexcept {
    try {
        const std::wstring commandLine = GetCommandLineW();
        if (commandLine.find(kHelperFlag) == std::wstring::npos) return std::nullopt;
        std::wstring pipeName;
        std::wstring nonce;
        DWORD parentPid = 0;
        if (!ParseHelperCommandLine(pipeName, nonce, parentPid)) return 2;
        const std::wstring ownPath = CurrentExecutablePath();
        if (ownPath.empty() || !EqualPathInsensitive(ownPath, ProcessImagePath(parentPid))) return 2;
        if (!WaitNamedPipeW(pipeName.c_str(), kHelperTimeoutMs)) return 3;
        Handle pipe(CreateFileW(pipeName.c_str(), GENERIC_READ | GENERIC_WRITE, 0, nullptr, OPEN_EXISTING, 0, nullptr));
        if (pipe.get() == INVALID_HANDLE_VALUE) return 4;
        if (!ValidateParentPipe(pipe.get(), parentPid)) return 5;

        std::vector<wchar_t> received(nonce.size());
        if (!ReadExact(pipe.get(), received.data(), static_cast<DWORD>(received.size() * sizeof(wchar_t)))) return 6;
        if (!std::equal(received.begin(), received.end(), nonce.begin(), nonce.end())) return 7;

        WireResult result = PerformActions();
        if (!WriteExact(pipe.get(), &result, sizeof(result))) return 8;
        return 0;
    } catch (...) {
        return 9;
    }
}

} // namespace sysdash
