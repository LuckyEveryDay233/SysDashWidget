/*
 * Adapted from PCL-CE v2.14.6 PCL.Core memory optimization code.
 * Copyright 2025 PCL Community.
 * SysDashWidget changes: C++ interface, IPC result types, and application integration.
 * Licensed under the Apache License, Version 2.0; see LICENSE-APACHE.
 */

#pragma once

#include <array>
#include <cstdint>
#include <optional>

namespace sysdash {

enum class MemoryAction : std::uint32_t {
    EmptyWorkingSets = 1,
    FlushFileCache = 2,
    FlushModifiedList = 4,
    PurgeStandbyList = 8,
    PurgeLowPriorityStandbyList = 16,
    RegistryReconciliation = 32,
    CombinePhysicalMemory = 64,
};

enum class MemoryActionStatus : std::uint32_t {
    Succeeded,
    Failed,
    Unsupported,
};

enum class MemoryOptimizationOutcome : std::uint32_t {
    Completed,
    Cancelled,
    LaunchFailed,
    TimedOut,
    ProtocolError,
    HelperFailed,
};

struct MemoryActionResult {
    MemoryAction action{};
    MemoryActionStatus status{MemoryActionStatus::Failed};
    std::int32_t ntStatus{};
    std::uint32_t win32Error{};
};

struct MemoryOptimizationResult {
    MemoryOptimizationOutcome outcome{MemoryOptimizationOutcome::LaunchFailed};
    std::uint64_t beforeAvailableBytes{};
    std::uint64_t afterAvailableBytes{};
    std::uint64_t positiveDeltaBytes{};
    bool beforeAvailableValid{};
    bool afterAvailableValid{};
    std::array<MemoryActionResult, 7> actions{};
    std::uint32_t win32Error{};
};

// Call after the user explicitly clicks the manual optimization action. This function
// is synchronous and can wait up to 2 minutes for UAC/helper completion; callers
// should invoke it away from the window message thread. No service is created.
[[nodiscard]] MemoryOptimizationResult RunElevatedMemoryOptimization() noexcept;

// Call at process entry before creating application windows. Returns an exit
// code only when this process was started in the one-shot helper mode.
[[nodiscard]] std::optional<int> RunElevatedMemoryHelperIfRequested() noexcept;

} // namespace sysdash
