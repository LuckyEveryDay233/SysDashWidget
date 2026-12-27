#pragma once

#include <cstdint>
#include <memory>

namespace sysdash {

struct MetricsSnapshot {
    double cpuPercent{-1.0};
    std::uint64_t memoryUsedBytes{};
    std::uint64_t memoryTotalBytes{};
    std::uint64_t availableMemoryBytes{};
    double gpuPercent{-1.0};
    double downloadMBps{-1.0};
    // Active physical receive-link capacity in decimal MB/s. -1 means unknown.
    double downloadCapacityMBps{-1.0};
};

class MetricsCollector final {
public:
    MetricsCollector();
    ~MetricsCollector();

    MetricsCollector(const MetricsCollector&) = delete;
    MetricsCollector& operator=(const MetricsCollector&) = delete;
    MetricsCollector(MetricsCollector&&) = delete;
    MetricsCollector& operator=(MetricsCollector&&) = delete;

    // CPU and memory follow the caller-selected interval (250 ms in the widget);
    // GPU and network refresh every second to limit system-wide enumeration cost.
    // A value of -1 means that metric is unavailable or establishing a baseline.
    [[nodiscard]] MetricsSnapshot Sample();

private:
    struct State;
    std::unique_ptr<State> state_;
};

} // namespace sysdash
