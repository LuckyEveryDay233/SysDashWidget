#include "window_shell.hpp"

#include "memory_optimizer.hpp"
#include "renderer.hpp"
#include "chart_motion.hpp"
#include "widget_layout.hpp"
#include "settings_snapshot.hpp"
#include "settings_style.hpp"
#include "startup.hpp"
#include "desktop_layer.hpp"
#include "resource.h"

#include <windows.h>
#include <shellapi.h>
#include <commctrl.h>
#include <sddl.h>
#include <strsafe.h>
#include <windowsx.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cwchar>
#include <fstream>
#include <filesystem>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <vector>

#pragma comment(lib, "comctl32.lib")
#pragma comment(lib, "shell32.lib")
#pragma comment(lib, "advapi32.lib")

namespace sysdash {
namespace {

constexpr wchar_t kMainClass[] = L"SysDashWidget.MainWindow";
constexpr wchar_t kSettingsClass[] = L"SysDashWidget.SettingsWindow";
constexpr UINT kTrayCallback = WM_APP + 10;
constexpr UINT kRenderMessage = WM_APP + 11;
constexpr UINT kDesktopChanged = WM_APP + 12;
constexpr UINT kTrayIconId = 1;
constexpr UINT_PTR kCompletionTimerId = 1;
constexpr UINT_PTR kSmokeTimerId = 2;
constexpr UINT_PTR kAnimationTimerId = 3;
constexpr UINT_PTR kActionStatusTimerId = 4;
constexpr UINT_PTR kClickThroughTimerId = 5;
constexpr UINT_PTR kDesktopPollTimerId = 6;
constexpr UINT_PTR kDesktopSettleTimerId = 7;
constexpr UINT kAnimationFrameMs = 50; // 20 FPS is smooth for this compact widget and lowers redraw cost.
constexpr int kSettingsApplyId = 510;
constexpr int kSettingsCancelId = 511;
// Reserved legacy IDs let the hidden settings check assert these controls stay removed.
constexpr int kSettingsBackgroundId = 512;
constexpr int kSettingsTileId = 513;
constexpr int kSettingsAnchorId = 514;
constexpr int kSettingsSizeId = 515;
constexpr int kSettingsPinnedId = 516;
constexpr int kSettingsThroughId = 517;
constexpr int kSettingsMonitorId = 518;
constexpr int kSettingsWidthId = 519;
constexpr int kSettingsHeightId = 520;
constexpr int kSettingsChartId = 521;
constexpr int kSettingsThemeId = 522;
constexpr int kSettingsAppearanceTabId = 523;
constexpr int kSettingsOkId = 524;
constexpr int kSettingsPageTitleId = 525;
constexpr int kSettingsPlacementTabId = 526;
constexpr int kSettingsStatusId = 527;
constexpr int kSettingsInteractionTabId = 528;
constexpr int kSettingsStartupId = 529;
constexpr int kSettingsStartupHintId = 530;
constexpr int kSettingsChartBarsId = 531;
constexpr int kSettingsChartDonutId = 532;
constexpr int kSettingsChartWaveId = 533;
constexpr int kSettingsThemeLightId = 534;
constexpr int kSettingsThemeDarkId = 535;
constexpr int kSettingsThemeSystemId = 536;
constexpr wchar_t kStartupHint[] = L"登录 Windows 后，按上次保存的位置和样式显示组件。";
constexpr int kSettingsWidthDip = 660;
constexpr int kSettingsHeightDip = 480;
constexpr int kBaseWidth = 420;
constexpr int kBaseHeight = 300;

struct MonitorSearch {
    std::wstring wanted;
    HMONITOR found{};
};

struct MonitorList {
    std::vector<std::wstring>* devices{};
};

BOOL CALLBACK AppendMonitor(HMONITOR monitor, HDC, LPRECT, LPARAM data) {
    auto* list = reinterpret_cast<MonitorList*>(data);
    MONITORINFOEXW info{};
    info.cbSize = sizeof(info);
    if (GetMonitorInfoW(monitor, &info)) list->devices->emplace_back(info.szDevice);
    return TRUE;
}

BOOL CALLBACK FindMonitorProc(HMONITOR monitor, HDC, LPRECT, LPARAM data) {
    auto* search = reinterpret_cast<MonitorSearch*>(data);
    MONITORINFOEXW info{};
    info.cbSize = sizeof(info);
    if (!GetMonitorInfoW(monitor, &info)) return TRUE;
    if (!search->wanted.empty() && search->wanted == info.szDevice) {
        search->found = monitor;
        return FALSE;
    }
    if (search->wanted.empty() && (info.dwFlags & MONITORINFOF_PRIMARY) != 0) {
        search->found = monitor;
    }
    return TRUE;
}

std::wstring CurrentUserSid() {
    HANDLE token{};
    if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &token)) return L"current";
    DWORD bytes = 0;
    GetTokenInformation(token, TokenUser, nullptr, 0, &bytes);
    std::vector<std::byte> buffer(bytes);
    std::wstring result = L"current";
    if (bytes != 0 && GetTokenInformation(token, TokenUser, buffer.data(), bytes, &bytes)) {
        auto* user = reinterpret_cast<TOKEN_USER*>(buffer.data());
        LPWSTR sidText{};
        if (ConvertSidToStringSidW(user->User.Sid, &sidText)) {
            result = sidText;
            LocalFree(sidText);
        }
    }
    CloseHandle(token);
    return result;
}

} // namespace

struct WindowShell::State {
    struct OptimizationTask {
        std::mutex mutex;
        std::optional<MemoryOptimizationResult> result;
        std::atomic_bool done{false};
    };

    HINSTANCE instance{};
    HICON appIcon{};
    HICON smallAppIcon{};
    bool mainClassRegistered{};
    bool settingsClassRegistered{};
    HWND window{};
    std::atomic<HWND> notificationTarget{nullptr};
    HWND settingsWindow{};
    HFONT settingsFont{};
    HFONT settingsHeadingFont{};
    struct SettingsControl {
        HWND window{};
        RECT boundsDip{};
        int page{-1};
        bool validateBounds{true};
    };
    std::vector<SettingsControl> settingsControls;
    settings_ui::Palette settingsPalette{};
    int settingsPage{};
    int settingsChartChoice{kSettingsChartBarsId};
    int settingsThemeChoice{kSettingsThemeLightId};
    bool settingsInitializing{};
    bool settingsDirty{};
    bool settingsValidationError{};
    std::filesystem::path startupShortcut;
    bool startupEnabled{};
    HBRUSH settingsBackgroundBrush{};
    HBRUSH settingsControlBrush{};
    COLORREF settingsBackgroundColor{};
    COLORREF settingsControlColor{};
    COLORREF settingsTextColor{};
    COLORREF settingsMutedTextColor{};
    COLORREF settingsAccentColor{};
    int settingsDpi{96};
    HANDLE singleInstanceMutex{};
    bool mutexOwner{};
    UINT taskbarCreated{};
    NOTIFYICONDATAW tray{};
    ULONGLONG retryTrayAt{};
    Settings settings{};
    MetricsSnapshot metrics{};
    std::array<std::array<double, 12>, 4> history{};
    std::size_t historyCount{};
    WaveTrace waveHistory;
    ChartAnimation chartAnimation;
    bool animationTimerActive{};
    std::size_t sampleCount{};
    std::size_t animationFrames{};
    Renderer renderer;
    std::wstring status{L"实时监控"};
    std::wstring optimizationStatus;
    std::vector<std::wstring> monitorDevices;
    std::mutex dataMutex;
    std::atomic_bool optimizationBusy{false};
    std::shared_ptr<OptimizationTask> optimizationTask;
    std::thread sampler;
    std::mutex samplingMutex;
    std::condition_variable samplingWake;
    bool stopSampling{};
    std::atomic_bool samplingFailed{false};
    bool hiddenSmokeTest{};
    UINT hiddenDurationMs{2500};
    std::atomic_bool renderOccluded{false};
    bool lastRenderSucceeded{};
    bool memoryActionHover{};
    bool temporaryInteractive{};
    bool inSizeMove{};
    ULONGLONG lastDesktopCheck{};
    HWND lastForegroundWindow{};
    HWND lastDesktopApp{};
    HWND desktopFallbackHost{};
    bool desktopActive{};
    HWINEVENTHOOK foregroundHook{};
    unsigned desktopRechecks{};
    bool desktopPolling{};
    // An out-of-context hook is delivered on the registering UI thread.
    inline static thread_local HWND foregroundEventTarget{};
    bool trayMenuOpen{};
    int widthPx{};
    int heightPx{};

    static LRESULT CALLBACK MainProc(HWND hwnd, UINT message, WPARAM wp, LPARAM lp) {
        auto* self = reinterpret_cast<State*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
        if (message == WM_NCCREATE) {
            auto* create = reinterpret_cast<CREATESTRUCTW*>(lp);
            self = static_cast<State*>(create->lpCreateParams);
            SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(self));
            self->window = hwnd;
            self->notificationTarget.store(hwnd);
        }
        return self ? self->HandleMain(hwnd, message, wp, lp) : DefWindowProcW(hwnd, message, wp, lp);
    }

    static LRESULT CALLBACK SettingsProc(HWND hwnd, UINT message, WPARAM wp, LPARAM lp) {
        auto* self = reinterpret_cast<State*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
        if (message == WM_NCCREATE) {
            auto* create = reinterpret_cast<CREATESTRUCTW*>(lp);
            self = static_cast<State*>(create->lpCreateParams);
            SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(self));
            self->settingsWindow = hwnd;
        }
        return self ? self->HandleSettings(hwnd, message, wp, lp) : DefWindowProcW(hwnd, message, wp, lp);
    }

    int Dpi() const noexcept { return window ? static_cast<int>(GetDpiForWindow(window)) : 96; }
    int Scale(int dip) const noexcept { return MulDiv(dip, Dpi(), 96); }

    static void ClampToWorkArea(HWND reference, RECT& bounds) {
        MONITORINFO info{};
        info.cbSize = sizeof(info);
        const HMONITOR monitor = MonitorFromRect(&bounds, MONITOR_DEFAULTTONEAREST);
        if (!GetMonitorInfoW(monitor ? monitor : MonitorFromWindow(reference, MONITOR_DEFAULTTONEAREST), &info)) return;
        const int width = bounds.right - bounds.left;
        const int height = bounds.bottom - bounds.top;
        const int x = std::clamp(static_cast<int>(bounds.left), static_cast<int>(info.rcWork.left),
            std::max(static_cast<int>(info.rcWork.left), static_cast<int>(info.rcWork.right) - width));
        const int y = std::clamp(static_cast<int>(bounds.top), static_cast<int>(info.rcWork.top),
            std::max(static_cast<int>(info.rcWork.top), static_cast<int>(info.rcWork.bottom) - height));
        bounds = RECT{x, y, x + width, y + height};
    }

    static int FitSettingsToWorkArea(HWND reference, RECT& bounds, DWORD style, DWORD exStyle, int dpi) {
        MONITORINFO info{};
        info.cbSize = sizeof(info);
        if (!GetMonitorInfoW(MonitorFromRect(&bounds, MONITOR_DEFAULTTONEAREST), &info)) {
            ClampToWorkArea(reference, bounds);
            return dpi;
        }
        RECT frame{};
        AdjustWindowRectExForDpi(&frame, style, FALSE, exStyle, static_cast<UINT>(dpi));
        const int availableWidth = info.rcWork.right - info.rcWork.left - 16 - (frame.right - frame.left);
        const int availableHeight = info.rcWork.bottom - info.rcWork.top - 16 - (frame.bottom - frame.top);
        const int layoutDpi = std::max(1, std::min({dpi, MulDiv(availableWidth, 96, kSettingsWidthDip),
            MulDiv(availableHeight, 96, kSettingsHeightDip)}));
        bounds.right = bounds.left + MulDiv(kSettingsWidthDip, layoutDpi, 96) + frame.right - frame.left;
        bounds.bottom = bounds.top + MulDiv(kSettingsHeightDip, layoutDpi, 96) + frame.bottom - frame.top;
        ClampToWorkArea(reference, bounds);
        return layoutDpi;
    }

    void LayoutSettingsControls() {
        const int dpi = std::max(settingsDpi, 1);
        HFONT font = CreateFontW(-MulDiv(11, dpi, 72), 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE,
            DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY,
            DEFAULT_PITCH | FF_DONTCARE, L"Microsoft YaHei UI");
        HFONT heading = CreateFontW(-MulDiv(17, dpi, 72), 0, 0, 0, FW_SEMIBOLD, FALSE, FALSE, FALSE,
            DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY,
            DEFAULT_PITCH | FF_DONTCARE, L"Microsoft YaHei UI");
        for (const auto& control : settingsControls) {
            const RECT& rect = control.boundsDip;
            SetWindowPos(control.window, nullptr, MulDiv(rect.left, dpi, 96), MulDiv(rect.top, dpi, 96),
                MulDiv(rect.right - rect.left, dpi, 96), MulDiv(rect.bottom - rect.top, dpi, 96),
                SWP_NOZORDER | SWP_NOACTIVATE);
            const bool title = GetDlgCtrlID(control.window) == kSettingsPageTitleId;
            HFONT selected = title && heading ? heading : font;
            if (selected) SendMessageW(control.window, WM_SETFONT, reinterpret_cast<WPARAM>(selected), TRUE);
            wchar_t className[32]{};
            GetClassNameW(control.window, className, ARRAYSIZE(className));
            if (lstrcmpiW(className, WC_COMBOBOXW) == 0) {
                SendMessageW(control.window, CB_SETITEMHEIGHT, static_cast<WPARAM>(-1), MulDiv(26, dpi, 96));
                SendMessageW(control.window, CB_SETITEMHEIGHT, 0, MulDiv(30, dpi, 96));
            }
        }
        if (font) {
            if (settingsFont) DeleteObject(settingsFont);
            settingsFont = font;
        }
        if (heading) {
            if (settingsHeadingFont) DeleteObject(settingsHeadingFont);
            settingsHeadingFont = heading;
        }
        if (settingsWindow) InvalidateRect(settingsWindow, nullptr, TRUE);
    }

    static void CALLBACK OnForegroundEvent(HWINEVENTHOOK, DWORD event, HWND, LONG, LONG, DWORD, DWORD) {
        if (event == EVENT_SYSTEM_FOREGROUND && foregroundEventTarget)
            PostMessageW(foregroundEventTarget, kDesktopChanged, 0, 0);
    }

    void StartDesktopRecovery() {
        foregroundEventTarget = window;
        foregroundHook = SetWinEventHook(EVENT_SYSTEM_FOREGROUND, EVENT_SYSTEM_FOREGROUND, nullptr,
            OnForegroundEvent, 0, 0, WINEVENT_OUTOFCONTEXT);
        desktopPolling = SetTimer(window, kDesktopPollTimerId, 750, nullptr) != 0;
    }

    void StopDesktopRecovery() {
        if (foregroundEventTarget != window) return;
        foregroundEventTarget = nullptr;
        if (foregroundHook) UnhookWinEvent(foregroundHook);
        foregroundHook = nullptr;
        desktopPolling = false;
        KillTimer(window, kDesktopPollTimerId);
        KillTimer(window, kDesktopSettleTimerId);
    }

    bool RestoreDesktopLayer(bool force = false) {
        if (!window || hiddenSmokeTest || !settings.desktopPinned || temporaryInteractive || trayMenuOpen || inSizeMove)
            return false;
        const ULONGLONG now = GetTickCount64();
        const HWND foreground = GetForegroundWindow();
        const bool changed = foreground != lastForegroundWindow;
        if (!force && !changed && now - lastDesktopCheck < (desktopActive ? 750ULL : 5000ULL)) return false;
        lastForegroundWindow = foreground;
        lastDesktopCheck = now;
        const auto focus = foreground == window ? desktop_layer::Focus::Transient :
            desktop_layer::ClassifyForeground(foreground);
        const HWND host = desktop_layer::FindDesktopHost();
        const HWND app = focus == desktop_layer::Focus::Other && foreground != window ? foreground : nullptr;
        if (app && IsWindowVisible(app) && !IsIconic(app) && !desktop_layer::Cloaked(app)) lastDesktopApp = app;
        const bool appBehindDesktop = focus == desktop_layer::Focus::Taskbar && !desktopActive &&
            host && lastDesktopApp && IsWindow(lastDesktopApp) && (IsIconic(lastDesktopApp) ||
                desktop_layer::Cloaked(lastDesktopApp) || desktop_layer::InFrontOf(host, lastDesktopApp));
        desktopActive = host && desktop_layer::DesktopActive(focus, desktopActive, appBehindDesktop);
        if (desktop_layer::Recover(window, host, app, desktopActive, desktopFallbackHost)) {
            if (status == L"桌面固定暂不可用") status = L"实时监控";
        } else if (!samplingFailed.load()) {
            status = L"桌面固定暂不可用";
        }
        return true;
    }

    void RefreshDesktopLayer(bool force = false) {
        if (RestoreDesktopLayer(force)) Render();
    }

    void QueueDesktopRechecks() {
        if (hiddenSmokeTest || !settings.desktopPinned || temporaryInteractive) return;
        // The shell can reorder its desktop after foreground has changed.
        desktopRechecks = SetTimer(window, kDesktopSettleTimerId, 100, nullptr) ? 2 : 0;
    }

    bool RegisterClasses() {
        INITCOMMONCONTROLSEX commonControls{sizeof(commonControls), ICC_TREEVIEW_CLASSES};
        if (!InitCommonControlsEx(&commonControls)) return false;
        const auto loadIcon = [this](int widthMetric, int heightMetric) {
            return static_cast<HICON>(LoadImageW(instance, MAKEINTRESOURCEW(IDI_SYSDASH_WIDGET), IMAGE_ICON,
                GetSystemMetrics(widthMetric), GetSystemMetrics(heightMetric), 0));
        };
        appIcon = loadIcon(SM_CXICON, SM_CYICON);
        smallAppIcon = loadIcon(SM_CXSMICON, SM_CYSMICON);
        if (!appIcon || !smallAppIcon) return false;
        WNDCLASSEXW wc{};
        wc.cbSize = sizeof(wc);
        wc.hInstance = instance;
        wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
        wc.hIcon = appIcon;
        wc.hIconSm = smallAppIcon;
        wc.hbrBackground = nullptr;
        wc.lpfnWndProc = MainProc;
        wc.lpszClassName = kMainClass;
        mainClassRegistered = RegisterClassExW(&wc) != 0;
        if (!mainClassRegistered) return false;
        wc.lpfnWndProc = SettingsProc;
        RefreshSettingsThemeBrushes();
        if (!settingsBackgroundBrush || !settingsControlBrush) return false;
        wc.hbrBackground = settingsBackgroundBrush;
        wc.lpszClassName = kSettingsClass;
        settingsClassRegistered = RegisterClassExW(&wc) != 0;
        return settingsClassRegistered;
    }

    void RefreshSettingsThemeBrushes() {
        settingsPalette = settings_ui::MakePalette();
        settingsBackgroundColor = settingsPalette.background;
        settingsControlColor = settingsPalette.surface;
        settingsTextColor = settingsPalette.text;
        settingsMutedTextColor = settingsPalette.muted;
        settingsAccentColor = settingsPalette.accent;
        HBRUSH newBackgroundBrush = CreateSolidBrush(settingsBackgroundColor);
        HBRUSH newControlBrush = CreateSolidBrush(settingsControlColor);
        if (!newBackgroundBrush || !newControlBrush) {
            if (newBackgroundBrush) DeleteObject(newBackgroundBrush);
            if (newControlBrush) DeleteObject(newControlBrush);
            return;
        }
        HBRUSH oldBackgroundBrush = settingsBackgroundBrush;
        HBRUSH oldControlBrush = settingsControlBrush;
        settingsBackgroundBrush = newBackgroundBrush;
        settingsControlBrush = newControlBrush;
        if (settingsWindow) {
            // The window class keeps its own reference to the background brush.
            // Update that reference before the next repaint after a theme change.
            SetClassLongPtrW(settingsWindow, GCLP_HBRBACKGROUND,
                reinterpret_cast<LONG_PTR>(settingsBackgroundBrush));
            InvalidateRect(settingsWindow, nullptr, TRUE);
        }
        if (oldBackgroundBrush) DeleteObject(oldBackgroundBrush);
        if (oldControlBrush) DeleteObject(oldControlBrush);
    }

    bool OpenSingleInstance() {
        const std::wstring name = L"Local\\SysDashWidget." + CurrentUserSid();
        singleInstanceMutex = CreateMutexW(nullptr, TRUE, name.c_str());
        if (!singleInstanceMutex) return false;
        if (GetLastError() == ERROR_ALREADY_EXISTS) {
            mutexOwner = false;
            HWND other = FindWindowW(kMainClass, nullptr);
            if (other) PostMessageW(other, kRenderMessage, 0, 0);
            return false;
        }
        mutexOwner = true;
        return true;
    }

    void AddTrayIcon() {
        tray = {};
        tray.cbSize = sizeof(tray);
        tray.hWnd = window;
        tray.uID = kTrayIconId;
        tray.uFlags = NIF_MESSAGE | NIF_ICON | NIF_TIP;
        tray.uCallbackMessage = kTrayCallback;
        tray.hIcon = smallAppIcon;
        StringCchCopyW(tray.szTip, ARRAYSIZE(tray.szTip), L"SysDash 系统监控");
        // The taskbar can still be initializing when Windows starts user apps.
        // A repeated TaskbarCreated broadcast can also find an existing icon.
        if (!Shell_NotifyIconW(NIM_ADD, &tray) && !Shell_NotifyIconW(NIM_MODIFY, &tray)) {
            retryTrayAt = GetTickCount64() + 3000;
            return;
        }
        retryTrayAt = 0;
        tray.uVersion = NOTIFYICON_VERSION_4;
        Shell_NotifyIconW(NIM_SETVERSION, &tray);
    }

    void RemoveTrayIcon() {
        if (tray.hWnd) Shell_NotifyIconW(NIM_DELETE, &tray);
        tray = {};
    }

    void ApplyWindowModes() {
        if (!window) return;
        if (hiddenSmokeTest) { Render(); return; }
        LONG_PTR ex = GetWindowLongPtrW(window, GWL_EXSTYLE);
        ex |= WS_EX_LAYERED | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE;
        if (settings.clickThrough && !temporaryInteractive) {
            ex |= WS_EX_TRANSPARENT;
            if (!hiddenSmokeTest) {
                // The style makes the whole layered window pass input through.
                // A small desktop-only poll temporarily removes it over the
                // RAM action so that one region can receive a click.
                SetTimer(window, kClickThroughTimerId, 32, nullptr);
            }
        } else {
            ex &= ~static_cast<LONG_PTR>(WS_EX_TRANSPARENT);
            KillTimer(window, kClickThroughTimerId);
            memoryActionHover = false;
        }
        SetWindowLongPtrW(window, GWL_EXSTYLE, ex);
        const UINT flags = SWP_NOMOVE | SWP_NOACTIVATE | SWP_FRAMECHANGED | SWP_NOOWNERZORDER;
        if (settings.desktopPinned && !temporaryInteractive) {
            SetWindowPos(window, nullptr, 0, 0, widthPx, heightPx, flags | SWP_NOZORDER);
            RestoreDesktopLayer(true);
        } else {
            desktopActive = false;
            desktopFallbackHost = nullptr;
            lastDesktopApp = nullptr;
            SetWindowPos(window, temporaryInteractive ? HWND_TOPMOST : HWND_NOTOPMOST,
                0, 0, widthPx, heightPx, flags);
        }
        Render();
    }

    HMONITOR TargetMonitor() const {
        MonitorSearch search{settings.monitorDevice, nullptr};
        EnumDisplayMonitors(nullptr, nullptr, FindMonitorProc, reinterpret_cast<LPARAM>(&search));
        if (search.found) return search.found;
        return MonitorFromPoint(POINT{0, 0}, MONITOR_DEFAULTTOPRIMARY);
    }

    void Reposition(bool preserveFree = true) {
        if (!window) return;
        HMONITOR monitor = TargetMonitor();
        MONITORINFOEXW info{};
        info.cbSize = sizeof(info);
        if (!GetMonitorInfoW(monitor, &info)) return;
        // A preferred monitor may not have appeared yet during sign-in.
        if (settings.monitorDevice.empty()) settings.monitorDevice = info.szDevice;
        const int width = Scale(std::clamp(settings.widthDip, 340, 560));
        const int height = Scale(std::clamp(settings.heightDip, 240, 420));
        const RECT work = info.rcWork;
        int x = work.left;
        int y = work.top;
        const int inset = Scale(16);
        switch (settings.anchor) {
        case Anchor::TopLeft: x = work.left + inset; y = work.top + inset; break;
        case Anchor::TopCenter: x = work.left + (work.right - work.left - width) / 2; y = work.top + inset; break;
        case Anchor::TopRight: x = work.right - width - inset; y = work.top + inset; break;
        case Anchor::MiddleLeft: x = work.left + inset; y = work.top + (work.bottom - work.top - height) / 2; break;
        case Anchor::Center: x = work.left + (work.right - work.left - width) / 2; y = work.top + (work.bottom - work.top - height) / 2; break;
        case Anchor::MiddleRight: x = work.right - width - inset; y = work.top + (work.bottom - work.top - height) / 2; break;
        case Anchor::BottomLeft: x = work.left + inset; y = work.bottom - height - inset; break;
        case Anchor::BottomCenter: x = work.left + (work.right - work.left - width) / 2; y = work.bottom - height - inset; break;
        case Anchor::BottomRight: x = work.right - width - inset; y = work.bottom - height - inset; break;
        case Anchor::Free:
            if (preserveFree) {
                x = work.left;
                y = work.top;
            } else {
                x = work.right - width - inset;
                y = work.bottom - height - inset;
            }
            break;
        }
        if (settings.anchor != Anchor::Free || preserveFree) {
            x += Scale(settings.offsetXDip);
            y += Scale(settings.offsetYDip);
        }
        const int minimumVisible = Scale(16);
        x = std::clamp(x, static_cast<int>(work.left) - width + minimumVisible,
            static_cast<int>(work.right) - minimumVisible);
        y = std::clamp(y, static_cast<int>(work.top) - height + minimumVisible,
            static_cast<int>(work.bottom) - minimumVisible);
        widthPx = width;
        heightPx = height;
        SetWindowPos(window, nullptr, x, y, width, height,
            SWP_NOZORDER | SWP_NOACTIVATE | SWP_NOOWNERZORDER);
        Render();
    }

    void SaveSettings() {
        if (!hiddenSmokeTest) (void)SettingsStore::Save(settings);
    }

    bool CoveredByForeground() const {
        // Desktop-pinned widgets sit below applications. Only pause when the
        // foreground application's bounding rectangle covers the whole widget;
        // partial coverage keeps updating. Never activate or show any window.
        if (hiddenSmokeTest || !settings.desktopPinned || temporaryInteractive) return false;
        const HWND foreground = GetForegroundWindow();
        if (!foreground || foreground == window || foreground == settingsWindow ||
            foreground == GetShellWindow() ||
            !IsWindowVisible(foreground) || IsIconic(foreground)) return false;
        wchar_t className[64]{};
        GetClassNameW(foreground, className, ARRAYSIZE(className));
        if (wcscmp(className, L"Progman") == 0 || wcscmp(className, L"WorkerW") == 0 ||
            wcscmp(className, kMainClass) == 0) return false;
        RECT front{}, widget{};
        if (!GetWindowRect(foreground, &front) || !GetWindowRect(window, &widget)) return false;
        return front.left <= widget.left && front.top <= widget.top &&
            front.right >= widget.right && front.bottom >= widget.bottom &&
            !desktop_layer::Cloaked(foreground) && desktop_layer::InFrontOf(foreground, window);
    }

    void Render() {
        if (!window || widthPx <= 0 || heightPx <= 0) return;
        const bool covered = CoveredByForeground();
        const bool resumed = renderOccluded.exchange(covered) && !covered;
        if (covered) {
            if (animationTimerActive) KillTimer(window, kAnimationTimerId);
            animationTimerActive = false;
            return;
        }
        MetricsSnapshot sample;
        MetricHistory trends;
        WaveTrace wave;
        std::size_t count;
        const bool donutMode = settings.chartStyle == ChartStyle::Donut;
        {
            std::lock_guard<std::mutex> lock(dataMutex);
            sample = metrics;
            trends = history;
            count = historyCount;
            wave = waveHistory;
        }
        const bool visible = hiddenSmokeTest || IsWindowVisible(window);
        const ULONGLONG now = GetTickCount64();
        if (resumed) chartAnimation.ResumeAt(now);
        wave.now = now;
        const auto& presentation = chartAnimation.Advance(trends, now, !visible || !donutMode);
        lastRenderSucceeded = renderer.Render(window, settings, sample, presentation, count,
            optimizationBusy.load(), optimizationStatus, memoryActionHover, &wave);
        const bool scrolling = !donutMode && wave.count &&
            wave.Position(wave.samples[wave.count - 1].time) >= 0.0;
        if (visible && (scrolling || chartAnimation.Moving())) {
            if (!animationTimerActive) {
                animationTimerActive = SetTimer(window, kAnimationTimerId, kAnimationFrameMs, nullptr) != 0;
            }
        } else if (animationTimerActive) {
            KillTimer(window, kAnimationTimerId);
            animationTimerActive = false;
        }
    }

    bool StartSampling() {
        if (sampler.joinable()) return true;
        for (auto& values : history) values.fill(-1.0);
        stopSampling = false;
        try {
            sampler = std::thread([this]() {
                try {
                    MetricsCollector collector;
                    const auto epoch = std::chrono::steady_clock::now();
                    auto nextSample = epoch;
                    HistoryTimeline timeline;
                    for (;;) {
                        const MetricsSnapshot current = collector.Sample();
                        const double ramPercent = current.memoryTotalBytes == 0 ? -1.0 :
                            100.0 * static_cast<double>(current.memoryUsedBytes) /
                            static_cast<double>(current.memoryTotalBytes);
                        const std::array<double, 4> values{current.cpuPercent, ramPercent,
                            current.gpuPercent, current.downloadMBps};
                        {
                            std::lock_guard<std::mutex> lock(dataMutex);
                            metrics = current;
                            const auto elapsedMs = std::chrono::duration_cast<std::chrono::milliseconds>(
                                std::chrono::steady_clock::now() - epoch).count();
                            timeline.Push(values, static_cast<std::uint64_t>(elapsedMs));
                            history = timeline.Values();
                            historyCount = timeline.Count();
                            waveHistory.Push(values, GetTickCount64());
                            ++sampleCount;
                        }
                        if (const HWND target = notificationTarget.load()) {
                            PostMessageW(target, kRenderMessage, 0, 0);
                        }
                        const auto interval = std::chrono::milliseconds(renderOccluded.load() ? 1000 : 250);
                        nextSample += interval;
                        const auto now = std::chrono::steady_clock::now();
                        if (nextSample < now) nextSample = now + interval;
                        std::unique_lock<std::mutex> lock(samplingMutex);
                        if (samplingWake.wait_until(lock, nextSample, [this]() { return stopSampling; })) break;
                    }
                } catch (...) {
                    samplingFailed.store(true);
                    if (const HWND target = notificationTarget.load()) {
                        PostMessageW(target, kRenderMessage, 0, 0);
                    }
                }
            });
        } catch (...) {
            samplingFailed.store(true);
            return false;
        }
        return true;
    }

    void StopSampling() {
        {
            std::lock_guard<std::mutex> lock(samplingMutex);
            stopSampling = true;
        }
        samplingWake.notify_all();
        if (sampler.joinable()) sampler.join();
    }
    void ToggleTemporaryInteractive() {
        temporaryInteractive = !temporaryInteractive;
        status = temporaryInteractive ? L"临时可操作" : L"实时监控";
        if (!temporaryInteractive) SaveSettings();
        ApplyWindowModes();
    }

    bool IsDesktopForeground() const {
        const HWND foreground = GetForegroundWindow();
        if (!foreground) return false;
        if (foreground == GetShellWindow()) return true;
        wchar_t className[64]{};
        return GetClassNameW(foreground, className, ARRAYSIZE(className)) > 0 &&
            (wcscmp(className, L"Progman") == 0 || wcscmp(className, L"WorkerW") == 0);
    }

    void UpdateClickThroughActionHitTest(bool desktopForeground, POINT screenPoint) {
        if (!window || !settings.clickThrough || temporaryInteractive) return;
        RECT rect{};
        const bool inside = desktopForeground && GetWindowRect(window, &rect) &&
            layout::HitsMemoryAction(screenPoint.x - rect.left, screenPoint.y - rect.top, widthPx, heightPx);
        LONG_PTR ex = GetWindowLongPtrW(window, GWL_EXSTYLE);
        const bool currentlyPassThrough = (ex & WS_EX_TRANSPARENT) != 0;
        const bool shouldPassThrough = !inside;
        if (shouldPassThrough != currentlyPassThrough) {
            if (shouldPassThrough) ex |= WS_EX_TRANSPARENT;
            else ex &= ~static_cast<LONG_PTR>(WS_EX_TRANSPARENT);
            SetWindowLongPtrW(window, GWL_EXSTYLE, ex);
            SetWindowPos(window, nullptr, 0, 0, 0, 0,
                SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE | SWP_FRAMECHANGED);
        }
        if (inside == memoryActionHover) return;
        memoryActionHover = inside;
        Render();
    }

    void ShowTrayMenu(POINT point) {
        HMENU menu = CreatePopupMenu();
        if (!menu) return;
        AppendMenuW(menu, MF_STRING, 1, L"打开设置…");
        AppendMenuW(menu, MF_STRING, 2, temporaryInteractive ? L"恢复桌面模式" : L"临时可操作（置顶）");
        AppendMenuW(menu, MF_STRING | (settings.clickThrough ? MF_CHECKED : 0), 3, L"点击穿透");
        AppendMenuW(menu, MF_STRING | (settings.desktopPinned ? MF_CHECKED : 0), 4, L"固定在桌面层");
        AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
        AppendMenuW(menu, MF_STRING | (optimizationBusy.load() ? MF_GRAYED : 0), 5, L"手动内存优化…");
        AppendMenuW(menu, MF_STRING, 6, L"退出");
        trayMenuOpen = true;
        SetForegroundWindow(window);
        const UINT selected = TrackPopupMenu(menu, TPM_RETURNCMD | TPM_RIGHTBUTTON | TPM_NONOTIFY,
            point.x, point.y, 0, window, nullptr);
        DestroyMenu(menu);
        trayMenuOpen = false;
        PostMessageW(window, WM_NULL, 0, 0);
        switch (selected) {
        case 1: OpenSettings(); break;
        case 2: ToggleTemporaryInteractive(); break;
        case 3:
            settings.clickThrough = !settings.clickThrough;
            SaveSettings();
            ApplyWindowModes();
            break;
        case 4:
            settings.desktopPinned = !settings.desktopPinned;
            SaveSettings();
            ApplyWindowModes();
            break;
        case 5: StartOptimization(); break;
        case 6: DestroyWindow(window); break;
        default: break;
        }
        RestoreDesktopLayer(true);
    }

    void OpenSettings() {
        if (settingsWindow && IsWindow(settingsWindow)) {
            ShowWindow(settingsWindow, SW_SHOW);
            SetForegroundWindow(settingsWindow);
            return;
        }
        RECT owner{};
        GetWindowRect(window, &owner);
        const DWORD style = WS_POPUP | WS_CAPTION | WS_SYSMENU;
        const DWORD exStyle = WS_EX_TOOLWINDOW | WS_EX_DLGMODALFRAME;
        RECT bounds{0, 0, Scale(kSettingsWidthDip), Scale(kSettingsHeightDip)};
        AdjustWindowRectExForDpi(&bounds, style, FALSE, exStyle, static_cast<UINT>(Dpi()));
        const int width = bounds.right - bounds.left;
        const int height = bounds.bottom - bounds.top;
        int x = static_cast<int>(owner.left + (owner.right - owner.left - width) / 2);
        int y = static_cast<int>(owner.top + (owner.bottom - owner.top - height) / 2);
        MONITORINFO monitorInfo{};
        monitorInfo.cbSize = sizeof(monitorInfo);
        if (GetMonitorInfoW(MonitorFromWindow(window, MONITOR_DEFAULTTONEAREST), &monitorInfo)) {
            const RECT& work = monitorInfo.rcWork;
            x = std::clamp(x, static_cast<int>(work.left), std::max(static_cast<int>(work.left), static_cast<int>(work.right) - width));
            y = std::clamp(y, static_cast<int>(work.top), std::max(static_cast<int>(work.top), static_cast<int>(work.bottom) - height));
        }
        monitorDevices.clear();
        MonitorList monitorList{&monitorDevices};
        EnumDisplayMonitors(nullptr, nullptr, AppendMonitor, reinterpret_cast<LPARAM>(&monitorList));
        RECT fitted{x, y, x + width, y + height};
        (void)FitSettingsToWorkArea(window, fitted, style, exStyle, Dpi());
        HWND created = CreateWindowExW(exStyle,
            kSettingsClass, L"SysDash 设置", style,
            fitted.left, fitted.top, fitted.right - fitted.left, fitted.bottom - fitted.top, window, nullptr, instance, this);
        if (created) {
            ShowWindow(created, SW_SHOWNORMAL);
            UpdateWindow(created);
            SetForegroundWindow(created);
        }
    }

    void CreateSettingsControls(HWND hwnd) {
        RECT client{};
        GetClientRect(hwnd, &client);
        settingsDpi = std::max(1, std::min({static_cast<int>(GetDpiForWindow(hwnd)),
            MulDiv(client.right, 96, kSettingsWidthDip), MulDiv(client.bottom, 96, kSettingsHeightDip)}));
        settingsInitializing = true;
        settingsDirty = false;
        settingsValidationError = false;
        settingsPage = 0;
        settingsChartChoice = settings.chartStyle == ChartStyle::Donut ? kSettingsChartDonutId :
            settings.chartStyle == ChartStyle::Wave ? kSettingsChartWaveId : kSettingsChartBarsId;
        settingsThemeChoice = settings.colorTheme == ColorTheme::System ? kSettingsThemeSystemId :
            settings.colorTheme == ColorTheme::Midnight ? kSettingsThemeDarkId : kSettingsThemeLightId;
        settingsControls.clear();
        if (monitorDevices.empty()) {
            MonitorList list{&monitorDevices};
            EnumDisplayMonitors(nullptr, nullptr, AppendMonitor, reinterpret_cast<LPARAM>(&list));
        }
        auto create = [&](DWORD exStyle, const wchar_t* klass, const wchar_t* text, DWORD style,
            int x, int y, int width, int height, int id, int page = -1) {
            if (page > 0) style &= ~WS_VISIBLE;
            HWND control = CreateWindowExW(exStyle, klass, text, style, x, y, width, height,
                hwnd, id ? reinterpret_cast<HMENU>(static_cast<INT_PTR>(id)) : nullptr, instance, nullptr);
            if (control) settingsControls.push_back({control, RECT{x, y, x + width, y + height}, page, true});
            return control;
        };
        auto label = [&](const wchar_t* text, int y, int page, int x = 48, int width = 190) {
            return create(0, L"STATIC", text, WS_CHILD | WS_VISIBLE | SS_CENTERIMAGE,
                x, y, width, 30, 0, page);
        };
        auto combo = [&](int id, int y, int page, const wchar_t* const* items, int count, int selection) {
            HWND control = create(0, WC_COMBOBOXW, L"", WS_CHILD | WS_VISIBLE | WS_TABSTOP |
                CBS_DROPDOWNLIST | CBS_OWNERDRAWFIXED | CBS_HASSTRINGS | WS_VSCROLL,
                266, y, 346, 240, id, page);
            for (int i = 0; i < count; ++i) SendMessageW(control, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(items[i]));
            SendMessageW(control, CB_SETCURSEL, selection, 0);
            (void)settings_ui::AttachChoiceStyle(control, &settingsPalette);
            return control;
        };
        auto button = [&](const wchar_t* text, int x, int y, int width, int id, int page = -1) {
            HWND control = create(0, L"BUTTON", text, WS_CHILD | WS_VISIBLE | WS_TABSTOP | BS_OWNERDRAW,
                x, y, width, 36, id, page);
            (void)settings_ui::AttachButtonStyle(control);
            return control;
        };
        create(0, L"STATIC", L"组件设置", WS_CHILD | WS_VISIBLE | SS_CENTERIMAGE,
            70, 22, 420, 34, kSettingsPageTitleId);
        button(L"外观", 32, 78, 194, kSettingsAppearanceTabId);
        button(L"位置与尺寸", 230, 78, 198, kSettingsPlacementTabId);
        button(L"交互", 432, 78, 196, kSettingsInteractionTabId);
        static constexpr const wchar_t* anchors[] = {L"左上", L"上方居中", L"右上", L"左侧居中", L"正中心", L"右侧居中", L"左下", L"下方居中", L"右下", L"自由位置"};
        static constexpr const wchar_t* sizes[] = {L"紧凑 360 × 260", L"标准 420 × 300", L"宽松 500 × 360", L"自定义"};
        label(L"图表", 150, 0);
        button(L"趋势柱", 48, 180, 180, kSettingsChartBarsId, 0);
        button(L"环形图", 240, 180, 180, kSettingsChartDonutId, 0);
        button(L"波形图", 432, 180, 180, kSettingsChartWaveId, 0);
        label(L"主题", 244, 0);
        button(L"浅色模式", 48, 274, 180, kSettingsThemeLightId, 0);
        button(L"深色模式", 240, 274, 180, kSettingsThemeDarkId, 0);
        button(L"跟随系统", 432, 274, 180, kSettingsThemeSystemId, 0);
        label(L"显示器", 148, 1);
        HWND monitors = combo(kSettingsMonitorId, 148, 1, nullptr, 0, -1);
        int monitorSelection = CB_ERR;
        for (std::size_t i = 0; i < monitorDevices.size(); ++i) {
            MonitorSearch search{monitorDevices[i], nullptr};
            EnumDisplayMonitors(nullptr, nullptr, FindMonitorProc, reinterpret_cast<LPARAM>(&search));
            MONITORINFOEXW info{};
            info.cbSize = sizeof(info);
            const bool primary = search.found && GetMonitorInfoW(search.found, &info) &&
                (info.dwFlags & MONITORINFOF_PRIMARY) != 0;
            const std::wstring item = L"显示器 " + std::to_wstring(i + 1) + (primary ? L"（主显示器）" : L"");
            const LRESULT index = SendMessageW(monitors, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(item.c_str()));
            if (monitorDevices[i] == settings.monitorDevice) monitorSelection = static_cast<int>(index);
        }
        if (monitorSelection == CB_ERR && !monitorDevices.empty()) monitorSelection = 0;
        SendMessageW(monitors, CB_SETCURSEL, monitorSelection, 0);
        label(L"桌面位置", 202, 1);
        combo(kSettingsAnchorId, 202, 1, anchors, 10, static_cast<int>(settings.anchor));
        label(L"尺寸", 264, 1);
        int sizeSelection = 3;
        if (settings.widthDip == 360 && settings.heightDip == 260) sizeSelection = 0;
        else if (settings.widthDip == 420 && settings.heightDip == 300) sizeSelection = 1;
        else if (settings.widthDip == 500 && settings.heightDip == 360) sizeSelection = 2;
        combo(kSettingsSizeId, 264, 1, sizes, 4, sizeSelection);
        label(L"宽 × 高", 312, 1);
        HWND widthInput = create(0, L"EDIT", std::to_wstring(settings.widthDip).c_str(),
            WS_CHILD | WS_VISIBLE | WS_TABSTOP | ES_NUMBER | ES_AUTOHSCROLL,
            278, 319, 124, 19, kSettingsWidthId, 1);
        label(L"×", 312, 1, 426, 26);
        HWND heightInput = create(0, L"EDIT", std::to_wstring(settings.heightDip).c_str(),
            WS_CHILD | WS_VISIBLE | WS_TABSTOP | ES_NUMBER | ES_AUTOHSCROLL,
            476, 319, 124, 19, kSettingsHeightId, 1);
        SendMessageW(widthInput, EM_SETLIMITTEXT, 3, 0);
        SendMessageW(heightInput, EM_SETLIMITTEXT, 3, 0);
        EnableWindow(widthInput, sizeSelection == 3);
        EnableWindow(heightInput, sizeSelection == 3);
        create(0, L"STATIC", L"自定义范围：宽 340–560，高 240–420。",
            WS_CHILD | WS_VISIBLE | SS_CENTERIMAGE, 48, 358, 564, 26, 0, 1);
        auto check = [&](int id, int y, bool checked, const wchar_t* title, const wchar_t* hint, int hintId = 0) {
            HWND control = create(0, L"BUTTON", title, WS_CHILD | WS_VISIBLE | WS_TABSTOP | BS_AUTOCHECKBOX,
                48, y, 564, 30, id, 2);
            settings_ui::AttachCheckStyle(control, &settingsPalette);
            SendMessageW(control, BM_SETCHECK, checked ? BST_CHECKED : BST_UNCHECKED, 0);
            create(0, L"STATIC", hint, WS_CHILD | WS_VISIBLE, 75, y + 32, 537, 26, hintId, 2);
        };
        check(kSettingsPinnedId, 148, settings.desktopPinned, L"固定在桌面背景层", L"让组件随桌面显示。");
        check(kSettingsThroughId, 230, settings.clickThrough, L"鼠标点击穿透", L"开启后，通过托盘菜单临时操作组件。");
        if (!hiddenSmokeTest) startupShortcut = startup::UserShortcut();
        const auto registration = startup::Read(startupShortcut);
        startupEnabled = registration == startup::State::On;
        const wchar_t* hint = registration == startup::State::OtherCopy ? L"启动项指向其他位置。勾选并应用，改用当前版本。" :
            registration == startup::State::Unavailable ? L"无法读取启动项，请检查启动文件夹中的同名快捷方式。" : kStartupHint;
        check(kSettingsStartupId, 312, startupEnabled, L"开机自启动", hint, kSettingsStartupHintId);
        EnableWindow(GetDlgItem(hwnd, kSettingsStartupId), registration != startup::State::Unavailable);
        create(0, L"STATIC", L"", WS_CHILD | WS_VISIBLE | SS_CENTERIMAGE,
            28, 430, 310, 30, kSettingsStatusId);
        button(L"取消", 350, 426, 86, kSettingsCancelId);
        button(L"应用", 446, 426, 86, kSettingsApplyId);
        button(L"确定", 542, 426, 90, kSettingsOkId);
        LayoutSettingsControls();
        settingsInitializing = false;
        EnableWindow(GetDlgItem(hwnd, kSettingsApplyId), FALSE);
    }

    void SelectSettingsPage(int page) {
        if (!settingsWindow || page < 0 || page > 2) return;
        settingsPage = page;
        for (const auto& control : settingsControls) {
            if (control.page >= 0) ShowWindow(control.window, control.page == page ? SW_SHOWNA : SW_HIDE);
        }
        RedrawWindow(settingsWindow, nullptr, nullptr, RDW_INVALIDATE | RDW_ERASE | RDW_ALLCHILDREN);
    }

    void MarkSettingsDirty() {
        if (settingsInitializing || !settingsWindow) return;
        settingsDirty = true;
        settingsValidationError = false;
        SetDlgItemTextW(settingsWindow, kSettingsStatusId, L"有未应用的更改。");
        EnableWindow(GetDlgItem(settingsWindow, kSettingsApplyId), TRUE);
    }

    void UpdateSettingsSizeInputs() {
        if (!settingsWindow) return;
        const LRESULT selection = SendDlgItemMessageW(settingsWindow, kSettingsSizeId, CB_GETCURSEL, 0, 0);
        static constexpr int widths[] = {360, 420, 500};
        static constexpr int heights[] = {260, 300, 360};
        if (selection >= 0 && selection <= 2) {
            SetDlgItemTextW(settingsWindow, kSettingsWidthId, std::to_wstring(widths[selection]).c_str());
            SetDlgItemTextW(settingsWindow, kSettingsHeightId, std::to_wstring(heights[selection]).c_str());
        }
        EnableWindow(GetDlgItem(settingsWindow, kSettingsWidthId), selection == 3);
        EnableWindow(GetDlgItem(settingsWindow, kSettingsHeightId), selection == 3);
    }

    bool ApplySettingsFromDialog(HWND hwnd, bool closeAfterApply = false) {
        const LRESULT anchor = SendDlgItemMessageW(hwnd, kSettingsAnchorId, CB_GETCURSEL, 0, 0);
        const LRESULT size = SendDlgItemMessageW(hwnd, kSettingsSizeId, CB_GETCURSEL, 0, 0);
        const LRESULT monitor = SendDlgItemMessageW(hwnd, kSettingsMonitorId, CB_GETCURSEL, 0, 0);
        Settings next = settings;
        const Anchor oldAnchor = settings.anchor;
        RECT oldRect{};
        GetWindowRect(window, &oldRect);
        if (settingsChartChoice == kSettingsChartBarsId) next.chartStyle = ChartStyle::Bars;
        else if (settingsChartChoice == kSettingsChartDonutId) next.chartStyle = ChartStyle::Donut;
        else if (settingsChartChoice == kSettingsChartWaveId) next.chartStyle = ChartStyle::Wave;
        if (settingsThemeChoice == kSettingsThemeLightId) next.colorTheme = ColorTheme::Daylight;
        else if (settingsThemeChoice == kSettingsThemeDarkId) next.colorTheme = ColorTheme::Midnight;
        else if (settingsThemeChoice == kSettingsThemeSystemId) next.colorTheme = ColorTheme::System;
        if (anchor >= 0 && anchor <= 9) next.anchor = static_cast<Anchor>(anchor);
        if (size == 0) { next.widthDip = 360; next.heightDip = 260; }
        else if (size == 1) { next.widthDip = 420; next.heightDip = 300; }
        else if (size == 2) { next.widthDip = 500; next.heightDip = 360; }
        else if (size == 3) {
            wchar_t widthText[32]{};
            wchar_t heightText[32]{};
            GetDlgItemTextW(hwnd, kSettingsWidthId, widthText, ARRAYSIZE(widthText));
            GetDlgItemTextW(hwnd, kSettingsHeightId, heightText, ARRAYSIZE(heightText));
            wchar_t* widthEnd{};
            wchar_t* heightEnd{};
            const long customWidth = std::wcstol(widthText, &widthEnd, 10);
            const long customHeight = std::wcstol(heightText, &heightEnd, 10);
            if (widthEnd == widthText || *widthEnd != L'\0' || heightEnd == heightText || *heightEnd != L'\0' ||
                customWidth < 340 || customWidth > 560 || customHeight < 240 || customHeight > 420) {
                SelectSettingsPage(1);
                settingsValidationError = true;
                SetDlgItemTextW(hwnd, kSettingsStatusId, L"尺寸无效：宽 340–560，高 240–420。");
                if (!hiddenSmokeTest) SetFocus((widthEnd == widthText || *widthEnd != L'\0' || customWidth < 340 || customWidth > 560)
                    ? GetDlgItem(hwnd, kSettingsWidthId) : GetDlgItem(hwnd, kSettingsHeightId));
                return false;
            }
            next.widthDip = static_cast<int>(customWidth);
            next.heightDip = static_cast<int>(customHeight);
        }
        if (monitor >= 0 && static_cast<std::size_t>(monitor) < monitorDevices.size()) {
            next.monitorDevice = monitorDevices[static_cast<std::size_t>(monitor)];
        }
        next.desktopPinned = SendDlgItemMessageW(hwnd, kSettingsPinnedId, BM_GETCHECK, 0, 0) == BST_CHECKED;
        next.clickThrough = SendDlgItemMessageW(hwnd, kSettingsThroughId, BM_GETCHECK, 0, 0) == BST_CHECKED;
        if (oldAnchor != next.anchor) {
            if (next.anchor == Anchor::Free) {
                HMONITOR currentMonitor = MonitorFromWindow(window, MONITOR_DEFAULTTONEAREST);
                MONITORINFO currentInfo{};
                currentInfo.cbSize = sizeof(currentInfo);
                if (GetMonitorInfoW(currentMonitor, &currentInfo)) {
                    next.offsetXDip = MulDiv(oldRect.left - currentInfo.rcWork.left, 96, Dpi());
                    next.offsetYDip = MulDiv(oldRect.top - currentInfo.rcWork.top, 96, Dpi());
                }
            } else {
                next.offsetXDip = 0;
                next.offsetYDip = 0;
            }
        }
        const bool startOnLogin = SendDlgItemMessageW(hwnd, kSettingsStartupId, BM_GETCHECK, 0, 0) == BST_CHECKED;
        if (startOnLogin != startupEnabled) {
            if (!startup::SetEnabled(startupShortcut, startOnLogin)) {
                SelectSettingsPage(2);
                settingsValidationError = true;
                SetDlgItemTextW(hwnd, kSettingsStatusId, L"无法更改自启动，请检查启动文件夹。");
                return false;
            }
            startupEnabled = startOnLogin;
            SetDlgItemTextW(hwnd, kSettingsStartupHintId, kStartupHint);
        }
        settings = std::move(next);
        SaveSettings();
        Reposition(true);
        ApplyWindowModes();
        settingsDirty = false;
        settingsValidationError = false;
        SetDlgItemTextW(hwnd, kSettingsStatusId, L"设置已应用。");
        EnableWindow(GetDlgItem(hwnd, kSettingsApplyId), FALSE);
        if (closeAfterApply) DestroyWindow(hwnd);
        return true;
    }

    bool BeginOptimization() {
        if (optimizationBusy.exchange(true)) return false;
        KillTimer(window, kActionStatusTimerId);
        optimizationStatus = L"请求授权…";
        Render();
        return true;
    }

    void CompleteOptimization(const MemoryOptimizationResult& result) {
        KillTimer(window, kCompletionTimerId);
        optimizationBusy.store(false);
        switch (result.outcome) {
        case MemoryOptimizationOutcome::Completed: {
            const auto megabytes = result.positiveDeltaBytes / (1024ULL * 1024ULL);
            optimizationStatus = L"完成 +" + std::to_wstring(megabytes) + L" MB";
            break;
        }
        case MemoryOptimizationOutcome::Cancelled:
            optimizationStatus = L"已取消";
            break;
        case MemoryOptimizationOutcome::TimedOut:
            optimizationStatus = L"执行超时";
            break;
        default:
            optimizationStatus = L"优化失败";
            break;
        }
        if (!hiddenSmokeTest) SetTimer(window, kActionStatusTimerId, 6000, nullptr);
        Render();
    }

    void StartOptimization() {
        if (hiddenSmokeTest || !BeginOptimization()) return;
        try {
            auto task = std::make_shared<OptimizationTask>();
            std::thread([task]() {
                const MemoryOptimizationResult result = RunElevatedMemoryOptimization();
                {
                    std::lock_guard<std::mutex> lock(task->mutex);
                    task->result = result;
                }
                task->done.store(true);
            }).detach();
            optimizationTask = std::move(task);
            SetTimer(window, kCompletionTimerId, 250, nullptr);
        } catch (...) {
            KillTimer(window, kCompletionTimerId);
            MemoryOptimizationResult result{};
            result.outcome = MemoryOptimizationOutcome::LaunchFailed;
            CompleteOptimization(result);
        }
    }

    bool CheckHiddenSettings(const std::wstring& outputDirectory = {}) {
        // Exercise real shell links in a new private directory, never in Startup.
        if (!hiddenSmokeTest) return false;
        std::error_code tempError;
        const auto temp = std::filesystem::temp_directory_path(tempError);
        if (tempError) return false;
        const auto scratch = temp / (L"SysDash 启动测试 " + std::to_wstring(GetCurrentProcessId()) +
            L"-" + std::to_wstring(GetTickCount64()));
        if (!CreateDirectoryW(scratch.c_str(), nullptr)) return false;
        startupShortcut = scratch / L"SysDashWidget.lnk";
        struct Cleanup {
            const std::filesystem::path& folder;
            const std::filesystem::path& shortcut;
            ~Cleanup() {
                DeleteFileW(shortcut.c_str());
                RemoveDirectoryW(shortcut.c_str());
                RemoveDirectoryW(folder.c_str());
            }
        } cleanup{scratch, startupShortcut};
        const Settings original = settings;
        const HWND foreground = GetForegroundWindow();
        RECT bounds{0, 0, Scale(kSettingsWidthDip), Scale(kSettingsHeightDip)};
        const DWORD style = WS_POPUP | WS_CAPTION | WS_SYSMENU;
        const DWORD exStyle = WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE;
        AdjustWindowRectExForDpi(&bounds, style, FALSE, exStyle, static_cast<UINT>(Dpi()));
        HWND dialog = CreateWindowExW(exStyle, kSettingsClass, L"Hidden settings check", style,
            0, 0, bounds.right - bounds.left, bounds.bottom - bounds.top,
            window, nullptr, instance, this);
        if (!dialog) return false;
        std::wstring failureStage = L"initial controls";
        auto fail = [&]() {
            if (!outputDirectory.empty()) {
                std::wofstream report(std::filesystem::path(outputDirectory) / L"settings-ui-failure.txt",
                    std::ios::trunc);
                if (report) report << failureStage << L'\n';
            }
            if (IsWindow(dialog)) DestroyWindow(dialog);
            settings = original;
            Reposition(true);
            ApplyWindowModes();
            return false;
        };
        failureStage = L"choice controls and labels";
        const bool selectorsValid = !IsWindowVisible(dialog) &&
            settingsChartChoice == kSettingsChartBarsId && settingsThemeChoice == kSettingsThemeLightId &&
            GetClassLongPtrW(dialog, GCLP_HICON) == reinterpret_cast<ULONG_PTR>(appIcon) &&
            GetClassLongPtrW(dialog, GCLP_HICONSM) == reinterpret_cast<ULONG_PTR>(smallAppIcon) &&
            GetDlgItem(dialog, kSettingsBackgroundId) == nullptr &&
            GetDlgItem(dialog, kSettingsTileId) == nullptr &&
            GetDlgItem(dialog, kSettingsChartId) == nullptr &&
            GetDlgItem(dialog, kSettingsThemeId) == nullptr &&
            GetDlgItem(dialog, kSettingsChartBarsId) &&
            GetDlgItem(dialog, kSettingsChartDonutId) &&
            GetDlgItem(dialog, kSettingsChartWaveId) &&
            GetDlgItem(dialog, kSettingsThemeLightId) &&
            GetDlgItem(dialog, kSettingsThemeDarkId) &&
            GetDlgItem(dialog, kSettingsThemeSystemId) &&
            SendDlgItemMessageW(dialog, kSettingsAnchorId, CB_GETCOUNT, 0, 0) == 10 &&
            SendDlgItemMessageW(dialog, kSettingsMonitorId, CB_GETCOUNT, 0, 0) > 0 &&
            SendDlgItemMessageW(dialog, kSettingsSizeId, CB_GETCOUNT, 0, 0) == 4 &&
            GetDlgItem(dialog, kSettingsAppearanceTabId) &&
            GetDlgItem(dialog, kSettingsPlacementTabId) &&
            GetDlgItem(dialog, kSettingsInteractionTabId) &&
            IsWindowEnabled(GetDlgItem(dialog, kSettingsStartupId)) &&
            SendDlgItemMessageW(dialog, kSettingsStartupId, BM_GETCHECK, 0, 0) == BST_UNCHECKED;
        wchar_t chartBarsLabel[32]{};
        wchar_t chartDonutLabel[32]{};
        wchar_t chartWaveLabel[32]{};
        wchar_t themeLightLabel[32]{};
        wchar_t themeDarkLabel[32]{};
        wchar_t themeSystemLabel[32]{};
        GetDlgItemTextW(dialog, kSettingsChartBarsId, chartBarsLabel, ARRAYSIZE(chartBarsLabel));
        GetDlgItemTextW(dialog, kSettingsChartDonutId, chartDonutLabel, ARRAYSIZE(chartDonutLabel));
        GetDlgItemTextW(dialog, kSettingsChartWaveId, chartWaveLabel, ARRAYSIZE(chartWaveLabel));
        GetDlgItemTextW(dialog, kSettingsThemeLightId, themeLightLabel, ARRAYSIZE(themeLightLabel));
        GetDlgItemTextW(dialog, kSettingsThemeDarkId, themeDarkLabel, ARRAYSIZE(themeDarkLabel));
        GetDlgItemTextW(dialog, kSettingsThemeSystemId, themeSystemLabel, ARRAYSIZE(themeSystemLabel));
        if (!selectorsValid || lstrcmpW(chartBarsLabel, L"趋势柱") != 0 ||
            lstrcmpW(chartDonutLabel, L"环形图") != 0 || lstrcmpW(chartWaveLabel, L"波形图") != 0 ||
            lstrcmpW(themeLightLabel, L"浅色模式") != 0 || lstrcmpW(themeDarkLabel, L"深色模式") != 0 ||
            lstrcmpW(themeSystemLabel, L"跟随系统") != 0 || settingsControls.size() < 29) return fail();
        if (!outputDirectory.empty()) {
            failureStage = L"prepare PNG output";
            std::error_code error;
            std::filesystem::create_directories(outputDirectory, error);
            if (error) return fail();
        }
        for (const int testDpi : {96, 144, 192}) {
            settingsDpi = testDpi;
            RECT scaled{0, 0, MulDiv(kSettingsWidthDip, testDpi, 96), MulDiv(kSettingsHeightDip, testDpi, 96)};
            AdjustWindowRectExForDpi(&scaled, style, FALSE, exStyle, static_cast<UINT>(GetDpiForWindow(dialog)));
            SetWindowPos(dialog, nullptr, 0, 0, scaled.right - scaled.left, scaled.bottom - scaled.top,
                SWP_NOZORDER | SWP_NOACTIVATE);
            LayoutSettingsControls();
            for (int page = 0; page < 3; ++page) {
                failureStage = L"layout dpi " + std::to_wstring(testDpi) + L" page " + std::to_wstring(page);
                const bool dirtyBeforeNavigation = settingsDirty;
                SendMessageW(dialog, WM_COMMAND, MAKEWPARAM(page == 0 ? kSettingsAppearanceTabId : page == 1 ? kSettingsPlacementTabId : kSettingsInteractionTabId, BN_CLICKED), 0);
                if (settingsPage != page || settingsDirty != dirtyBeforeNavigation || IsWindowVisible(dialog)) return fail();
                RECT client{};
                GetClientRect(dialog, &client);
                std::vector<RECT> visibleRects;
                for (const auto& control : settingsControls) {
                    const bool visible = (GetWindowLongPtrW(control.window, GWL_STYLE) & WS_VISIBLE) != 0;
                    if (visible != (control.page < 0 || control.page == page)) return fail();
                    if (!visible || !control.validateBounds) continue;
                    RECT rect{};
                    if (!GetWindowRect(control.window, &rect)) return fail();
                    MapWindowPoints(nullptr, dialog, reinterpret_cast<POINT*>(&rect), 2);
                    if (rect.right <= rect.left || rect.bottom <= rect.top || rect.left < 0 || rect.top < 0 ||
                        rect.right > client.right || rect.bottom > client.bottom) return fail();
                    for (const RECT& other : visibleRects) {
                        RECT overlap{};
                        if (IntersectRect(&overlap, &rect, &other)) return fail();
                    }
                    visibleRects.push_back(rect);
                }
                if (!outputDirectory.empty()) {
                    const auto png = std::filesystem::path(outputDirectory) /
                        (L"settings-" + std::to_wstring(page) + L"-" + std::to_wstring(testDpi) + L".png");
                    if (!ExportHiddenSettingsPng(dialog, png.wstring())) return fail();
                }
            }
        }
        // Dialog navigation must not replace custom button drawing or save values.
        failureStage = L"default button drawing";
        const HWND okButton = GetDlgItem(dialog, kSettingsOkId);
        SendMessageW(okButton, BM_SETSTYLE, BS_DEFPUSHBUTTON, FALSE);
        if ((GetWindowLongPtrW(okButton, GWL_STYLE) & BS_TYPEMASK) != BS_OWNERDRAW) return fail();
        failureStage = L"startup checkbox setup";
        SendDlgItemMessageW(dialog, kSettingsStartupId, BM_CLICK, 0, 0);
        if (!settingsDirty || !IsWindowEnabled(GetDlgItem(dialog, kSettingsApplyId)) ||
            startup::Read(startupShortcut) != startup::State::Off) return fail();
        failureStage = L"choice button clicks";
        for (const int choice : {kSettingsChartDonutId, kSettingsChartWaveId}) {
            SendMessageW(dialog, WM_COMMAND, MAKEWPARAM(choice, BN_CLICKED), 0);
            if (settingsChartChoice != choice) return fail();
        }
        for (const int choice : {kSettingsThemeDarkId, kSettingsThemeSystemId}) {
            SendMessageW(dialog, WM_COMMAND, MAKEWPARAM(choice, BN_CLICKED), 0);
            if (settingsThemeChoice != choice) return fail();
        }
        SelectSettingsPage(0);
        if (!settingsDirty || !IsWindowEnabled(GetDlgItem(dialog, kSettingsApplyId)) ||
            settingsChartChoice != kSettingsChartWaveId || settingsThemeChoice != kSettingsThemeSystemId ||
            settings.chartStyle != original.chartStyle || settings.colorTheme != original.colorTheme) return fail();
        failureStage = L"size presets and invalid dimensions";
        for (int size = 0; size < 4; ++size) {
            SendDlgItemMessageW(dialog, kSettingsSizeId, CB_SETCURSEL, size, 0);
            SendMessageW(dialog, WM_COMMAND, MAKEWPARAM(kSettingsSizeId, CBN_SELCHANGE), 0);
            if ((IsWindowEnabled(GetDlgItem(dialog, kSettingsWidthId)) != FALSE) != (size == 3) ||
                (IsWindowEnabled(GetDlgItem(dialog, kSettingsHeightId)) != FALSE) != (size == 3)) return fail();
        }
        SetDlgItemTextW(dialog, kSettingsWidthId, L"339");
        SetDlgItemTextW(dialog, kSettingsHeightId, L"300");
        if (ApplySettingsFromDialog(dialog) || !settingsValidationError || settingsPage != 1 ||
            settings.widthDip != original.widthDip || !IsWindow(dialog) ||
            startup::Read(startupShortcut) != startup::State::Off) return fail();
        failureStage = L"startup conflict handling";
        SetDlgItemTextW(dialog, kSettingsWidthId, L"440");
        SetDlgItemTextW(dialog, kSettingsHeightId, L"320");
        // A conflict appearing while the dialog is open must survive a failed OK.
        if (!CreateDirectoryW(startupShortcut.c_str(), nullptr) || ApplySettingsFromDialog(dialog, true) ||
            !IsWindow(dialog) || !settingsValidationError || settingsPage != 2 ||
            settings.widthDip != original.widthDip || !RemoveDirectoryW(startupShortcut.c_str())) return fail();
        failureStage = L"apply selected chart and theme";
        if (!ApplySettingsFromDialog(dialog) || !IsWindow(dialog) || settingsDirty || settingsValidationError ||
            IsWindowEnabled(GetDlgItem(dialog, kSettingsApplyId)) || settings.chartStyle != ChartStyle::Wave ||
            settings.colorTheme != ColorTheme::System || settings.widthDip != 440 || settings.heightDip != 320 ||
            startup::Read(startupShortcut) != startup::State::On) return fail();
        failureStage = L"dark theme mapping";
        SendMessageW(dialog, WM_COMMAND, MAKEWPARAM(kSettingsThemeDarkId, BN_CLICKED), 0);
        if (settingsThemeChoice != kSettingsThemeDarkId || !ApplySettingsFromDialog(dialog) ||
            settings.colorTheme != ColorTheme::Midnight) return fail();
        failureStage = L"system theme mapping";
        SendMessageW(dialog, WM_COMMAND, MAKEWPARAM(kSettingsThemeSystemId, BN_CLICKED), 0);
        if (settingsThemeChoice != kSettingsThemeSystemId || !ApplySettingsFromDialog(dialog) ||
            settings.colorTheme != ColorTheme::System) return fail();
        failureStage = L"cancel and reopen";
        SendDlgItemMessageW(dialog, kSettingsStartupId, BM_CLICK, 0, 0);
        SendMessageW(dialog, WM_COMMAND, MAKEWPARAM(kSettingsChartBarsId, BN_CLICKED), 0);
        SendMessageW(dialog, WM_COMMAND, kSettingsCancelId, 0);
        if (IsWindow(dialog) || settings.chartStyle != ChartStyle::Wave ||
            startup::Read(startupShortcut) != startup::State::On) return fail();
        // A fresh hidden dialog must load the applied values; OK closes it.
        dialog = CreateWindowExW(exStyle, kSettingsClass, L"Hidden settings reopen", style,
            0, 0, bounds.right - bounds.left, bounds.bottom - bounds.top, window, nullptr, instance, this);
        if (!dialog || settingsChartChoice != kSettingsChartWaveId ||
            settingsThemeChoice != kSettingsThemeSystemId ||
            SendDlgItemMessageW(dialog, kSettingsStartupId, BM_GETCHECK, 0, 0) != BST_CHECKED) return fail();
        SelectSettingsPage(2);
        SendDlgItemMessageW(dialog, kSettingsStartupId, BM_CLICK, 0, 0);
        if (!ApplySettingsFromDialog(dialog, true) || IsWindow(dialog) ||
            startup::Read(startupShortcut) != startup::State::Off) return fail();
        settings = original;
        Reposition(true);
        ApplyWindowModes();
        const bool passed = !IsWindowVisible(window) && GetForegroundWindow() == foreground;
        if (passed && !outputDirectory.empty()) {
            std::error_code error;
            std::filesystem::remove(std::filesystem::path(outputDirectory) / L"settings-ui-failure.txt", error);
        }
        return passed;
    }

    void CheckOptimizationCompletion() {
        if (!optimizationTask || !optimizationTask->done.load()) return;
        std::optional<MemoryOptimizationResult> result;
        {
            std::lock_guard<std::mutex> lock(optimizationTask->mutex);
            result = optimizationTask->result;
        }
        optimizationTask.reset();
        MemoryOptimizationResult completed{};
        completed.outcome = MemoryOptimizationOutcome::ProtocolError;
        if (result) completed = *result;
        CompleteOptimization(completed);
    }

    LRESULT HandleMain(HWND hwnd, UINT message, WPARAM wp, LPARAM lp) {
        if (taskbarCreated != 0 && message == taskbarCreated && !hiddenSmokeTest) {
            AddTrayIcon();
            if (!inSizeMove) Reposition();
            ApplyWindowModes();
            return 0;
        }
        switch (message) {
        case WM_CREATE:
            taskbarCreated = RegisterWindowMessageW(L"TaskbarCreated");
            if (!hiddenSmokeTest) AddTrayIcon();
            Reposition();
            return 0;
        case WM_TIMER:
            if (wp == kSmokeTimerId && hiddenSmokeTest) DestroyWindow(hwnd);
            else if (wp == kCompletionTimerId) CheckOptimizationCompletion();
            else if (wp == kActionStatusTimerId) {
                KillTimer(hwnd, kActionStatusTimerId);
                optimizationStatus.clear();
                Render();
            }
            else if (wp == kClickThroughTimerId) {
                POINT cursor{};
                const bool desktopForeground = IsDesktopForeground();
                if (GetCursorPos(&cursor)) UpdateClickThroughActionHitTest(desktopForeground, cursor);
                SetTimer(hwnd, kClickThroughTimerId, desktopForeground ? 32U : 500U, nullptr);
            }
            else if (wp == kAnimationTimerId) { ++animationFrames; Render(); }
            else if (wp == kDesktopPollTimerId) RefreshDesktopLayer();
            else if (wp == kDesktopSettleTimerId) {
                KillTimer(hwnd, kDesktopSettleTimerId);
                if (desktopRechecks) {
                    RefreshDesktopLayer(true);
                    if (--desktopRechecks && !SetTimer(hwnd, kDesktopSettleTimerId, 400, nullptr))
                        desktopRechecks = 0;
                }
            }
            return 0;
        case kDesktopChanged:
            RefreshDesktopLayer(true);
            QueueDesktopRechecks();
            return 0;
        case kRenderMessage:
            if (samplingFailed.load()) status = L"采样暂不可用";
            if (retryTrayAt && GetTickCount64() >= retryTrayAt) AddTrayIcon();
            CheckOptimizationCompletion();
            if (!desktopPolling) RestoreDesktopLayer();
            Render();
            return 0;
        case WM_ACTIVATE:
            if (LOWORD(wp) == WA_INACTIVE && !hiddenSmokeTest) PostMessageW(hwnd, kDesktopChanged, 0, 0);
            return DefWindowProcW(hwnd, message, wp, lp);
        case WM_NCCALCSIZE:
            // Keep native sizing behavior while removing every standard border.
            return 0;
        case WM_MOUSEACTIVATE:
            return MA_NOACTIVATE;
        case WM_ERASEBKGND:
            return 1;
        case WM_PAINT: {
            PAINTSTRUCT paint{};
            BeginPaint(hwnd, &paint);
            EndPaint(hwnd, &paint);
            Render();
            return 0;
        }
        case WM_GETMINMAXINFO: {
            auto* limits = reinterpret_cast<MINMAXINFO*>(lp);
            limits->ptMinTrackSize = POINT{Scale(340), Scale(240)};
            limits->ptMaxTrackSize = POINT{Scale(560), Scale(420)};
            return 0;
        }
        case WM_MOUSEMOVE: {
            TRACKMOUSEEVENT track{sizeof(track), TME_LEAVE, hwnd, 0};
            TrackMouseEvent(&track);
            POINT cursor{};
            if (GetCursorPos(&cursor)) UpdateClickThroughActionHitTest(IsDesktopForeground(), cursor);
            return 0;
        }
        case WM_MOUSELEAVE:
            UpdateClickThroughActionHitTest(false, POINT{-1, -1});
            return 0;
        case WM_SIZE:
            if (wp != SIZE_MINIMIZED && LOWORD(lp) != 0 && HIWORD(lp) != 0) {
                widthPx = LOWORD(lp);
                heightPx = HIWORD(lp);
                PostMessageW(hwnd, kRenderMessage, 0, 0);
            }
            return 0;
        case WM_DISPLAYCHANGE:
        case WM_SETTINGCHANGE:
            Reposition();
            ApplyWindowModes();
            return 0;
        case WM_DPICHANGED: {
            const RECT* suggested = reinterpret_cast<const RECT*>(lp);
            SetWindowPos(hwnd, nullptr, suggested->left, suggested->top,
                suggested->right - suggested->left, suggested->bottom - suggested->top,
                SWP_NOZORDER | SWP_NOACTIVATE);
            if (!inSizeMove) Reposition();
            return 0;
        }
        case WM_NCHITTEST: {
            POINT point{GET_X_LPARAM(lp), GET_Y_LPARAM(lp)};
            RECT rect{};
            GetWindowRect(hwnd, &rect);
            if (layout::HitsMemoryAction(point.x - rect.left, point.y - rect.top, widthPx, heightPx))
                return HTCLIENT;
            if (settings.clickThrough && !temporaryInteractive) return HTTRANSPARENT;
            const int gripX = MulDiv(Scale(16), widthPx, Scale(kBaseWidth));
            const int gripY = MulDiv(Scale(16), heightPx, Scale(kBaseHeight));
            const bool left = point.x < rect.left + gripX;
            const bool right = point.x >= rect.right - gripX;
            const bool top = point.y < rect.top + gripY;
            const bool bottom = point.y >= rect.bottom - gripY;
            if (top && left) return HTTOPLEFT;
            if (top && right) return HTTOPRIGHT;
            if (bottom && left) return HTBOTTOMLEFT;
            if (bottom && right) return HTBOTTOMRIGHT;
            if (left) return HTLEFT;
            if (right) return HTRIGHT;
            if (top) return HTTOP;
            if (bottom) return HTBOTTOM;
            if (point.y < rect.top + MulDiv(46, heightPx, kBaseHeight)) return HTCAPTION;
            return HTCLIENT;
        }
        case WM_LBUTTONUP: {
            const int x = GET_X_LPARAM(lp);
            const int y = GET_Y_LPARAM(lp);
            if (layout::HitsMemoryAction(x, y, widthPx, heightPx)) StartOptimization();
            return 0;
        }
        case WM_ENTERSIZEMOVE:
            inSizeMove = true;
            return 0;
        case WM_EXITSIZEMOVE: {
            inSizeMove = false;
            HMONITOR monitor = MonitorFromWindow(hwnd, MONITOR_DEFAULTTONEAREST);
            MONITORINFOEXW info{};
            info.cbSize = sizeof(info);
            if (GetMonitorInfoW(monitor, &info)) {
                settings.monitorDevice = info.szDevice;
                RECT current{};
                GetWindowRect(hwnd, &current);
                settings.anchor = Anchor::Free;
                settings.offsetXDip = MulDiv(current.left - info.rcWork.left, 96, Dpi());
                settings.offsetYDip = MulDiv(current.top - info.rcWork.top, 96, Dpi());
                settings.widthDip = std::clamp(MulDiv(current.right - current.left, 96, Dpi()), 340, 560);
                settings.heightDip = std::clamp(MulDiv(current.bottom - current.top, 96, Dpi()), 240, 420);
                SaveSettings();
            }
            Render();
            return 0;
        }
        case kTrayCallback:
            if (LOWORD(lp) == WM_RBUTTONUP || LOWORD(lp) == WM_CONTEXTMENU) {
                POINT point{};
                GetCursorPos(&point);
                ShowTrayMenu(point);
            } else if (LOWORD(lp) == WM_LBUTTONUP || LOWORD(lp) == NIN_SELECT) {
                ToggleTemporaryInteractive();
            }
            return 0;
        case WM_CLOSE:
            DestroyWindow(hwnd);
            return 0;
        case WM_QUERYENDSESSION:
            SaveSettings();
            return TRUE;
        case WM_DESTROY:
            StopDesktopRecovery();
            notificationTarget.store(nullptr);
            KillTimer(hwnd, kCompletionTimerId);
            KillTimer(hwnd, kSmokeTimerId);
            KillTimer(hwnd, kAnimationTimerId);
            KillTimer(hwnd, kActionStatusTimerId);
            KillTimer(hwnd, kClickThroughTimerId);
            RemoveTrayIcon();
            SaveSettings();
            PostQuitMessage(0);
            return 0;
        case WM_NCDESTROY:
            window = nullptr;
            SetWindowLongPtrW(hwnd, GWLP_USERDATA, 0);
            return DefWindowProcW(hwnd, message, wp, lp);
        default:
            return DefWindowProcW(hwnd, message, wp, lp);
        }
    }

    void PaintSettingsBackground(HWND hwnd, HDC dc) const {
        settings_ui::PaintBackground(hwnd, dc, settingsDpi, settingsPalette, settingsPage);
        if (!dc) return;
        const int size = std::max(1, MulDiv(32, settingsDpi, 96));
        DrawIconEx(dc, MulDiv(28, settingsDpi, 96), MulDiv(23, settingsDpi, 96),
            appIcon, size, size, 0, nullptr, DI_NORMAL);
    }

    LRESULT HandleSettings(HWND hwnd, UINT message, WPARAM wp, LPARAM lp) {
        switch (message) {
        case WM_CREATE:
            CreateSettingsControls(hwnd);
            return 0;
        case WM_ERASEBKGND: {
            PaintSettingsBackground(hwnd, reinterpret_cast<HDC>(wp));
            return 1;
        }
        case WM_PAINT: {
            PAINTSTRUCT paint{};
            const HDC dc = BeginPaint(hwnd, &paint);
            PaintSettingsBackground(hwnd, dc);
            EndPaint(hwnd, &paint);
            return 0;
        }
        case WM_PRINTCLIENT:
            PaintSettingsBackground(hwnd, reinterpret_cast<HDC>(wp));
            return 0;
        case WM_DRAWITEM: {
            const auto* item = reinterpret_cast<const DRAWITEMSTRUCT*>(lp);
            if (item && item->CtlType == ODT_COMBOBOX) {
                settings_ui::DrawChoiceItem(*item, settingsDpi, settingsPalette);
                return TRUE;
            }
            if (!item || item->CtlType != ODT_BUTTON) break;
            const int id = static_cast<int>(item->CtlID);
            const int page = id == kSettingsAppearanceTabId ? 0 : id == kSettingsPlacementTabId ? 1
                : id == kSettingsInteractionTabId ? 2 : -1;
            const bool chartChoice = id == kSettingsChartBarsId || id == kSettingsChartDonutId ||
                id == kSettingsChartWaveId;
            const bool themeChoice = id == kSettingsThemeLightId || id == kSettingsThemeDarkId ||
                id == kSettingsThemeSystemId;
            const bool selected = page >= 0 ? page == settingsPage : chartChoice
                ? id == settingsChartChoice : themeChoice && id == settingsThemeChoice;
            settings_ui::DrawButton(*item, settingsDpi, settingsPalette, selected,
                id == kSettingsOkId, page >= 0);
            return TRUE;
        }
        case WM_MEASUREITEM: {
            auto* item = reinterpret_cast<MEASUREITEMSTRUCT*>(lp);
            if (!item || item->CtlType != ODT_COMBOBOX) break;
            item->itemHeight = static_cast<UINT>(std::max(1, MulDiv(30, settingsDpi, 96)));
            return TRUE;
        }
        case WM_CTLCOLORDLG:
            return reinterpret_cast<LRESULT>(settingsBackgroundBrush);
        case WM_CTLCOLORSTATIC: {
            HDC dc = reinterpret_cast<HDC>(wp);
            const HWND control = reinterpret_cast<HWND>(lp);
            const int id = GetDlgCtrlID(control);
            if (id == kSettingsWidthId || id == kSettingsHeightId) {
                SetBkColor(dc, settingsBackgroundColor);
                SetTextColor(dc, settingsMutedTextColor);
                return reinterpret_cast<LRESULT>(settingsBackgroundBrush);
            }
            const bool secondary = id == kSettingsStatusId || id == kSettingsStartupHintId || (id == 0 &&
                (GetWindowLongPtrW(control, GWL_STYLE) & SS_TYPEMASK) != SS_CENTERIMAGE);
            SetTextColor(dc, id == kSettingsStatusId && settingsValidationError
                ? RGB(170, 34, 34) : secondary ? settingsMutedTextColor : settingsTextColor);
            const bool onSurface = id != kSettingsPageTitleId && id != kSettingsStatusId;
            SetBkColor(dc, onSurface ? settingsControlColor : settingsBackgroundColor);
            SetBkMode(dc, TRANSPARENT);
            return reinterpret_cast<LRESULT>(onSurface ? settingsControlBrush : settingsBackgroundBrush);
        }
        case WM_CTLCOLORBTN: {
            HDC dc = reinterpret_cast<HDC>(wp);
            SetTextColor(dc, settingsTextColor);
            SetBkColor(dc, settingsControlColor);
            SetBkMode(dc, TRANSPARENT);
            return reinterpret_cast<LRESULT>(settingsControlBrush);
        }
        case WM_CTLCOLOREDIT:
        case WM_CTLCOLORLISTBOX: {
            HDC dc = reinterpret_cast<HDC>(wp);
            const HWND control = reinterpret_cast<HWND>(lp);
            SetTextColor(dc, IsWindowEnabled(control) ? settingsTextColor : settingsMutedTextColor);
            if (message == WM_CTLCOLOREDIT) {
                SetBkColor(dc, settingsBackgroundColor);
                return reinterpret_cast<LRESULT>(settingsBackgroundBrush);
            }
            SetBkColor(dc, settingsControlColor);
            return reinterpret_cast<LRESULT>(settingsControlBrush);
        }
        case WM_DPICHANGED:
        {
            RECT bounds = *reinterpret_cast<const RECT*>(lp);
            settingsDpi = FitSettingsToWorkArea(hwnd, bounds, static_cast<DWORD>(GetWindowLongPtrW(hwnd, GWL_STYLE)),
                static_cast<DWORD>(GetWindowLongPtrW(hwnd, GWL_EXSTYLE)), std::max(static_cast<int>(LOWORD(wp)), 1));
            SetWindowPos(hwnd, nullptr, bounds.left, bounds.top, bounds.right - bounds.left, bounds.bottom - bounds.top,
                SWP_NOZORDER | SWP_NOACTIVATE);
            LayoutSettingsControls();
            return 0;
        }
        case WM_SYSCOLORCHANGE:
        case WM_THEMECHANGED:
            RefreshSettingsThemeBrushes();
            InvalidateRect(hwnd, nullptr, TRUE);
            return 0;
        case DM_GETDEFID:
            return MAKELONG(kSettingsOkId, DC_HASDEFID);
        case WM_COMMAND:
            if (LOWORD(wp) == kSettingsAppearanceTabId || LOWORD(wp) == kSettingsPlacementTabId ||
                LOWORD(wp) == kSettingsInteractionTabId) {
                SelectSettingsPage(LOWORD(wp) == kSettingsAppearanceTabId ? 0 : LOWORD(wp) == kSettingsPlacementTabId ? 1 : 2);
                return 0;
            }
            if (HIWORD(wp) == BN_CLICKED &&
                (LOWORD(wp) == kSettingsChartBarsId || LOWORD(wp) == kSettingsChartDonutId ||
                    LOWORD(wp) == kSettingsChartWaveId)) {
                if (settingsChartChoice != static_cast<int>(LOWORD(wp))) {
                    settingsChartChoice = static_cast<int>(LOWORD(wp));
                    for (const int id : {kSettingsChartBarsId, kSettingsChartDonutId, kSettingsChartWaveId})
                        InvalidateRect(GetDlgItem(hwnd, id), nullptr, FALSE);
                    MarkSettingsDirty();
                }
                return 0;
            }
            if (HIWORD(wp) == BN_CLICKED &&
                (LOWORD(wp) == kSettingsThemeLightId || LOWORD(wp) == kSettingsThemeDarkId ||
                    LOWORD(wp) == kSettingsThemeSystemId)) {
                if (settingsThemeChoice != static_cast<int>(LOWORD(wp))) {
                    settingsThemeChoice = static_cast<int>(LOWORD(wp));
                    for (const int id : {kSettingsThemeLightId, kSettingsThemeDarkId, kSettingsThemeSystemId})
                        InvalidateRect(GetDlgItem(hwnd, id), nullptr, FALSE);
                    MarkSettingsDirty();
                }
                return 0;
            }
            if (LOWORD(wp) == kSettingsSizeId && HIWORD(wp) == CBN_SELCHANGE) {
                UpdateSettingsSizeInputs();
                MarkSettingsDirty();
                return 0;
            }
            if (LOWORD(wp) == kSettingsApplyId) { (void)ApplySettingsFromDialog(hwnd); return 0; }
            if (LOWORD(wp) == kSettingsOkId || LOWORD(wp) == IDOK) { (void)ApplySettingsFromDialog(hwnd, true); return 0; }
            if (LOWORD(wp) == kSettingsCancelId || LOWORD(wp) == IDCANCEL) { DestroyWindow(hwnd); return 0; }
            if (HIWORD(wp) == CBN_SELCHANGE || HIWORD(wp) == EN_CHANGE ||
                ((LOWORD(wp) == kSettingsPinnedId || LOWORD(wp) == kSettingsThroughId ||
                    LOWORD(wp) == kSettingsStartupId) && HIWORD(wp) == BN_CLICKED)) {
                MarkSettingsDirty();
                return 0;
            }
            break;
        case WM_CLOSE:
            DestroyWindow(hwnd);
            return 0;
        case WM_DESTROY:
            settingsWindow = nullptr;
            settingsControls.clear();
            if (settingsFont) { DeleteObject(settingsFont); settingsFont = nullptr; }
            if (settingsHeadingFont) { DeleteObject(settingsHeadingFont); settingsHeadingFont = nullptr; }
            return 0;
        }
        return DefWindowProcW(hwnd, message, wp, lp);
    }

};

WindowShell::WindowShell() : state_(std::make_unique<State>()) {}

WindowShell::~WindowShell() {
    if (!state_) return;
    state_->notificationTarget.store(nullptr);
    state_->StopSampling();
    if (state_->settingsWindow && IsWindow(state_->settingsWindow)) DestroyWindow(state_->settingsWindow);
    if (state_->window && IsWindow(state_->window)) DestroyWindow(state_->window);
    if (state_->settingsClassRegistered) UnregisterClassW(kSettingsClass, state_->instance);
    if (state_->mainClassRegistered) UnregisterClassW(kMainClass, state_->instance);
    if (state_->smallAppIcon) DestroyIcon(state_->smallAppIcon);
    if (state_->appIcon) DestroyIcon(state_->appIcon);
    if (state_->settingsBackgroundBrush) DeleteObject(state_->settingsBackgroundBrush);
    if (state_->settingsControlBrush) DeleteObject(state_->settingsControlBrush);
    if (state_->singleInstanceMutex) {
        if (state_->mutexOwner) ReleaseMutex(state_->singleInstanceMutex);
        CloseHandle(state_->singleInstanceMutex);
    }
}

bool WindowShell::Create(HINSTANCE instance, const Settings& settings, bool hiddenSmokeTest,
    UINT hiddenDurationMs) {
    auto& state = *state_;
    state.instance = instance;
    state.settings = settings;
    state.hiddenSmokeTest = hiddenSmokeTest;
    state.hiddenDurationMs = std::clamp(hiddenDurationMs, 2500U, 30000U);
    if (!hiddenSmokeTest && !state.OpenSingleInstance()) return false;
    INITCOMMONCONTROLSEX controls{sizeof(controls), ICC_STANDARD_CLASSES | ICC_WIN95_CLASSES};
    InitCommonControlsEx(&controls);
    if (!state.RegisterClasses()) return false;
    state.widthPx = std::clamp(settings.widthDip, 340, 560);
    state.heightPx = std::clamp(settings.heightDip, 240, 420);
    state.window = CreateWindowExW(WS_EX_LAYERED | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE,
        kMainClass, L"SysDashWidget", WS_POPUP | WS_THICKFRAME, 0, 0, state.widthPx, state.heightPx,
        nullptr, nullptr, instance, &state);
    if (state.window) state.ApplyWindowModes();
    return state.window != nullptr;
}

bool WindowShell::Run() {
    if (!state_ || !state_->window) return false;
    if (state_->hiddenSmokeTest && state_->hiddenDurationMs == 2500 && !state_->CheckHiddenSettings()) return false;
    if (!state_->StartSampling()) return false;
    // Show without activation so launching the widget does not steal game focus.
    if (state_->hiddenSmokeTest) {
        if (!SetTimer(state_->window, kSmokeTimerId, state_->hiddenDurationMs, nullptr)) {
            state_->StopSampling();
            return false;
        }
    } else {
        // A shortcut's initial show command must not activate or minimize us.
        SetWindowPos(state_->window, nullptr, 0, 0, 0, 0,
            SWP_SHOWWINDOW | SWP_NOACTIVATE | SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER | SWP_NOOWNERZORDER);
        state_->StartDesktopRecovery();
        state_->RefreshDesktopLayer(true);
        state_->QueueDesktopRechecks();
        UpdateWindow(state_->window);
    }
    MSG message{};
    BOOL messageResult;
    while ((messageResult = GetMessageW(&message, nullptr, 0, 0)) > 0) {
        const bool handledByDialog = state_->settingsWindow &&
            IsDialogMessageW(state_->settingsWindow, &message);
        if (!handledByDialog) {
            TranslateMessage(&message);
            DispatchMessageW(&message);
        }
    }
    state_->StopSampling();
    if (messageResult == -1) return false;
    if (!state_->hiddenSmokeTest) return true;
    std::lock_guard<std::mutex> lock(state_->dataMutex);
    return state_->historyCount >= 2 && state_->sampleCount >= 6 &&
        state_->animationFrames >= 3 && state_->metrics.memoryTotalBytes > 0 &&
        !state_->samplingFailed.load() && state_->lastRenderSucceeded;
}

bool WindowShell::VerifySettingsUi(const std::wstring& outputDirectory) {
    if (!state_ || !state_->hiddenSmokeTest || !state_->window || IsWindowVisible(state_->window)) return false;
    return state_->CheckHiddenSettings(outputDirectory);
}

bool WindowShell::VerifyMemoryOptimizationUi() {
    if (!state_ || !state_->hiddenSmokeTest || !state_->window || IsWindowVisible(state_->window)) return false;
    auto& state = *state_;
    state.settings.desktopPinned = true;
    state.settings.clickThrough = true;
    state.temporaryInteractive = false;
    LONG_PTR expectedStyle = GetWindowLongPtrW(state.window, GWL_EXSTYLE);
    expectedStyle |= WS_EX_TRANSPARENT;
    SetWindowLongPtrW(state.window, GWL_EXSTYLE, expectedStyle);
    expectedStyle = GetWindowLongPtrW(state.window, GWL_EXSTYLE);
    const bool clickThroughEnabled = (expectedStyle & WS_EX_TRANSPARENT) != 0 &&
        layout::ShouldEnableMemoryActionHitTest(350, 24, 420, 300, true) &&
        !layout::ShouldEnableMemoryActionHitTest(100, 100, 420, 300, true) &&
        !layout::ShouldEnableMemoryActionHitTest(350, 24, 420, 300, false);
    RECT testBounds{};
    GetWindowRect(state.window, &testBounds);
    state.UpdateClickThroughActionHitTest(false, POINT{testBounds.left + 350, testBounds.top + 24});
    const bool blockedByForegroundApp =
        (GetWindowLongPtrW(state.window, GWL_EXSTYLE) & WS_EX_TRANSPARENT) != 0 && !state.memoryActionHover;
    state.UpdateClickThroughActionHitTest(true, POINT{testBounds.left + 350, testBounds.top + 24});
    const bool actionTemporarilyInteractive =
        (GetWindowLongPtrW(state.window, GWL_EXSTYLE) & WS_EX_TRANSPARENT) == 0 && state.memoryActionHover;
    state.UpdateClickThroughActionHitTest(true, POINT{testBounds.left + 100, testBounds.top + 100});
    const bool ordinaryAreaPassesThrough =
        (GetWindowLongPtrW(state.window, GWL_EXSTYLE) & WS_EX_TRANSPARENT) != 0 && !state.memoryActionHover;
    expectedStyle = GetWindowLongPtrW(state.window, GWL_EXSTYLE);

    if (!state.BeginOptimization()) return false;
    const bool duplicateRejected = !state.BeginOptimization();
    const bool started = duplicateRejected && state.optimizationBusy.load() && !state.temporaryInteractive &&
        state.settings.desktopPinned && state.settings.clickThrough &&
        GetWindowLongPtrW(state.window, GWL_EXSTYLE) == expectedStyle &&
        !state.optimizationTask;
    MemoryOptimizationResult cancelled{};
    cancelled.outcome = MemoryOptimizationOutcome::Cancelled;
    state.CompleteOptimization(cancelled);
    const bool cancelledCleanly = !state.optimizationBusy.load() &&
        !state.temporaryInteractive && state.optimizationStatus == L"已取消" &&
        GetWindowLongPtrW(state.window, GWL_EXSTYLE) == expectedStyle;

    if (!state.BeginOptimization()) return false;
    MemoryOptimizationResult completed{};
    completed.outcome = MemoryOptimizationOutcome::Completed;
    completed.positiveDeltaBytes = 12ULL * 1024ULL * 1024ULL;
    state.CompleteOptimization(completed);
    const bool completedCleanly = !state.optimizationBusy.load() &&
        !state.temporaryInteractive && state.optimizationStatus == L"完成 +12 MB" &&
        GetWindowLongPtrW(state.window, GWL_EXSTYLE) == expectedStyle;

    return clickThroughEnabled && blockedByForegroundApp && actionTemporarilyInteractive &&
        ordinaryAreaPassesThrough && started && cancelledCleanly && completedCleanly && !IsWindowVisible(state.window) &&
        layout::HitsMemoryAction(350, 24, 420, 300) &&
        layout::HitsMemoryAction(420, 30, 500, 360) &&
        !layout::HitsMemoryAction(350, 35, 420, 300) &&
        !layout::HitsMemoryAction(398, 24, 420, 300);
}

void WindowShell::ApplyMetrics(const MetricsSnapshot& metrics,
    const std::array<std::array<double, 12>, 4>& history,
    std::size_t historyCount) {
    if (!state_) return;
    {
        std::lock_guard<std::mutex> lock(state_->dataMutex);
        state_->metrics = metrics;
        state_->history = history;
        state_->historyCount = std::min(historyCount, history.front().size());
    }
    if (const HWND target = state_->notificationTarget.load()) PostMessageW(target, kRenderMessage, 0, 0);
}

void WindowShell::SetOptimizationBusy(bool busy) {
    if (!state_) return;
    state_->optimizationBusy.store(busy);
    if (const HWND target = state_->notificationTarget.load()) PostMessageW(target, kRenderMessage, 0, 0);
}

} // namespace sysdash
