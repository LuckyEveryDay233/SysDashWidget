#pragma once

#include <windows.h>
#include <wincodec.h>
#include <wrl/client.h>

#include <cstdint>
#include <limits>
#include <string>

namespace sysdash {

// Diagnostic-only client-area capture. Call on the window's UI thread after
// creating its controls; the parent must remain hidden. Custom parent painting
// should handle WM_PRINTCLIENT in the same way as WM_PAINT. This deliberately
// omits PRF_CHECKVISIBLE and PRF_OWNED: direct children are composited
// explicitly, while hidden pages and combo-box popup lists stay excluded.
// Some Windows native controls omit selected text or disabled edit content
// when an ancestor is hidden. The PNG is a layout diagnostic, not a complete
// substitute for visible native-control appearance verification.
[[nodiscard]] inline bool ExportHiddenSettingsPng(HWND hwnd, const std::wstring& path) {
    if (!hwnd || path.empty() || !IsWindow(hwnd) || IsWindowVisible(hwnd)) return false;
    DWORD processId{};
    if (GetWindowThreadProcessId(hwnd, &processId) != GetCurrentThreadId() ||
        processId != GetCurrentProcessId()) return false;

    RECT client{};
    if (!GetClientRect(hwnd, &client)) return false;
    const LONG width = client.right - client.left;
    const LONG height = client.bottom - client.top;
    if (width <= 0 || height <= 0 || width > 8192 || height > 8192) return false;
    const auto byteCount = static_cast<std::uint64_t>(width) *
        static_cast<std::uint64_t>(height) * 4ULL;
    if (byteCount > 64ULL * 1024ULL * 1024ULL ||
        byteCount > (std::numeric_limits<UINT>::max)()) return false;
    const UINT stride = static_cast<UINT>(width) * 4U;
    const UINT bufferSize = static_cast<UINT>(byteCount);

    struct DibSurface final {
        HDC dc{};
        HBITMAP bitmap{};
        HGDIOBJ previous{};
        void* pixels{};
        ~DibSurface() {
            if (dc && previous && previous != HGDI_ERROR) SelectObject(dc, previous);
            if (bitmap) DeleteObject(bitmap);
            if (dc) DeleteDC(dc);
        }
    } surface;
    surface.dc = CreateCompatibleDC(nullptr);
    if (!surface.dc) return false;
    BITMAPINFO bitmapInfo{};
    bitmapInfo.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    bitmapInfo.bmiHeader.biWidth = width;
    bitmapInfo.bmiHeader.biHeight = -height; // WIC scan lines run top to bottom.
    bitmapInfo.bmiHeader.biPlanes = 1;
    bitmapInfo.bmiHeader.biBitCount = 32;
    bitmapInfo.bmiHeader.biCompression = BI_RGB;
    surface.bitmap = CreateDIBSection(surface.dc, &bitmapInfo, DIB_RGB_COLORS,
        &surface.pixels, nullptr, 0);
    if (!surface.bitmap || !surface.pixels) return false;
    surface.previous = SelectObject(surface.dc, surface.bitmap);
    if (!surface.previous || surface.previous == HGDI_ERROR) return false;
    SetMapMode(surface.dc, MM_TEXT);
    FillRect(surface.dc, &client, GetSysColorBrush(COLOR_BTNFACE));

    const int parentState = SaveDC(surface.dc);
    if (!parentState) return false;
    IntersectClipRect(surface.dc, 0, 0, width, height);
    SendMessageW(hwnd, WM_ERASEBKGND, reinterpret_cast<WPARAM>(surface.dc), 0);
    SendMessageW(hwnd, WM_PRINTCLIENT, reinterpret_cast<WPARAM>(surface.dc),
        PRF_CLIENT | PRF_ERASEBKGND);
    RestoreDC(surface.dc, parentState);

    // Group boxes share the parent client area with their sibling controls.
    // Their print handler erases the entire group, so composite these
    // decorative backgrounds before printing the actual fields and labels.
    auto printChild = [&](HWND child, bool groupsOnly) {
        const LONG_PTR style = GetWindowLongPtrW(child, GWL_STYLE);
        if ((style & WS_VISIBLE) == 0 || (style & WS_POPUP) != 0) return true;
        wchar_t className[64]{};
        GetClassNameW(child, className, ARRAYSIZE(className));
        if (lstrcmpiW(className, L"ComboLBox") == 0) return true;
        const bool group = lstrcmpiW(className, L"Button") == 0 &&
            (style & BS_TYPEMASK) == BS_GROUPBOX;
        if (group != groupsOnly) return true;
        RECT bounds{};
        if (!GetWindowRect(child, &bounds)) return false;
        MapWindowPoints(nullptr, hwnd, reinterpret_cast<POINT*>(&bounds), 2);
        const int childWidth = bounds.right - bounds.left;
        const int childHeight = bounds.bottom - bounds.top;
        if (childWidth <= 0 || childHeight <= 0) return true;
        const int childState = SaveDC(surface.dc);
        if (!childState) return false;
        SetViewportOrgEx(surface.dc, bounds.left, bounds.top, nullptr);
        IntersectClipRect(surface.dc, 0, 0, childWidth, childHeight);
        LPARAM printFlags = PRF_NONCLIENT | PRF_CLIENT | PRF_ERASEBKGND;
        if (HFONT font = reinterpret_cast<HFONT>(SendMessageW(child, WM_GETFONT, 0, 0))) {
            SelectObject(surface.dc, font);
        }
        // The native combo's selection is painted by an internal child.
        // PRF_CHILDREN includes it without including its owned popup list.
        if (lstrcmpiW(className, L"ComboBox") == 0) printFlags |= PRF_CHILDREN;
        SendMessageW(child, WM_PRINT, reinterpret_cast<WPARAM>(surface.dc), printFlags);
        RestoreDC(surface.dc, childState);
        return true;
    };
    for (int pass = 0; pass < 2; ++pass) {
        const bool groupsOnly = pass == 0;
        HWND child = GetWindow(hwnd, GW_CHILD);
        if (child) child = GetWindow(child, GW_HWNDLAST);
        for (; child; child = GetWindow(child, GW_HWNDPREV)) {
            if (!printChild(child, groupsOnly)) return false;
        }
    }
    if (!GdiFlush()) return false;
    // GDI leaves the high byte unspecified; the settings window is opaque.
    auto* pixels = static_cast<BYTE*>(surface.pixels);
    for (UINT offset = 3; offset < bufferSize; offset += 4) pixels[offset] = 255;

    const HRESULT initialized = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    if (FAILED(initialized) && initialized != RPC_E_CHANGED_MODE) return false;
    struct ComApartment final {
        bool owned;
        ~ComApartment() { if (owned) CoUninitialize(); }
    } apartment{SUCCEEDED(initialized)};
    using Microsoft::WRL::ComPtr;
    ComPtr<IWICImagingFactory> factory;
    HRESULT result = CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER,
        IID_PPV_ARGS(factory.GetAddressOf()));
    ComPtr<IWICStream> stream;
    if (SUCCEEDED(result)) result = factory->CreateStream(stream.GetAddressOf());
    if (SUCCEEDED(result)) result = stream->InitializeFromFilename(path.c_str(), GENERIC_WRITE);
    ComPtr<IWICBitmapEncoder> encoder;
    if (SUCCEEDED(result)) result = factory->CreateEncoder(GUID_ContainerFormatPng, nullptr, encoder.GetAddressOf());
    if (SUCCEEDED(result)) result = encoder->Initialize(stream.Get(), WICBitmapEncoderNoCache);
    ComPtr<IWICBitmapFrameEncode> frame;
    ComPtr<IPropertyBag2> properties;
    if (SUCCEEDED(result)) result = encoder->CreateNewFrame(frame.GetAddressOf(), properties.GetAddressOf());
    if (SUCCEEDED(result)) result = frame->Initialize(properties.Get());
    if (SUCCEEDED(result)) result = frame->SetSize(static_cast<UINT>(width), static_cast<UINT>(height));
    const double dpi = static_cast<double>(GetDpiForWindow(hwnd));
    if (SUCCEEDED(result)) result = frame->SetResolution(dpi > 0.0 ? dpi : 96.0, dpi > 0.0 ? dpi : 96.0);
    WICPixelFormatGUID format = GUID_WICPixelFormat32bppBGRA;
    if (SUCCEEDED(result)) result = frame->SetPixelFormat(&format);
    if (SUCCEEDED(result) && !IsEqualGUID(format, GUID_WICPixelFormat32bppBGRA)) return false;
    if (SUCCEEDED(result)) result = frame->WritePixels(static_cast<UINT>(height), stride, bufferSize, pixels);
    if (SUCCEEDED(result)) result = frame->Commit();
    if (SUCCEEDED(result)) result = encoder->Commit();
    return SUCCEEDED(result);
}

} // namespace sysdash
