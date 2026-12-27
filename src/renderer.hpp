#pragma once

#include "metrics.hpp"
#include "settings.hpp"

#include <array>
#include <cstddef>
#include <memory>
#include <string>

#include <windows.h>

namespace sysdash {

enum class NetworkRateUnit {
    BytesPerSecond,
    KilobytesPerSecond,
    MegabytesPerSecond,
};

struct NetworkRateDisplay final {
    std::wstring value;
    std::wstring suffix;
};

// Keeps the last unit across frames so readings near a boundary stay steady.
// Unavailable samples leave the remembered unit unchanged.
[[nodiscard]] NetworkRateDisplay FormatNetworkRate(double downloadMBps,
    NetworkRateUnit& unit);

using MetricHistory = std::array<std::array<double, 12>, 4>;

struct WaveTrace {
    static constexpr std::uint64_t DurationMs = 12000;
    static constexpr std::uint64_t MaxGapMs = 1500;
    struct Sample { std::uint64_t time; std::array<double, 4> values; };
    std::array<Sample, 64> samples{};
    std::size_t count{};
    std::uint64_t now{};

    void Push(const std::array<double, 4>& values, std::uint64_t time) noexcept {
        if (count == samples.size()) {
            for (std::size_t i = 1; i < count; ++i) samples[i - 1] = samples[i];
            --count;
        }
        samples[count++] = {time, values};
        now = time;
    }
    double Position(std::uint64_t time) const noexcept {
        return 1.0 - (static_cast<double>(now) - static_cast<double>(time)) / DurationMs;
    }
};

class Renderer final {
public:
    Renderer();
    ~Renderer();

    Renderer(const Renderer&) = delete;
    Renderer& operator=(const Renderer&) = delete;

    // Draws into an off-screen premultiplied BGRA WIC surface and updates an
    // already-created WS_EX_LAYERED window. It never shows or activates HWND.
    [[nodiscard]] bool Render(HWND hwnd, const Settings& settings,
        const MetricsSnapshot& metrics, const MetricHistory& history,
        std::size_t historyCount, bool busy, const std::wstring& status,
        bool memoryActionHover = false, const WaveTrace* wave = nullptr);

    // Renders and writes a transparent-background PNG without creating or showing a window.
    [[nodiscard]] bool ExportPng(const std::wstring& path, const Settings& settings,
        const MetricsSnapshot& metrics, const MetricHistory& history,
        std::size_t historyCount, bool busy, const std::wstring& status,
        bool memoryActionHover = false, const WaveTrace* wave = nullptr);

    [[nodiscard]] const std::wstring& LastError() const noexcept;

private:
    struct State;
    std::unique_ptr<State> state_;
};

} // namespace sysdash
