#pragma once

#include <windows.h>
#include <dwmapi.h>

#include <algorithm>
#include <cstddef>
#include <string>
#include <vector>

namespace sysdash::desktop_layer {

struct WindowNode {
    HWND window{};
    bool topmost{};
    bool widgetOwned{};
    bool ignored{};
};

struct Placement {
    HWND host{};
    HWND insertAfter{HWND_NOTOPMOST};
    bool available{};
    bool moveRequired{};
    bool topOfNormalBand{};
    bool raised{};
};

// Only a foreground desktop (or its taskbar/overflow surface) can justify
// following a raised shell. A normal desktop never inherits the tray's band.
[[nodiscard]] inline Placement Plan(const std::vector<WindowNode>& frontToBack,
    HWND host, HWND widget, bool desktopActive = false) {
    if (!host || !widget || host == widget) return {};
    HWND previous[2]{};
    HWND last[2]{};
    for (const auto& node : frontToBack) {
        const bool band = node.topmost;
        if (node.window == host) {
            if (band && !desktopActive) return {};
            const HWND after = previous[band];
            return {host, after ? after : (band ? HWND_TOPMOST : HWND_TOP),
                true, last[band] != widget, !band && !after, band};
        }
        if (node.window != widget) {
            if (node.ignored || node.widgetOwned) continue;
            previous[band] = node.window;
        }
        last[band] = node.window;
    }
    return {};
}

inline bool Topmost(HWND hwnd) {
    return (GetWindowLongPtrW(hwnd, GWL_EXSTYLE) & WS_EX_TOPMOST) != 0;
}

inline bool Cloaked(HWND hwnd) {
    DWORD flags{};
    return SUCCEEDED(DwmGetWindowAttribute(hwnd, DWMWA_CLOAKED, &flags, sizeof(flags))) && flags;
}

namespace detail {

inline bool IsOwnedBy(HWND candidate, HWND widget) {
    for (unsigned depth = 0; candidate && depth < 32; ++depth) {
        if (candidate == widget) return true;
        const HWND next = GetWindow(candidate, GW_OWNER);
        if (next == candidate) break;
        candidate = next;
    }
    return false;
}

inline DWORD Process(HWND hwnd) {
    DWORD pid{};
    if (hwnd) GetWindowThreadProcessId(hwnd, &pid);
    return pid;
}

inline bool IsSurface(HWND hwnd) {
    return IsWindowVisible(hwnd) && !IsIconic(hwnd) && !Cloaked(hwnd);
}

struct Search {
    DWORD explorer;
    HWND host{};
};

inline bool IsHost(HWND hwnd) {
    return FindWindowExW(hwnd, nullptr, L"SHELLDLL_DefView", nullptr) && IsSurface(hwnd);
}

inline BOOL CALLBACK FindHost(HWND hwnd, LPARAM context) {
    auto& search = *reinterpret_cast<Search*>(context);
    if (Process(hwnd) != search.explorer) return TRUE;
    wchar_t name[64]{};
    GetClassNameW(hwnd, name, ARRAYSIZE(name));
    if ((lstrcmpW(name, L"WorkerW") == 0 || lstrcmpW(name, L"Progman") == 0) && IsHost(hwnd)) {
        search.host = hwnd;
        return FALSE;
    }
    return TRUE;
}

// Start at the desktop and walk towards the viewer. Once a suitable anchor
// is found, anything above it cannot affect the desired insertion point.
// Hidden probes supply their own anchors without making real hidden windows eligible.
inline std::vector<WindowNode> Snapshot(HWND host, HWND widget, HWND probeApp = nullptr) {
    std::vector<WindowNode> nodes;
    const bool raised = Topmost(host);
    nodes.push_back({host, raised});
    HWND cursor = host;
    for (unsigned i = 0; ; ++i) {
        if (i == 4096) return {};
        const HWND prev = GetWindow(cursor, GW_HWNDPREV);
        if (!prev) break;
        if (prev == cursor || prev == host) return {};
        cursor = prev;
        if (Topmost(prev) != raised) continue;
        if (prev != widget && prev != probeApp && (!IsSurface(prev) || IsOwnedBy(prev, widget))) continue;
        nodes.push_back({prev, raised});
        if (prev != widget) break;
    }
    std::reverse(nodes.begin(), nodes.end());
    return nodes;
}

} // namespace detail

enum class Focus { Other, Desktop, Taskbar, Transient };

inline Focus ClassifyForeground(HWND front) {
    if (!front) return Focus::Transient;
    const HWND shell = GetShellWindow();
    const DWORD explorer = detail::Process(shell);
    if (!explorer || detail::Process(front) != explorer) return Focus::Other;
    if (front == shell) return Focus::Desktop;
    wchar_t name[64]{};
    GetClassNameW(front, name, ARRAYSIZE(name));
    if ((lstrcmpW(name, L"WorkerW") == 0 || lstrcmpW(name, L"Progman") == 0) && detail::IsHost(front))
        return Focus::Desktop;
    if (lstrcmpW(name, L"Shell_TrayWnd") == 0 || lstrcmpW(name, L"Shell_SecondaryTrayWnd") == 0 ||
        lstrcmpW(name, L"TopLevelWindowForOverflowXamlIsland") == 0 ||
        lstrcmpW(name, L"NotifyIconOverflowWindow") == 0) return Focus::Taskbar;
    return Focus::Other;
}

// The taskbar and its overflow preserve established desktop focus. When the
// taskbar itself shows the desktop, require independent evidence that the
// previous foreground app was minimized, cloaked, or moved behind the host.
inline bool DesktopActive(Focus focus, bool wasActive, bool previousAppBehindDesktop = false) {
    return focus == Focus::Desktop || (focus == Focus::Transient && wasActive) ||
        (focus == Focus::Taskbar && (wasActive || previousAppBehindDesktop));
}

inline bool InFrontOf(HWND front, HWND back) {
    if (!front || !back || front == back) return false;
    HWND cursor = back;
    for (unsigned i = 0; i < 4096; ++i) {
        const HWND prev = GetWindow(cursor, GW_HWNDPREV);
        if (prev == front) return true;
        if (!prev || prev == cursor || prev == back) return false;
        cursor = prev;
    }
    return false;
}

inline HWND FindDesktopHost() {
    const HWND shell = GetShellWindow();
    detail::Search search{detail::Process(shell)};
    if (!search.explorer) return nullptr;
    if (detail::IsHost(shell)) search.host = shell;
    else EnumWindows(detail::FindHost, reinterpret_cast<LPARAM>(&search));
    return search.host;
}

constexpr UINT kMoveFlags = SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_NOOWNERZORDER;

inline void Demote(HWND widget) {
    if (Topmost(widget) && detail::Process(widget) == GetCurrentProcessId())
        SetWindowPos(widget, HWND_NOTOPMOST, 0, 0, 0, 0, kMoveFlags);
}

// Revalidate the anchor and band immediately before a nonactivating move.
// Win32 can report success without producing the requested relative order.
[[nodiscard]] inline bool Apply(HWND widget, const Placement& placement) {
    if (!placement.available || !widget || !IsWindow(placement.host) ||
        detail::Process(widget) != GetCurrentProcessId() || Topmost(placement.host) != placement.raised)
        return false;
    if (!placement.moveRequired)
        return Topmost(widget) == placement.raised && InFrontOf(widget, placement.host);
    const HWND after = placement.insertAfter;
    if (after == HWND_TOP || after == HWND_TOPMOST) {
        if ((after == HWND_TOPMOST) != placement.raised) return false;
        if (after == HWND_TOP) Demote(widget);
    } else if (after == widget || !IsWindow(after) || Topmost(after) != placement.raised ||
        !InFrontOf(after, placement.host)) {
        return false;
    }
    return SetWindowPos(widget, after, 0, 0, 0, 0, kMoveFlags) &&
        Topmost(widget) == placement.raised && InFrontOf(widget, placement.host) &&
        ((after == HWND_TOP || after == HWND_TOPMOST) || InFrontOf(after, widget));
}

// Lower below an ordinary foreground even if Explorer is rebuilding its host
// or the desktop is still raised. Inserting below a topmost app would keep
// the widget topmost, so in that case just leave the topmost band.
inline void LeaveRaisedLayer(HWND widget, HWND foreground) {
    if (detail::Process(widget) != GetCurrentProcessId()) return;
    if (foreground && foreground != widget && detail::IsSurface(foreground) && !Topmost(foreground) &&
        (Topmost(widget) || InFrontOf(widget, foreground)))
        SetWindowPos(widget, foreground, 0, 0, 0, 0, kMoveFlags);
    Demote(widget);
}

// fallbackHost records a narrowly scoped raise when HWND_TOP cannot pass a
// desktop at the head of the regular band. Keep it until the next normal
// predecessor appears or desktop focus ends, to avoid repeated band changes.
[[nodiscard]] inline bool Recover(HWND widget, HWND host, HWND ordinaryForeground,
    bool desktopActive, HWND& fallbackHost, HWND probeAnchor = nullptr) {
    if (detail::Process(widget) != GetCurrentProcessId()) return false;
    const Placement placement = host && IsWindow(host) ?
        Plan(detail::Snapshot(host, widget, probeAnchor), host, widget, desktopActive) : Placement{};
    if (!placement.available || (ordinaryForeground && detail::IsSurface(ordinaryForeground) &&
        !Topmost(ordinaryForeground) && !InFrontOf(ordinaryForeground, host))) {
        fallbackHost = nullptr;
        LeaveRaisedLayer(widget, ordinaryForeground);
        return false;
    }
    if (desktopActive && fallbackHost == host && placement.topOfNormalBand &&
        Topmost(widget) && InFrontOf(widget, host)) return true;
    fallbackHost = nullptr;
    if (Apply(widget, placement)) return true;
    if (desktopActive && placement.topOfNormalBand && IsWindow(host) && !Topmost(host) &&
        !InFrontOf(widget, host) && SetWindowPos(widget, HWND_TOPMOST, 0, 0, 0, 0, kMoveFlags) &&
        Topmost(widget) && InFrontOf(widget, host)) {
        fallbackHost = host;
        return true;
    }
    LeaveRaisedLayer(widget, ordinaryForeground);
    return false;
}

[[nodiscard]] inline bool VerifyPolicy() {
    const HWND app = reinterpret_cast<HWND>(static_cast<UINT_PTR>(0x100));
    const HWND widget = reinterpret_cast<HWND>(static_cast<UINT_PTR>(0x101));
    const HWND host = reinterpret_cast<HWND>(static_cast<UINT_PTR>(0x102));
    const HWND tray = reinterpret_cast<HWND>(static_cast<UINT_PTR>(0x103));
    const HWND helper = reinterpret_cast<HWND>(static_cast<UINT_PTR>(0x104));
    const auto normal = Plan({{app}, {widget}, {host}}, host, widget);
    if (!normal.available || normal.moveRequired || normal.insertAfter != app) return false;
    const auto behind = Plan({{app}, {host}, {widget}}, host, widget);
    if (!behind.available || !behind.moveRequired || behind.insertAfter != app) return false;
    const auto desktopFront = Plan({{tray, true}, {host}, {widget}, {app}}, host, widget, true);
    if (!desktopFront.available || !desktopFront.moveRequired || !desktopFront.topOfNormalBand ||
        desktopFront.insertAfter != HWND_TOP || desktopFront.raised) return false;
    const auto ignored = Plan({{app}, {widget}, {helper, false, false, true}, {host}}, host, widget);
    if (!ignored.available || ignored.moveRequired || ignored.insertAfter != app) return false;
    const auto owned = Plan({{app}, {widget}, {helper, false, true}, {host}}, host, widget);
    if (!owned.available || owned.moveRequired || owned.insertAfter != app) return false;
    const auto menuRaised = Plan({{widget}, {app}, {host}}, host, widget);
    if (!menuRaised.available || !menuRaised.moveRequired || menuRaised.insertAfter != app) return false;
    const bool desktop = DesktopActive(Focus::Desktop, false);
    const bool trayOpen = DesktopActive(Focus::Taskbar, desktop);
    const bool trayClosed = DesktopActive(Focus::Transient, trayOpen);
    const bool returnedToApp = DesktopActive(Focus::Other, trayClosed);
    if (!desktop || !trayOpen || !trayClosed || returnedToApp || DesktopActive(Focus::Taskbar, returnedToApp) ||
        !DesktopActive(Focus::Taskbar, false, true) || DesktopActive(Focus::Other, true, true) ||
        DesktopActive(Focus::Transient, false, true))
        return false;
    const auto raised = Plan({{tray, true}, {host, true}, {widget}}, host, widget, desktop);
    if (!raised.available || !raised.moveRequired || !raised.raised || raised.insertAfter != tray) return false;
    const auto frontOfRaisedBand = Plan({{host, true}, {widget}}, host, widget, desktop);
    if (!frontOfRaisedBand.available || !frontOfRaisedBand.moveRequired || !frontOfRaisedBand.raised ||
        frontOfRaisedBand.insertAfter != HWND_TOPMOST) return false;
    const std::vector<WindowNode> raisedOrder{{tray, true}, {widget, true}, {host, true}, {app}};
    for (const bool active : {trayOpen, trayClosed}) {
        const auto unchanged = Plan(raisedOrder, host, widget, active);
        if (!unchanged.available || unchanged.moveRequired || !unchanged.raised) return false;
    }
    if (Plan(raisedOrder, host, widget, returnedToApp).available ||
        Plan({{widget, true}}, host, widget, desktop).available) return false;
    const auto returned = Plan({{widget, true}, {tray, true}, {app}, {host}}, host, widget);
    return returned.available && returned.moveRequired && !returned.raised && returned.insertAfter == app;
}

// This exercise moves only the hidden windows it creates. Other windows in
// the actual Z order are read-only anchors. No foreground window is set.
[[nodiscard]] inline bool VerifyHiddenPlacement(HINSTANCE instance, std::wstring* diagnostic = nullptr) {
    if (diagnostic) diagnostic->clear();
    auto note = [&](const std::wstring& value) {
        if (diagnostic) *diagnostic += value + L"\n";
    };
    struct Probes {
        HWND windows[4]{};
        ~Probes() { for (auto hwnd : windows) if (hwnd) DestroyWindow(hwnd); }
    } probes;
    for (HWND& hwnd : probes.windows) {
        hwnd = CreateWindowExW(WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE, L"STATIC", L"",
            WS_POPUP, -32000, -32000, 8, 8, nullptr, nullptr, instance, nullptr);
        if (!hwnd) { note(L"create-failed error=" + std::to_wstring(GetLastError())); return false; }
    }
    const HWND app = probes.windows[0];
    const HWND host = probes.windows[1];
    const HWND widget = probes.windows[2];
    const HWND tray = probes.windows[3];
    const auto move = [](HWND hwnd, HWND after) {
        return SetWindowPos(hwnd, after, 0, 0, 0, 0, kMoveFlags) != FALSE;
    };
    const auto safe = [&] {
        const HWND foreground = GetForegroundWindow();
        for (const HWND hwnd : probes.windows)
            if (!IsWindow(hwnd) || IsWindowVisible(hwnd) || foreground == hwnd) return false;
        return true;
    };
    const auto check = [&](const wchar_t* label, bool passed) {
        passed = passed && safe();
        note(std::wstring(label) + (passed ? L": PASS" : L": FAIL error=" + std::to_wstring(GetLastError())));
        return passed;
    };
    const auto NormalPlan = [&] { return Plan(detail::Snapshot(host, widget, app), host, widget); };
    const auto normal = [&] {
        const auto plan = NormalPlan();
        return !Topmost(widget) && plan.available && !plan.moveRequired &&
            InFrontOf(app, widget) && InFrontOf(widget, host);
    };
    HWND fallbackHost{};
    if (!check(L"behind-desktop", move(tray, HWND_TOPMOST) && move(app, HWND_BOTTOM) &&
        move(host, HWND_BOTTOM) && move(widget, HWND_BOTTOM) && NormalPlan().insertAfter == app &&
        Recover(widget, host, nullptr, false, fallbackHost, app) && normal())) return false;
    if (!check(L"widget-menu-moved-widget-up", move(app, HWND_BOTTOM) && move(host, HWND_BOTTOM) &&
        InFrontOf(widget, app) && Recover(widget, host, nullptr, false, fallbackHost, app) && normal())) return false;
    if (!check(L"normal-desktop-reordered", move(widget, HWND_BOTTOM) && move(app, HWND_BOTTOM) &&
        InFrontOf(host, widget) && Recover(widget, host, nullptr, true, fallbackHost, app) &&
        !Topmost(widget) && InFrontOf(widget, host))) return false;
    if (!check(L"raised-desktop", move(host, tray) && Topmost(host) &&
        Recover(widget, host, nullptr, true, fallbackHost, tray) &&
        Topmost(widget) && InFrontOf(tray, widget) && InFrontOf(widget, host))) return false;
    bool desktop = DesktopActive(Focus::Desktop, false);
    desktop = DesktopActive(Focus::Taskbar, desktop);
    if (!check(L"tray-open-keeps-layer", move(tray, widget) && InFrontOf(widget, tray) &&
        Recover(widget, host, nullptr, desktop, fallbackHost, tray) && Topmost(widget) &&
        InFrontOf(tray, widget) && InFrontOf(widget, host))) return false;
    desktop = DesktopActive(Focus::Transient, desktop);
    if (!check(L"tray-close-with-no-foreground-keeps-layer", move(tray, HWND_BOTTOM) &&
        Recover(widget, host, nullptr, desktop, fallbackHost, tray) &&
        Topmost(widget) && InFrontOf(widget, host))) return false;
    desktop = DesktopActive(Focus::Other, desktop);
    if (!check(L"app-return-while-desktop-still-raised", !desktop &&
        !Recover(widget, host, nullptr, desktop, fallbackHost, tray) && !Topmost(widget))) return false;
    if (!check(L"restore-normal-layer", move(app, HWND_BOTTOM) && move(host, HWND_BOTTOM) &&
        Recover(widget, host, nullptr, false, fallbackHost, app) && normal() &&
        Recover(widget, host, nullptr, false, fallbackHost, app) && normal())) return false;
    return check(L"missing-desktop-demotes", move(widget, HWND_TOPMOST) &&
        !Recover(widget, nullptr, nullptr, true, fallbackHost) && !Topmost(widget));
}

} // namespace sysdash::desktop_layer
