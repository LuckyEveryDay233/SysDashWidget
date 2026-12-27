#pragma once

#include "renderer.hpp"

#include <algorithm>
#include <cmath>
#include <cstdint>

namespace sysdash {

// Twelve one-second buckets. Only the current bucket is refreshed at 4 Hz;
// missed seconds remain unavailable instead of compressing the time axis.
class HistoryTimeline final {
public:
    HistoryTimeline() { for (auto& row : values_) row.fill(-1.0); }

    void Push(const std::array<double, 4>& sample, std::uint64_t elapsedMs) {
        const auto bucket = elapsedMs / 1000;
        if (!initialized_) {
            initialized_ = true;
            bucket_ = bucket;
            count_ = 1;
        } else if (bucket > bucket_) {
            const auto steps = std::min<std::uint64_t>(bucket - bucket_, 12);
            for (auto& row : values_) {
                std::move(row.begin() + static_cast<std::size_t>(steps), row.end(), row.begin());
                std::fill(row.end() - static_cast<std::size_t>(steps), row.end(), -1.0);
            }
            count_ = std::min<std::size_t>(12, count_ + static_cast<std::size_t>(steps));
            bucket_ = bucket;
        }
        for (std::size_t metric = 0; metric < values_.size(); ++metric) {
            values_[metric].back() = Valid(sample[metric]) ? sample[metric] : -1.0;
        }
    }

    const MetricHistory& Values() const noexcept { return values_; }
    std::size_t Count() const noexcept { return count_; }
    static bool Valid(double value) noexcept { return std::isfinite(value) && value >= 0.0; }

private:
    MetricHistory values_{};
    std::size_t count_{};
    std::uint64_t bucket_{};
    bool initialized_{};
};

// Presentation only. Raw readings and the timeline never receive interpolated
// values. Exponential easing is independent of timer jitter or refresh rate.
class ChartAnimation final {
public:
    // Resume after a fully covered interval without applying that interval's
    // elapsed time to the easing step. The next Advance starts from the last
    // frame the user actually saw and eases toward the latest real history.
    void ResumeAt(std::uint64_t nowMs) noexcept {
        lastMs_ = nowMs;
        if (initialized_) moving_ = true;
    }

    const MetricHistory& Advance(const MetricHistory& target, std::uint64_t nowMs,
        bool snap = false) {
        const double elapsed = initialized_ && moving_ && nowMs >= lastMs_
            ? static_cast<double>(nowMs - lastMs_) : 0.0;
        const double alpha = 1.0 - std::exp(-elapsed / 65.0);
        moving_ = false;
        for (std::size_t metric = 0; metric < target.size(); ++metric) {
            for (std::size_t slot = 0; slot < target[metric].size(); ++slot) {
                const double goal = target[metric][slot];
                auto& value = values_[metric][slot];
                if (snap || !initialized_ || !HistoryTimeline::Valid(goal) || !HistoryTimeline::Valid(value)) {
                    value = HistoryTimeline::Valid(goal) ? goal : -1.0;
                    continue;
                }
                value += (goal - value) * alpha;
                const double tolerance = std::max(0.0001, std::abs(goal) * 0.0001);
                if (std::abs(goal - value) <= tolerance) value = goal;
                else moving_ = true;
            }
        }
        initialized_ = true;
        lastMs_ = nowMs;
        return values_;
    }
    bool Moving() const noexcept { return moving_; }

private:
    MetricHistory values_{};
    std::uint64_t lastMs_{};
    bool initialized_{};
    bool moving_{};
};

// Both inputs are decimal MB/s. Unknown link capacity produces an empty ring.
[[nodiscard]] inline double NetworkRingFraction(double downloadMBps,
    double linkCapacityMBps) noexcept {
    if (!std::isfinite(downloadMBps) || downloadMBps <= 0.0 ||
        !std::isfinite(linkCapacityMBps) || linkCapacityMBps <= 0.0) return 0.0;
    return std::clamp(downloadMBps / linkCapacityMBps, 0.0, 1.0);
}

} // namespace sysdash
