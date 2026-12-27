#pragma once

#include "metrics.hpp"
#include "settings.hpp"

#include <Windows.h>

#include <array>
#include <cstddef>
#include <memory>

namespace sysdash {

class WindowShell final {
public:
    WindowShell();
    ~WindowShell();

    WindowShell(const WindowShell&) = delete;
    WindowShell& operator=(const WindowShell&) = delete;

    // hiddenSmokeTest creates no visible window or tray icon and never writes
    // user settings. Run then exits automatically after sampling for 2.5 s.
    [[nodiscard]] bool Create(HINSTANCE instance, const Settings& settings,
        bool hiddenSmokeTest = false, UINT hiddenDurationMs = 2500);
    [[nodiscard]] bool Run();
    [[nodiscard]] bool VerifyMemoryOptimizationUi();
    [[nodiscard]] bool VerifySettingsUi(const std::wstring& outputDirectory);
    void ApplyMetrics(const MetricsSnapshot& metrics,
        const std::array<std::array<double, 12>, 4>& history,
        std::size_t historyCount);
    void SetOptimizationBusy(bool busy);

private:
    struct State;
    std::unique_ptr<State> state_;
};

} // namespace sysdash
