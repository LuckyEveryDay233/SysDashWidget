#pragma once

#include <windows.h>
#include <commctrl.h>

#include <algorithm>
#include <string>

namespace sysdash::settings_ui {

struct Palette {
    COLORREF background{};
    COLORREF surface{};
    COLORREF text{};
    COLORREF muted{};
    COLORREF accent{};
    COLORREF softAccent{};
    COLORREF border{};
    bool highContrast{};
};

[[nodiscard]] inline Palette MakePalette() {
    HIGHCONTRASTW contrast{};
    contrast.cbSize = sizeof(contrast);
    const bool highContrast = SystemParametersInfoW(SPI_GETHIGHCONTRAST, sizeof(contrast),
        &contrast, 0) && (contrast.dwFlags & HCF_HIGHCONTRASTON) != 0;
    if (highContrast) {
        return {GetSysColor(COLOR_BTNFACE), GetSysColor(COLOR_WINDOW),
            GetSysColor(COLOR_WINDOWTEXT), GetSysColor(COLOR_GRAYTEXT),
            GetSysColor(COLOR_HIGHLIGHT), GetSysColor(COLOR_BTNFACE),
            GetSysColor(COLOR_WINDOWTEXT), true};
    }
    return {RGB(246, 247, 249), RGB(255, 255, 255), RGB(35, 43, 58),
        RGB(103, 113, 130), RGB(67, 102, 182), RGB(230, 237, 250),
        RGB(222, 227, 235), false};
}

namespace detail {

inline int Dip(int value, int dpi) noexcept {
    return MulDiv(value, std::max(dpi, 1), 96);
}

inline COLORREF Mix(COLORREF first, COLORREF second, int firstWeight) noexcept {
    const int weight = std::clamp(firstWeight, 0, 255);
    return RGB((GetRValue(first) * weight + GetRValue(second) * (255 - weight)) / 255,
        (GetGValue(first) * weight + GetGValue(second) * (255 - weight)) / 255,
        (GetBValue(first) * weight + GetBValue(second) * (255 - weight)) / 255);
}

inline COLORREF NavigationBackground(const Palette& palette) noexcept {
    return palette.highContrast ? palette.background : RGB(234, 237, 242);
}

inline void Fill(HDC dc, const RECT& bounds, COLORREF color) {
    HBRUSH brush = CreateSolidBrush(color);
    if (brush) {
        FillRect(dc, &bounds, brush);
        DeleteObject(brush);
    }
}

inline void Round(HDC dc, const RECT& bounds, int radius, COLORREF fill,
    COLORREF border, int borderWidth = 1) {
    HPEN pen = CreatePen(PS_SOLID, std::max(1, borderWidth), border);
    HBRUSH brush = CreateSolidBrush(fill);
    if (pen && brush) {
        HGDIOBJ oldPen = SelectObject(dc, pen);
        HGDIOBJ oldBrush = SelectObject(dc, brush);
        RoundRect(dc, bounds.left, bounds.top, bounds.right, bounds.bottom, radius, radius);
        SelectObject(dc, oldBrush);
        SelectObject(dc, oldPen);
    } else {
        Fill(dc, bounds, fill);
    }
    if (brush) DeleteObject(brush);
    if (pen) DeleteObject(pen);
}

inline void Line(HDC dc, int left, int right, int y, COLORREF color, int width = 1) {
    HPEN pen = CreatePen(PS_SOLID, std::max(1, width), color);
    if (!pen) return;
    HGDIOBJ oldPen = SelectObject(dc, pen);
    MoveToEx(dc, left, y, nullptr);
    LineTo(dc, right, y);
    SelectObject(dc, oldPen);
    DeleteObject(pen);
}

inline std::wstring WindowText(HWND hwnd) {
    const int length = std::clamp(GetWindowTextLengthW(hwnd), 0, 4096);
    std::wstring text(static_cast<std::size_t>(length) + 1, L'\0');
    const int copied = GetWindowTextW(hwnd, text.data(), length + 1);
    text.resize(static_cast<std::size_t>(std::max(0, copied)));
    return text;
}

inline void SelectControlFont(HWND hwnd, HDC dc) {
    if (HFONT font = reinterpret_cast<HFONT>(SendMessageW(hwnd, WM_GETFONT, 0, 0))) {
        SelectObject(dc, font);
    }
}

// The native combo retains selection, keyboard input and accessibility.
// Its popup rows are painted separately through WM_DRAWITEM.
inline void DrawChoice(HWND hwnd, HDC dc, const Palette& palette) {
    if (!dc) return;
    RECT client{};
    if (!GetClientRect(hwnd, &client)) return;
    const int saved = SaveDC(dc);
    if (!saved) return;
    const int dpi = static_cast<int>(GetDpiForWindow(hwnd));
    const bool enabled = IsWindowEnabled(hwnd) != FALSE;
    const bool focused = GetFocus() == hwnd;
    const bool dropped = SendMessageW(hwnd, CB_GETDROPPEDSTATE, 0, 0) != FALSE;
    Fill(dc, client, palette.surface);
    RECT face = client;
    const int inset = std::max(1, Dip(1, dpi));
    InflateRect(&face, -inset, -inset);
    const COLORREF fill = enabled ? palette.surface : palette.background;
    Round(dc, face, Dip(10, dpi), fill,
        enabled && (focused || dropped) ? palette.accent : palette.border, inset);

    std::wstring value;
    const LRESULT selection = SendMessageW(hwnd, CB_GETCURSEL, 0, 0);
    if (selection != CB_ERR) {
        const LRESULT length = SendMessageW(hwnd, CB_GETLBTEXTLEN, static_cast<WPARAM>(selection), 0);
        if (length >= 0 && length <= 4096) {
            value.resize(static_cast<std::size_t>(length) + 1, L'\0');
            const LRESULT copied = SendMessageW(hwnd, CB_GETLBTEXT, static_cast<WPARAM>(selection),
                reinterpret_cast<LPARAM>(value.data()));
            if (copied >= 0 && copied <= length) value.resize(static_cast<std::size_t>(copied));
            else value.clear();
        }
    }
    SelectControlFont(hwnd, dc);
    SetBkMode(dc, TRANSPARENT);
    SetTextColor(dc, enabled ? palette.text : palette.muted);
    RECT textBounds = client;
    textBounds.left += Dip(12, dpi);
    textBounds.right -= Dip(36, dpi);
    DrawTextW(dc, value.c_str(), static_cast<int>(value.size()), &textBounds,
        DT_SINGLELINE | DT_VCENTER | DT_END_ELLIPSIS | DT_NOPREFIX);

    HPEN chevron = CreatePen(PS_SOLID, std::max(1, Dip(1, dpi)),
        enabled ? palette.muted : palette.border);
    if (chevron) {
        HGDIOBJ oldPen = SelectObject(dc, chevron);
        const int x = client.right - Dip(19, dpi);
        const int y = (client.bottom - client.top) / 2 - Dip(2, dpi);
        MoveToEx(dc, x - Dip(4, dpi), y, nullptr);
        LineTo(dc, x, y + Dip(4, dpi));
        LineTo(dc, x + Dip(4, dpi), y);
        SelectObject(dc, oldPen);
        DeleteObject(chevron);
    }
    if (focused && enabled &&
        (SendMessageW(hwnd, WM_QUERYUISTATE, 0, 0) & UISF_HIDEFOCUS) == 0) {
        RECT focus = textBounds;
        InflateRect(&focus, -Dip(2, dpi), -Dip(5, dpi));
        DrawFocusRect(dc, &focus);
    }
    RestoreDC(dc, saved);
}

inline LRESULT CALLBACK ChoiceProc(HWND hwnd, UINT message, WPARAM wp, LPARAM lp,
    UINT_PTR subclassId, DWORD_PTR reference) {
    const auto* palette = reinterpret_cast<const Palette*>(reference);
    if (message == WM_NCDESTROY) {
        RemoveWindowSubclass(hwnd, ChoiceProc, subclassId);
        return DefSubclassProc(hwnd, message, wp, lp);
    }
    if (!palette) return DefSubclassProc(hwnd, message, wp, lp);
    if (message == WM_PAINT) {
        PAINTSTRUCT paint{};
        HDC dc = BeginPaint(hwnd, &paint);
        DrawChoice(hwnd, dc, *palette);
        EndPaint(hwnd, &paint);
        return 0;
    }
    if (message == WM_PRINT || message == WM_PRINTCLIENT) {
        DrawChoice(hwnd, reinterpret_cast<HDC>(wp), *palette);
        return 0;
    }
    if (message == WM_ERASEBKGND) return 1;
    const LRESULT result = DefSubclassProc(hwnd, message, wp, lp);
    switch (message) {
    case CB_SETCURSEL:
    case CB_ADDSTRING:
    case CB_INSERTSTRING:
    case CB_DELETESTRING:
    case CB_RESETCONTENT:
    case CB_SHOWDROPDOWN:
    case CB_SETITEMHEIGHT:
    case WM_COMMAND:
    case WM_ENABLE:
    case WM_SETFOCUS:
    case WM_KILLFOCUS:
    case WM_KEYDOWN:
    case WM_KEYUP:
    case WM_CHAR:
    case WM_LBUTTONDOWN:
    case WM_LBUTTONUP:
    case WM_MOUSEWHEEL:
    case WM_SETFONT:
    case WM_SETTEXT:
    case WM_SIZE:
    case WM_UPDATEUISTATE:
    case WM_THEMECHANGED:
    case WM_SYSCOLORCHANGE:
    case WM_DPICHANGED_AFTERPARENT:
        InvalidateRect(hwnd, nullptr, FALSE);
        break;
    default:
        break;
    }
    return result;
}

inline LRESULT CALLBACK ButtonProc(HWND hwnd, UINT message, WPARAM wp, LPARAM lp,
    UINT_PTR subclassId, DWORD_PTR) {
    if (message == WM_NCDESTROY) {
        RemoveWindowSubclass(hwnd, ButtonProc, subclassId);
        return DefSubclassProc(hwnd, message, wp, lp);
    }
    // IsDialogMessage changes the apparent default push-button style while
    // traversing focus. Keep owner drawing while retaining its dialog routing.
    if (message == BM_SETSTYLE) {
        wp = (wp & ~static_cast<WPARAM>(BS_TYPEMASK)) | BS_OWNERDRAW;
    }
    const LRESULT result = DefSubclassProc(hwnd, message, wp, lp);
    switch (message) {
    case WM_SETFOCUS:
    case WM_KILLFOCUS:
    case WM_ENABLE:
    case WM_UPDATEUISTATE:
    case WM_SETTEXT:
    case BM_SETSTATE:
    case BM_SETSTYLE:
        InvalidateRect(hwnd, nullptr, FALSE);
        break;
    default:
        break;
    }
    return result;
}

inline LRESULT CALLBACK CheckProc(HWND hwnd, UINT message, WPARAM wp, LPARAM lp,
    UINT_PTR id, DWORD_PTR reference) {
    const auto& palette = *reinterpret_cast<const Palette*>(reference);
    if (message == WM_NCDESTROY) RemoveWindowSubclass(hwnd, CheckProc, id);
    if (message == WM_PAINT || message == WM_PRINT || message == WM_PRINTCLIENT) {
        PAINTSTRUCT paint{};
        HDC dc = message == WM_PAINT ? BeginPaint(hwnd, &paint) : reinterpret_cast<HDC>(wp);
        if (dc) {
            const int saved = SaveDC(dc);
            RECT bounds{};
            GetClientRect(hwnd, &bounds);
            const int side = std::max(12L, (bounds.bottom - bounds.top) * 3 / 5);
            const int top = (bounds.bottom - side) / 2;
            const bool enabled = IsWindowEnabled(hwnd) != FALSE;
            const auto state = SendMessageW(hwnd, BM_GETSTATE, 0, 0);
            const bool checked = (state & BST_CHECKED) != 0;
            const COLORREF edge = enabled && ((state & BST_FOCUS) || checked) ? palette.accent : palette.border;
            const RECT box{1, top, 1 + side, top + side};
            Fill(dc, bounds, palette.surface);
            Round(dc, box, side / 3, checked && enabled ? palette.accent :
                (state & BST_PUSHED) ? palette.softAccent : palette.background, edge);
            if (checked) {
                const COLORREF mark = !enabled ? palette.muted : palette.highContrast
                    ? GetSysColor(COLOR_HIGHLIGHTTEXT) : RGB(255, 255, 255);
                HPEN pen = CreatePen(PS_SOLID, std::max(1, side / 9), mark);
                if (pen) {
                    auto old = SelectObject(dc, pen);
                    MoveToEx(dc, 1 + side / 4, top + side / 2, nullptr);
                    LineTo(dc, 1 + side * 9 / 20, top + side * 7 / 10);
                    LineTo(dc, 1 + side * 4 / 5, top + side * 3 / 10);
                    SelectObject(dc, old);
                    DeleteObject(pen);
                }
            }
            SelectControlFont(hwnd, dc);
            SetBkMode(dc, TRANSPARENT);
            SetTextColor(dc, enabled ? palette.text : palette.muted);
            const auto caption = WindowText(hwnd);
            bounds.left += side + side / 2;
            const auto uiState = SendMessageW(hwnd, WM_QUERYUISTATE, 0, 0);
            const UINT flags = DT_SINGLELINE | DT_VCENTER | ((uiState & UISF_HIDEACCEL) ? DT_HIDEPREFIX : 0);
            DrawTextW(dc, caption.c_str(), -1, &bounds, flags);
            if (enabled && (state & BST_FOCUS) && !(uiState & UISF_HIDEFOCUS)) {
                RECT focus = bounds;
                DrawTextW(dc, caption.c_str(), -1, &focus, DT_SINGLELINE | DT_CALCRECT);
                bounds.right = focus.right + 3;
                DrawFocusRect(dc, &bounds);
            }
            if (saved) RestoreDC(dc, saved);
        }
        if (message == WM_PAINT) EndPaint(hwnd, &paint);
        return 0;
    }
    if (message == WM_ERASEBKGND) return 1;
    const LRESULT result = DefSubclassProc(hwnd, message, wp, lp);
    switch (message) {
    case BM_SETCHECK: case BM_SETSTATE: case WM_ENABLE:
    case WM_SETFOCUS: case WM_KILLFOCUS: case WM_UPDATEUISTATE:
    case WM_SETTEXT: case WM_SETFONT:
        InvalidateRect(hwnd, nullptr, FALSE);
    }
    return result;
}

} // namespace detail

inline void DrawChoiceItem(const DRAWITEMSTRUCT& item, int dpi, const Palette& palette) {
    if (!item.hDC || !item.hwndItem || (item.itemState & ODS_COMBOBOXEDIT)) return;
    const int saved = SaveDC(item.hDC);
    if (!saved) return;
    const bool selected = (item.itemState & ODS_SELECTED) != 0;
    const bool disabled = (item.itemState & ODS_DISABLED) != 0;
    detail::Fill(item.hDC, item.rcItem, palette.surface);
    if (selected) {
        RECT bounds = item.rcItem;
        InflateRect(&bounds, -detail::Dip(4, dpi), -detail::Dip(2, dpi));
        const auto fill = palette.highContrast ? palette.accent : palette.softAccent;
        detail::Round(item.hDC, bounds, detail::Dip(8, dpi), fill, fill);
    }
    if (item.itemID != static_cast<UINT>(-1)) {
        const LRESULT size = SendMessageW(item.hwndItem, CB_GETLBTEXTLEN, item.itemID, 0);
        if (size > 0 && size <= 4096) {
            std::wstring value(static_cast<std::size_t>(size) + 1, L'\0');
            SendMessageW(item.hwndItem, CB_GETLBTEXT, item.itemID, reinterpret_cast<LPARAM>(value.data()));
            detail::SelectControlFont(item.hwndItem, item.hDC);
            SetBkMode(item.hDC, TRANSPARENT);
            SetTextColor(item.hDC, disabled ? palette.muted : selected
                ? (palette.highContrast ? GetSysColor(COLOR_HIGHLIGHTTEXT) : palette.accent) : palette.text);
            RECT label = item.rcItem;
            label.left += detail::Dip(13, dpi);
            label.right -= detail::Dip(12, dpi);
            DrawTextW(item.hDC, value.c_str(), -1, &label,
                DT_SINGLELINE | DT_VCENTER | DT_END_ELLIPSIS | DT_NOPREFIX);
        }
    }
    RestoreDC(item.hDC, saved);
}

inline void AttachCheckStyle(HWND hwnd, const Palette* palette) {
    if (hwnd && palette) SetWindowSubclass(hwnd, detail::CheckProc, 0x5344434B,
        reinterpret_cast<DWORD_PTR>(palette));
}

inline void PaintBackground(HWND hwnd, HDC dc, int dpi, const Palette& palette, int page) {
    RECT client{};
    if (!dc || !GetClientRect(hwnd, &client)) return;
    detail::Fill(dc, client, palette.background);
    const auto box = [dpi](int left, int top, int right, int bottom) {
        return RECT{detail::Dip(left, dpi), detail::Dip(top, dpi),
            detail::Dip(right, dpi), detail::Dip(bottom, dpi)};
    };
    const COLORREF navigation = detail::NavigationBackground(palette);
    detail::Round(dc, box(28, 76, 632, 116), detail::Dip(14, dpi), navigation, navigation);
    detail::Round(dc, box(24, 132, 636, 400), detail::Dip(18, dpi), palette.surface,
        palette.highContrast ? palette.border : palette.surface);
    if (page == 0) {
        for (const int y : {238, 318}) {
            detail::Line(dc, detail::Dip(44, dpi), detail::Dip(616, dpi), detail::Dip(y, dpi), palette.border);
        }
    } else if (page == 1) {
        detail::Line(dc, detail::Dip(44, dpi), detail::Dip(616, dpi), detail::Dip(248, dpi), palette.border);
        for (const int left : {266, 464}) {
            detail::Round(dc, box(left + 1, 313, left + 147, 341), detail::Dip(10, dpi),
                palette.background, palette.border, std::max(1, detail::Dip(1, dpi)));
        }
    }
}

inline void DrawButton(const DRAWITEMSTRUCT& item, int dpi, const Palette& palette,
    bool selected, bool primary, bool navigation) {
    if (!item.hDC || !item.hwndItem) return;
    const int saved = SaveDC(item.hDC);
    if (!saved) return;
    const bool disabled = (item.itemState & ODS_DISABLED) != 0;
    const bool pressed = (item.itemState & ODS_SELECTED) != 0;
    const COLORREF outside = navigation ? detail::NavigationBackground(palette) : palette.background;
    detail::Fill(item.hDC, item.rcItem, outside);
    COLORREF fill = palette.surface;
    COLORREF border = palette.border;
    COLORREF text = palette.text;
    if (navigation) {
        fill = selected ? palette.surface : outside;
        border = fill;
        text = selected ? palette.accent : palette.muted;
        if (pressed) fill = border = palette.softAccent;
        if (palette.highContrast && selected) {
            fill = border = palette.accent;
            text = GetSysColor(COLOR_HIGHLIGHTTEXT);
        }
    } else if (primary && !disabled) {
        fill = border = pressed ? detail::Mix(palette.accent, palette.text, 218) : palette.accent;
        text = palette.highContrast ? GetSysColor(COLOR_HIGHLIGHTTEXT) : RGB(255, 255, 255);
    } else if (selected && !disabled) {
        fill = palette.softAccent;
        border = palette.accent;
        text = palette.accent;
    } else if (pressed && !disabled) {
        fill = palette.softAccent;
        border = palette.accent;
    }
    if (disabled) {
        fill = palette.background;
        text = palette.muted;
        border = navigation ? outside : palette.border;
    }
    RECT bounds = item.rcItem;
    const int inset = std::max(1, detail::Dip(1, dpi));
    InflateRect(&bounds, -inset, -inset);
    detail::Round(item.hDC, bounds, detail::Dip(10, dpi), fill, border, inset);
    detail::SelectControlFont(item.hwndItem, item.hDC);
    SetBkMode(item.hDC, TRANSPARENT);
    SetTextColor(item.hDC, text);
    std::wstring caption = detail::WindowText(item.hwndItem);
    RECT textBounds = item.rcItem;
    UINT flags = DT_SINGLELINE | DT_CENTER | DT_VCENTER;
    if ((item.itemState & ODS_NOACCEL) != 0) flags |= DT_HIDEPREFIX;
    DrawTextW(item.hDC, caption.c_str(), static_cast<int>(caption.size()), &textBounds, flags);
    if ((item.itemState & ODS_FOCUS) != 0 && (item.itemState & ODS_NOFOCUSRECT) == 0 && !disabled) {
        RECT focus = bounds;
        const int margin = detail::Dip(4, dpi);
        InflateRect(&focus, -margin, -margin);
        DrawFocusRect(item.hDC, &focus);
    }
    RestoreDC(item.hDC, saved);
}

// The palette must outlive the control. Refreshing the pointed-to Palette
// updates subsequent drawing without replacing the native control instance.
[[nodiscard]] inline bool AttachChoiceStyle(HWND hwnd, const Palette* palette) {
    if (!hwnd || !palette) return false;
    const bool attached = SetWindowSubclass(hwnd, detail::ChoiceProc, 0x53444348,
        reinterpret_cast<DWORD_PTR>(palette)) != FALSE;

    return attached;
}

[[nodiscard]] inline bool AttachButtonStyle(HWND hwnd) {
    return hwnd && SetWindowSubclass(hwnd, detail::ButtonProc, 0x53444254, 0) != FALSE;
}

} // namespace sysdash::settings_ui
