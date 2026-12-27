#include "renderer.hpp"
#include "chart_motion.hpp"
#include "widget_layout.hpp"

#include <d2d1.h>
#include <dwrite.h>
#include <wincodec.h>
#include <wrl/client.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <limits>
#include <map>
#include <string>
#include <utility>

#pragma comment(lib, "d2d1.lib")
#pragma comment(lib, "dwrite.lib")
#pragma comment(lib, "windowscodecs.lib")
#pragma comment(lib, "ole32.lib")
#pragma comment(lib, "uuid.lib")

namespace sysdash {
namespace {

using Microsoft::WRL::ComPtr;
constexpr float kBaseWidth = 420.0F;
constexpr float kBaseHeight = 300.0F;
constexpr int kReadoutSize = 40;
constexpr int kNumericReadoutSize = kReadoutSize - 2;
constexpr int kReadoutSuffixSize = 12;
constexpr float kNetworkSuffixGap = 5.0F;
constexpr UINT kHistorySlots = 12;

struct Rgba {
    float r;
    float g;
    float b;
    float a;
};

constexpr Rgba Color(float red, float green, float blue, float alpha = 1.0F) noexcept {
    // RGB is expressed as 0..255 while alpha is already expressed as 0..1.
    // Keeping that distinction preserves the intended contrast for outlines,
    // guides and translucent surfaces.
    return {red / 255.0F, green / 255.0F, blue / 255.0F, std::clamp(alpha, 0.0F, 1.0F)};
}

D2D1_COLOR_F D2DColor(Rgba value) noexcept {
    return D2D1::ColorF(value.r, value.g, value.b, value.a);
}

std::wstring Number(double value, int decimals = 0) {
    if (!std::isfinite(value)) {
        return L"--";
    }
    char buffer[64]{};
    if (decimals > 0) {
        _snprintf_s(buffer, sizeof(buffer), _TRUNCATE, "%.*f", decimals, value);
    } else {
        _snprintf_s(buffer, sizeof(buffer), _TRUNCATE, "%.0f", value);
    }
    std::wstring result;
    result.reserve(std::strlen(buffer));
    for (const char character : buffer) {
        if (character == '\0') {
            break;
        }
        result.push_back(static_cast<wchar_t>(static_cast<unsigned char>(character)));
    }
    return result;
}

std::wstring GigaBytes(std::uint64_t bytes, int decimals = 1) {
    return Number(static_cast<double>(bytes) / (1024.0 * 1024.0 * 1024.0), decimals);
}

std::wstring HResultText(const wchar_t* operation, HRESULT result) {
    static constexpr wchar_t digits[] = L"0123456789ABCDEF";
    std::wstring text(operation);
    text += L" (0x";
    const auto value = static_cast<std::uint32_t>(result);
    for (int shift = 28; shift >= 0; shift -= 4) {
        text.push_back(digits[(value >> shift) & 0x0FU]);
    }
    text.push_back(L')');
    return text;
}

} // namespace

NetworkRateDisplay FormatNetworkRate(double downloadMBps, NetworkRateUnit& unit) {
    if (!std::isfinite(downloadMBps) || downloadMBps < 0.0) return {L"--", L""};

    // The collector already uses decimal MB/s. Test thresholds in that unit
    // and drop a unit only after falling 5% below its entry threshold.
    const double mbThreshold = unit == NetworkRateUnit::MegabytesPerSecond ? 0.95 : 1.0;
    const double kbThreshold = unit == NetworkRateUnit::BytesPerSecond ? 0.001 : 0.00095;
    if (downloadMBps >= mbThreshold) {
        unit = NetworkRateUnit::MegabytesPerSecond;
        const int decimals = downloadMBps < 10.0 ? 2 : (downloadMBps < 100.0 ? 1 : 0);
        return {Number(downloadMBps, decimals), L"MB/s"};
    }
    if (downloadMBps >= kbThreshold) {
        unit = NetworkRateUnit::KilobytesPerSecond;
        const double rate = downloadMBps * 1000.0;
        const int decimals = rate < 1.0 ? 2 : (rate < 100.0 ? 1 : 0);
        return {Number(rate, decimals), L"KB/s"};
    }

    unit = NetworkRateUnit::BytesPerSecond;
    if (downloadMBps == 0.0) return {L"0", L"B/s"};
    const double bytes = downloadMBps * 1000000.0;
    return {bytes < 1.0 ? L"<1" : Number(bytes), L"B/s"};
}

struct Renderer::State {
    ComPtr<ID2D1Factory> d2dFactory;
    ComPtr<IDWriteFactory> writeFactory;
    ComPtr<IWICImagingFactory> wicFactory;
    ComPtr<IWICBitmap> bitmap;
    ComPtr<ID2D1RenderTarget> target;
    std::map<int, ComPtr<IDWriteTextFormat>> formats;
    std::map<std::uint32_t, ComPtr<ID2D1SolidColorBrush>> brushes;
    bool lightTheme{};
    bool systemLightTheme{true};
    std::uint64_t systemThemeCheckedAt{};
    struct NetworkReadout {
        NetworkRateUnit unit{NetworkRateUnit::BytesPerSecond};
        NetworkRateDisplay display;
        double sample{std::numeric_limits<double>::quiet_NaN()};
        int numberSize{kReadoutSize};
        float numberWidth{};
    } networkReadout;
    std::wstring error;
    bool didCoInitialize{};
    UINT surfaceWidth{};
    UINT surfaceHeight{};
    HDC dibDc{};
    HBITMAP dib{};
    HGDIOBJ oldDib{};
    void* dibPixels{};
    UINT dibWidth{};
    UINT dibHeight{};

    State() {
        const HRESULT comResult = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
        if (comResult == S_OK || comResult == S_FALSE) {
            didCoInitialize = true;
        } else if (comResult != RPC_E_CHANGED_MODE && FAILED(comResult)) {
            error = HResultText(L"初始化 COM 失败", comResult);
            return;
        }

        HRESULT result = D2D1CreateFactory(
            D2D1_FACTORY_TYPE_SINGLE_THREADED,
            __uuidof(ID2D1Factory), nullptr,
            reinterpret_cast<void**>(d2dFactory.GetAddressOf()));
        if (FAILED(result)) {
            error = HResultText(L"初始化 Direct2D 失败", result);
            return;
        }

        result = DWriteCreateFactory(
            DWRITE_FACTORY_TYPE_SHARED, __uuidof(IDWriteFactory),
            reinterpret_cast<IUnknown**>(writeFactory.GetAddressOf()));
        if (FAILED(result)) {
            error = HResultText(L"初始化 DirectWrite 失败", result);
            return;
        }

        result = CoCreateInstance(CLSID_WICImagingFactory, nullptr,
            CLSCTX_INPROC_SERVER, IID_PPV_ARGS(wicFactory.GetAddressOf()));
        if (FAILED(result)) {
            error = HResultText(L"初始化 WIC 失败", result);
            return;
        }

    }

    ~State() {
        ResetDib();
        brushes.clear();
        target.Reset();
        bitmap.Reset();
        formats.clear();
        wicFactory.Reset();
        writeFactory.Reset();
        d2dFactory.Reset();
        if (didCoInitialize) {
            CoUninitialize();
        }
    }

    void ResetSurface() noexcept {
        brushes.clear();
        target.Reset();
        bitmap.Reset();
        surfaceWidth = 0;
        surfaceHeight = 0;
    }

    void ResetDib() noexcept {
        if (dibDc && oldDib) {
            SelectObject(dibDc, oldDib);
        }
        if (dib) {
            DeleteObject(dib);
        }
        if (dibDc) {
            DeleteDC(dibDc);
        }
        dibDc = nullptr;
        dib = nullptr;
        oldDib = nullptr;
        dibPixels = nullptr;
        dibWidth = 0;
        dibHeight = 0;
    }

    bool EnsureSurface(UINT width, UINT height) {
        if (width == 0 || height == 0 || width > 8192 || height > 8192) {
            error = L"组件尺寸无效。";
            return false;
        }
        if (target && bitmap && width == surfaceWidth && height == surfaceHeight) {
            return true;
        }

        ResetSurface();
        HRESULT result = wicFactory->CreateBitmap(width, height,
            GUID_WICPixelFormat32bppPBGRA, WICBitmapCacheOnLoad,
            bitmap.GetAddressOf());
        if (FAILED(result)) {
            error = HResultText(L"创建离屏画布失败", result);
            return false;
        }

        const D2D1_RENDER_TARGET_PROPERTIES properties = D2D1::RenderTargetProperties(
            D2D1_RENDER_TARGET_TYPE_DEFAULT,
            D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM,
                D2D1_ALPHA_MODE_PREMULTIPLIED),
            96.0F, 96.0F, D2D1_RENDER_TARGET_USAGE_NONE,
            D2D1_FEATURE_LEVEL_DEFAULT);
        result = d2dFactory->CreateWicBitmapRenderTarget(
            bitmap.Get(), properties, target.GetAddressOf());
        if (FAILED(result)) {
            ResetSurface();
            error = HResultText(L"创建 Direct2D 画布失败", result);
            return false;
        }

        target->SetTextAntialiasMode(D2D1_TEXT_ANTIALIAS_MODE_GRAYSCALE);
        surfaceWidth = width;
        surfaceHeight = height;
        error.clear();
        return true;
    }

    IDWriteTextFormat* Format(int points, bool mono = false, bool bold = false) {
        // Keys keep the handful of styles used by this component cached.
        const int key = points * 4 + (mono ? 1 : 0) + (bold ? 2 : 0);
        const auto existing = formats.find(key);
        if (existing != formats.end()) {
            return existing->second.Get();
        }
        const wchar_t* family = mono ? L"Cascadia Mono" : L"Microsoft YaHei UI";
        ComPtr<IDWriteTextFormat> created;
        const HRESULT result = writeFactory->CreateTextFormat(
            family,
            nullptr,
            bold ? DWRITE_FONT_WEIGHT_SEMI_BOLD : DWRITE_FONT_WEIGHT_NORMAL,
            DWRITE_FONT_STYLE_NORMAL,
            DWRITE_FONT_STRETCH_NORMAL,
            static_cast<float>(points), L"zh-cn", created.GetAddressOf());
        if (FAILED(result)) {
            error = HResultText(L"创建字体失败", result);
            return nullptr;
        }
        created->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
        auto [position, inserted] = formats.emplace(key, std::move(created));
        (void)inserted;
        return position->second.Get();
    }

    static std::uint32_t BrushKey(Rgba color) noexcept {
        const auto channel = [](float value) {
            return static_cast<std::uint32_t>(std::clamp(
                static_cast<int>(std::lround(value * 255.0F)), 0, 255));
        };
        return channel(color.r) | (channel(color.g) << 8) |
            (channel(color.b) << 16) | (channel(color.a) << 24);
    }

    ID2D1SolidColorBrush* Brush(Rgba color) {
        const std::uint32_t key = BrushKey(color);
        const auto existing = brushes.find(key);
        if (existing != brushes.end()) return existing->second.Get();

        ComPtr<ID2D1SolidColorBrush> created;
        if (FAILED(target->CreateSolidColorBrush(D2DColor(color), created.GetAddressOf()))) {
            return nullptr;
        }
        auto [position, inserted] = brushes.emplace(key, std::move(created));
        (void)inserted;
        return position->second.Get();
    }

    void Fill(D2D1_RECT_F rect, Rgba color, float radius = 0.0F) {
        ID2D1SolidColorBrush* brush = Brush(color);
        if (!brush) return;
        if (radius > 0.0F) {
            target->FillRoundedRectangle(D2D1::RoundedRect(rect, radius, radius), brush);
        } else {
            target->FillRectangle(rect, brush);
        }
    }

    void Fill(D2D1_ELLIPSE ellipse, Rgba color) {
        if (ID2D1SolidColorBrush* brush = Brush(color)) target->FillEllipse(ellipse, brush);
    }

    void Stroke(D2D1_RECT_F rect, Rgba color, float width = 1.0F, float radius = 0.0F) {
        ID2D1SolidColorBrush* brush = Brush(color);
        if (!brush) return;
        if (radius > 0.0F) {
            target->DrawRoundedRectangle(D2D1::RoundedRect(rect, radius, radius), brush, width);
        } else {
            target->DrawRectangle(rect, brush, width);
        }
    }

    void Line(D2D1_POINT_2F from, D2D1_POINT_2F to, Rgba color, float width = 1.0F) {
        if (ID2D1SolidColorBrush* brush = Brush(color)) target->DrawLine(from, to, brush, width);
    }

    void Text(const std::wstring& value, D2D1_RECT_F rect, int size, Rgba color,
        bool mono = false, bool bold = false,
        DWRITE_TEXT_ALIGNMENT alignment = DWRITE_TEXT_ALIGNMENT_LEADING,
        bool outlined = false) {
        if (value.empty()) {
            return;
        }
        IDWriteTextFormat* format = Format(size, mono, bold);
        if (!format) {
            return;
        }
        format->SetTextAlignment(alignment);
        format->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
        ID2D1SolidColorBrush* brush = Brush(color);
        if (!brush) return;
        if (outlined) {
            // A theme-contrasting keyline keeps labels legible against varied wallpapers.
            constexpr float edge = 1.6F;
            ID2D1SolidColorBrush* outlineBrush = Brush(
                lightTheme ? Color(255, 255, 255, 0.98F) : Color(12, 17, 27, 0.98F));
            if (!outlineBrush) return;
            for (const D2D1_POINT_2F offset : {
                D2D1::Point2F(-edge, 0.0F), D2D1::Point2F(edge, 0.0F),
                D2D1::Point2F(0.0F, -edge), D2D1::Point2F(0.0F, edge),
                D2D1::Point2F(-edge * 0.707F, -edge * 0.707F),
                D2D1::Point2F(edge * 0.707F, -edge * 0.707F),
                D2D1::Point2F(-edge * 0.707F, edge * 0.707F),
                D2D1::Point2F(edge * 0.707F, edge * 0.707F)}) {
                const D2D1_RECT_F outlineRect{rect.left + offset.x, rect.top + offset.y,
                    rect.right + offset.x, rect.bottom + offset.y};
                target->DrawText(value.c_str(), static_cast<UINT32>(value.size()), format,
                    outlineRect, outlineBrush, D2D1_DRAW_TEXT_OPTIONS_CLIP,
                    DWRITE_MEASURING_MODE_NATURAL);
            }
        }
        target->DrawText(value.c_str(), static_cast<UINT32>(value.size()), format,
            rect, brush, D2D1_DRAW_TEXT_OPTIONS_CLIP,
            DWRITE_MEASURING_MODE_NATURAL);
    }

    static void CompactDecimalPoint(IDWriteTextLayout* layout,
        const std::wstring& value, int size) {
        if (!layout) return;
        for (std::size_t position = value.find(L'.'); position != std::wstring::npos;
            position = value.find(L'.', position + 1)) {
            const DWRITE_TEXT_RANGE range{static_cast<UINT32>(position), 1};
            (void)layout->SetFontSize(std::max(8.0F, static_cast<float>(size) * 0.82F), range);
            (void)layout->SetFontWeight(DWRITE_FONT_WEIGHT_NORMAL, range);
        }
    }

    void ReadoutText(const std::wstring& value, D2D1_RECT_F rect, int size,
        Rgba color, bool bold = true, bool outlined = true) {
        if (value.empty()) return;
        IDWriteTextFormat* format = Format(size, false, bold);
        if (!format) return;
        format->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_LEADING);
        format->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);

        ComPtr<IDWriteTextLayout> layout;
        const float width = std::max(1.0F, rect.right - rect.left);
        const float height = std::max(1.0F, rect.bottom - rect.top);
        if (FAILED(writeFactory->CreateTextLayout(value.c_str(),
            static_cast<UINT32>(value.size()), format, width, height, layout.GetAddressOf()))) {
            Text(value, rect, size, color, false, bold,
                DWRITE_TEXT_ALIGNMENT_LEADING, outlined);
            return;
        }
        CompactDecimalPoint(layout.Get(), value, size);

        ID2D1SolidColorBrush* brush = Brush(color);
        if (!brush) return;
        if (outlined) {
            constexpr float edge = 1.6F;
            ID2D1SolidColorBrush* outlineBrush = Brush(
                lightTheme ? Color(255, 255, 255, 0.98F) : Color(12, 17, 27, 0.98F));
            if (!outlineBrush) return;
            for (const D2D1_POINT_2F offset : {
                D2D1::Point2F(-edge, 0.0F), D2D1::Point2F(edge, 0.0F),
                D2D1::Point2F(0.0F, -edge), D2D1::Point2F(0.0F, edge),
                D2D1::Point2F(-edge * 0.707F, -edge * 0.707F),
                D2D1::Point2F(edge * 0.707F, -edge * 0.707F),
                D2D1::Point2F(-edge * 0.707F, edge * 0.707F),
                D2D1::Point2F(edge * 0.707F, edge * 0.707F)}) {
                target->DrawTextLayout(D2D1::Point2F(rect.left + offset.x, rect.top + offset.y),
                    layout.Get(), outlineBrush, D2D1_DRAW_TEXT_OPTIONS_CLIP);
            }
        }
        target->DrawTextLayout(D2D1::Point2F(rect.left, rect.top), layout.Get(), brush,
            D2D1_DRAW_TEXT_OPTIONS_CLIP);
    }

    static bool HistoryRange(const MetricHistory& history, std::size_t count,
        std::size_t metric, std::size_t& first, double& minimum, double& maximum) {
        count = std::min<std::size_t>(count, kHistorySlots);
        first = kHistorySlots - count;
        minimum = std::numeric_limits<double>::max();
        maximum = 0.0;
        for (std::size_t i = 0; i < count; ++i) {
            const double sample = history[metric][first + i];
            if (!std::isfinite(sample) || sample < 0.0) continue;
            minimum = std::min(minimum, sample);
            maximum = std::max(maximum, sample);
        }
        return minimum != std::numeric_limits<double>::max();
    }

    static float TrendHeight(double sample, double scale, float maxHeight) noexcept {
        return static_cast<float>(std::clamp(sample / scale, 0.0, 1.0)) * maxHeight;
    }

    void DrawHistory(const MetricHistory& history, std::size_t count, std::size_t metric,
        float x, float y, float width, float maxHeight, ChartStyle chartStyle, Rgba chartColor,
        const WaveTrace* wave, double networkCapacityMBps) {
        count = std::min<std::size_t>(count, kHistorySlots);
        std::size_t first = 0;
        double minimum = 0.0;
        double maximum = 0.0;
        const bool liveTrace = wave && wave->count > 0;
        bool hasValues = HistoryRange(history, count, metric, first, minimum, maximum);
        if (liveTrace) {
            maximum = 0.0;
            hasValues = false;
            for (std::size_t i = 0; i < wave->count; ++i) {
                const auto& point = wave->samples[i];
                const double value = point.values[metric];
                if (wave->Position(point.time) < 0.0 || !std::isfinite(value) || value < 0.0) continue;
                hasValues = true;
                maximum = std::max(maximum, value);
            }
        }
        // Stable percentage axes avoid exaggerating small changes in CPU/RAM/GPU.
        // Network alone scales to the visible peak, with a 0.25 MB/s floor.
        const double scale = metric == 3 ? std::max(0.25, maximum) : 100.0;
        const Rgba guide = lightTheme ? Color(77, 94, 120, 0.76F) : Color(173, 188, 208, 0.84F);
        const Rgba ink = lightTheme ? Color(255, 255, 255, 0.96F) : Color(12, 17, 27, 0.96F);

        if (chartStyle == ChartStyle::Donut) {
            const float radius = std::min(maxHeight, width) * 0.41F;
            const D2D1_POINT_2F center = D2D1::Point2F(x + width * 0.5F, y + maxHeight * 0.5F);
            const D2D1_ELLIPSE ring = D2D1::Ellipse(center, radius, radius);
            ID2D1SolidColorBrush* trackBrush = Brush(guide);
            ID2D1SolidColorBrush* valueBrush = Brush(chartColor);
            ID2D1SolidColorBrush* edgeBrush = Brush(ink);
            if (!trackBrush || !valueBrush || !edgeBrush) return;
            constexpr float strokeWidth = 8.5F;
            target->DrawEllipse(ring, edgeBrush, strokeWidth + 3.0F);
            target->DrawEllipse(ring, trackBrush, strokeWidth);

            const double latest = count > 0 ? history[metric].back() : -1.0;
            if (!std::isfinite(latest) || latest < 0.0) return;
            const double fraction = metric == 3
                ? NetworkRingFraction(latest, networkCapacityMBps)
                : std::clamp(latest / 100.0, 0.0, 1.0);
            if (fraction >= 0.999) {
                target->DrawEllipse(ring, valueBrush, strokeWidth);
                return;
            }
            if (fraction <= 0.0) return;

            ComPtr<ID2D1PathGeometry> arc;
            ComPtr<ID2D1GeometrySink> sink;
            if (FAILED(d2dFactory->CreatePathGeometry(arc.GetAddressOf())) ||
                FAILED(arc->Open(sink.GetAddressOf()))) return;
            constexpr float pi = 3.14159265358979323846F;
            const float sweep = 2.0F * pi * static_cast<float>(fraction);
            const UINT segments = static_cast<UINT>(std::max(2.0F, std::ceil(sweep * radius / 2.0F)));
            auto pointAt = [&](float angle) {
                return D2D1::Point2F(center.x + std::cos(angle) * radius,
                    center.y + std::sin(angle) * radius);
            };
            sink->BeginFigure(pointAt(-pi * 0.5F), D2D1_FIGURE_BEGIN_HOLLOW);
            for (UINT segment = 1; segment <= segments; ++segment) {
                const float angle = -pi * 0.5F + sweep * static_cast<float>(segment) / static_cast<float>(segments);
                sink->AddLine(pointAt(angle));
            }
            sink->EndFigure(D2D1_FIGURE_END_OPEN);
            if (SUCCEEDED(sink->Close())) {
                target->DrawGeometry(arc.Get(), edgeBrush, strokeWidth + 2.0F);
                target->DrawGeometry(arc.Get(), valueBrush, strokeWidth);
            }
            return;
        }

        const float baseline = y + maxHeight - 2.0F;
        if (chartStyle == ChartStyle::Bars) {
            if (liveTrace) {
                const float heightScale = maxHeight - 4.0F;
                Line(D2D1::Point2F(x, baseline), D2D1::Point2F(x + width, baseline), guide, 1.5F);
                target->PushAxisAlignedClip(D2D1::RectF(x, y - 3.0F, x + width + 3.0F, baseline + 3.0F),
                    D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);
                for (std::size_t i = 0; i < wave->count; ++i) {
                    const auto& point = wave->samples[i];
                    const double position = wave->Position(point.time);
                    const double sample = point.values[metric];
                    if (position < 0.0 || position > 1.0 ||
                        !std::isfinite(sample) || sample < 0.0) continue;
                    std::uint64_t intervalMs = 250;
                    if (i > 0 && point.time > wave->samples[i - 1].time) {
                        intervalMs = point.time - wave->samples[i - 1].time;
                    } else if (i + 1 < wave->count && wave->samples[i + 1].time > point.time) {
                        intervalMs = wave->samples[i + 1].time - point.time;
                    }
                    intervalMs = std::clamp<std::uint64_t>(intervalMs, 100, 1000);
                    const float barWidth = std::max(1.5F, width *
                        static_cast<float>(intervalMs) / static_cast<float>(WaveTrace::DurationMs) * 0.82F);
                    const float height = TrendHeight(sample, scale, heightScale);
                    if (height <= 0.0F) continue;
                    const float right = x + width * static_cast<float>(position);
                    const float left = right - barWidth;
                    const float radius = std::min(2.0F, height * 0.5F);
                    Fill(D2D1::RectF(left - 1.0F, baseline - height - 1.0F,
                        right + 1.0F, baseline + 1.0F), ink, radius + 1.0F);
                    Fill(D2D1::RectF(left, baseline - height, right, baseline), chartColor, radius);
                }
                target->PopAxisAlignedClip();
                return;
            }
            const float barWidth = width / (static_cast<float>(kHistorySlots) * 1.42F);
            const float gap = (width - barWidth * static_cast<float>(kHistorySlots)) /
                static_cast<float>(kHistorySlots - 1);
            for (std::size_t slot = 0; slot < kHistorySlots; ++slot) {
                const float left = x + static_cast<float>(slot) * (barWidth + gap);
                Fill(D2D1::RectF(left, baseline, left + barWidth, baseline + 3.0F), guide, 1.5F);
            }
            if (!hasValues) return;
            for (std::size_t i = 0; i < count; ++i) {
                const double sample = history[metric][first + i];
                if (!std::isfinite(sample) || sample < 0.0) continue;
                const std::size_t slot = first + i;
                const float height = TrendHeight(sample, scale, maxHeight - 4.0F);
                if (height <= 0.0F) continue;
                const float left = x + static_cast<float>(slot) * (barWidth + gap);
                const float radius = std::min(2.0F, height * 0.5F);
                Fill(D2D1::RectF(left - 1.0F, baseline - height - 1.0F,
                    left + barWidth + 1.0F, baseline + 1.0F), ink, radius + 1.0F);
                Fill(D2D1::RectF(left, baseline - height, left + barWidth, baseline), chartColor, radius);
            }
            return;
        }

        Line(D2D1::Point2F(x, baseline), D2D1::Point2F(x + width, baseline), guide, 1.5F);
        if (!hasValues) return;
        const float stepX = width / static_cast<float>(kHistorySlots - 1);
        if (liveTrace && chartStyle == ChartStyle::Wave) {
            // Horizontal tangents keep the cubic wave smooth without overshoot.
            ID2D1SolidColorBrush* valueBrush = Brush(chartColor);
            auto areaColor = chartColor;
            areaColor.a = 0.18F;
            ID2D1SolidColorBrush* areaBrush = Brush(areaColor);
            ID2D1SolidColorBrush* edgeBrush = Brush(ink);
            if (!valueBrush || !edgeBrush || (chartStyle == ChartStyle::Wave && !areaBrush)) return;

            const std::size_t last = wave->count;
            const auto valueAt = [&](std::size_t i) {
                return wave->samples[i].values[metric];
            };
            const auto valid = [&](std::size_t i) {
                return std::isfinite(valueAt(i)) && valueAt(i) >= 0.0;
            };
            std::size_t cursor = 0;
            // Keep one point before the viewport so its segment scrolls out.
            while (cursor + 1 < last && wave->Position(wave->samples[cursor + 1].time) < 0.0) ++cursor;
            target->PushAxisAlignedClip(D2D1::RectF(x, y - 3.0F, x + width + 3.0F, baseline + 3.0F),
                D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);
            while (cursor < last) {
                while (cursor < last && !valid(cursor)) ++cursor;
                if (cursor == last) break;
                const std::size_t runStart = cursor++;
                while (cursor < last && valid(cursor) &&
                    wave->samples[cursor].time - wave->samples[cursor - 1].time <= WaveTrace::MaxGapMs) ++cursor;
                auto pointAt = [&](std::size_t slot) {
                    const float offset = width * static_cast<float>(wave->Position(wave->samples[slot].time));
                    return D2D1::Point2F(x + offset,
                        baseline - TrendHeight(valueAt(slot), scale, maxHeight - 5.0F));
                };
                const bool hold = cursor == last &&
                    wave->now - wave->samples[last - 1].time <= WaveTrace::MaxGapMs;
                if (cursor - runStart == 1 && !hold) {
                    Fill(D2D1::Ellipse(pointAt(runStart), 2.5F, 2.5F), chartColor);
                    continue;
                }
                auto createCurve = [&](bool filled, ComPtr<ID2D1PathGeometry>& geometry) {
                    ComPtr<ID2D1GeometrySink> sink;
                    if (FAILED(d2dFactory->CreatePathGeometry(geometry.GetAddressOf())) ||
                        FAILED(geometry->Open(sink.GetAddressOf()))) return false;
                    auto previous = pointAt(runStart);
                    sink->BeginFigure(previous, filled ? D2D1_FIGURE_BEGIN_FILLED : D2D1_FIGURE_BEGIN_HOLLOW);
                    for (std::size_t slot = runStart + 1; slot < cursor; ++slot) {
                        const auto point = pointAt(slot);
                        const float handle = (point.x - previous.x) * 0.5F;
                        const D2D1_BEZIER_SEGMENT segment{
                            D2D1::Point2F(previous.x + handle, previous.y),
                            D2D1::Point2F(point.x - handle, point.y), point};
                        sink->AddBezier(segment);
                        previous = point;
                    }
                    if (hold && previous.x < x + width) {
                        previous.x = x + width;
                        sink->AddLine(previous);
                    }
                    if (filled) {
                        sink->AddLine(D2D1::Point2F(previous.x, baseline));
                        sink->AddLine(D2D1::Point2F(pointAt(runStart).x, baseline));
                    }
                    sink->EndFigure(filled ? D2D1_FIGURE_END_CLOSED : D2D1_FIGURE_END_OPEN);
                    return SUCCEEDED(sink->Close());
                };
                ComPtr<ID2D1PathGeometry> area;
                ComPtr<ID2D1PathGeometry> curve;
                if (chartStyle == ChartStyle::Wave && createCurve(true, area)) {
                    target->FillGeometry(area.Get(), areaBrush);
                }
                if (createCurve(false, curve)) {
                    target->DrawGeometry(curve.Get(), edgeBrush, 4.0F);
                    target->DrawGeometry(curve.Get(), valueBrush, 2.5F);
                }
                auto tip = pointAt(cursor - 1);
                if (hold) tip.x = x + width;
                Fill(D2D1::Ellipse(tip, 2.8F, 2.8F), chartColor);
            }
            target->PopAxisAlignedClip();
            return;
        }

        D2D1_POINT_2F previous{};
        bool previousValid = false;
        for (std::size_t i = 0; i < count; ++i) {
            const double sample = history[metric][first + i];
            if (!std::isfinite(sample) || sample < 0.0) {
                previousValid = false;
                continue;
            }
            const std::size_t slot = first + i;
            const D2D1_POINT_2F point = D2D1::Point2F(
                x + static_cast<float>(slot) * stepX,
                baseline - TrendHeight(sample, scale, maxHeight - 5.0F));
            if (previousValid) {
                Line(previous, point, ink, 4.0F);
                Line(previous, point, chartColor, 2.5F);
            }
            Fill(D2D1::Ellipse(point, 2.3F, 2.3F), chartColor);
            previous = point;
            previousValid = true;
        }
    }

    float MeasureReadoutWidth(const std::wstring& value, int size, bool mono = true,
        bool compactDecimal = false) {
        if (value.empty()) return 0.0F;
        IDWriteTextFormat* format = Format(size, mono, true);
        ComPtr<IDWriteTextLayout> layout;
        DWRITE_TEXT_METRICS metrics{};
        if (format && SUCCEEDED(writeFactory->CreateTextLayout(value.c_str(),
            static_cast<UINT32>(value.size()), format, 4096.0F, 96.0F, layout.GetAddressOf()))) {
            if (compactDecimal) CompactDecimalPoint(layout.Get(), value, size);
            if (SUCCEEDED(layout->GetMetrics(&metrics))) {
                return metrics.widthIncludingTrailingWhitespace;
            }
        }
        return static_cast<float>(value.size()) * static_cast<float>(size) * 0.6F;
    }

    const NetworkReadout& GetNetworkReadout(double sample, float width) {
        if (!std::isfinite(sample) || sample < 0.0) sample = -1.0;
        auto& net = networkReadout;
        if (sample == net.sample) return net;

        net.sample = sample;
        const auto display = FormatNetworkRate(sample, net.unit);
        if (display.value == net.display.value && display.suffix == net.display.suffix) return net;

        net.display = display;
        net.numberSize = kNumericReadoutSize;
        net.numberWidth = MeasureReadoutWidth(net.display.value, net.numberSize, false, true);
        if (!net.display.suffix.empty()) {
            const float available = width - kNetworkSuffixGap -
                MeasureReadoutWidth(net.display.suffix, kReadoutSuffixSize);
            if (net.numberWidth > available) {
                net.numberSize = std::max(12, static_cast<int>(std::floor(
                    static_cast<float>(kNumericReadoutSize) * available / net.numberWidth)));
                net.numberWidth = MeasureReadoutWidth(net.display.value, net.numberSize, false, true);
            }
        }
        return net;
    }

    void DrawRamReadout(std::uint64_t usedBytes, std::uint64_t totalBytes,
        float left, float right, float top) {
        const std::wstring used = GigaBytes(usedBytes, 1);
        const std::wstring total = L"/" + GigaBytes(totalBytes, 1);
        constexpr float pairGap = 1.0F;
        constexpr float unitGap = 6.0F;
        constexpr float safetyMargin = 8.0F;
        const float available = std::max(0.0F, right - left - safetyMargin);
        int usedSize = kNumericReadoutSize;
        int totalSize = 23;
        int unitSize = kReadoutSuffixSize;
        float usedWidth = MeasureReadoutWidth(used, usedSize, false, true);
        float totalWidth = MeasureReadoutWidth(total, totalSize, false, true);
        float unitWidth = MeasureReadoutWidth(L"GB", unitSize);
        while (usedWidth + totalWidth + unitWidth + pairGap + unitGap > available) {
            if (totalSize > 16) {
                --totalSize;
            } else if (usedSize > 24) {
                --usedSize;
            } else if (unitSize > 10) {
                --unitSize;
            } else {
                break;
            }
            usedWidth = MeasureReadoutWidth(used, usedSize, false, true);
            totalWidth = MeasureReadoutWidth(total, totalSize, false, true);
            unitWidth = MeasureReadoutWidth(L"GB", unitSize);
        }

        const Rgba primary = lightTheme ? Color(34, 46, 66) : Color(242, 245, 251);
        const Rgba secondary = lightTheme ? Color(80, 94, 115) : Color(192, 204, 221);
        const Rgba unit = lightTheme ? Color(48, 63, 85) : Color(224, 232, 244);
        float x = left;
        ReadoutText(used, D2D1::RectF(x, top + 24.0F, x + usedWidth + 3.0F, top + 69.0F),
            usedSize, primary);
        x += usedWidth + pairGap;
        ReadoutText(total, D2D1::RectF(x, top + 28.0F, x + totalWidth + 3.0F, top + 73.0F),
            totalSize, secondary);
        x += totalWidth + unitGap;
        Text(L"GB", D2D1::RectF(x, top + 44.0F, right, top + 66.0F),
            unitSize, unit, true, true, DWRITE_TEXT_ALIGNMENT_LEADING, true);
    }

    void DrawTile(const Settings& settings, const MetricsSnapshot& metrics,
        const MetricHistory& history, std::size_t historyCount,
        std::size_t index, D2D1_RECT_F rect, const WaveTrace* wave) {
        static constexpr Rgba accents[] = {
            Color(111, 183, 255), Color(79, 220, 169),
            Color(183, 153, 255), Color(255, 181, 128)
        };
        static constexpr Rgba daylightAccents[] = {
            Color(31, 91, 164), Color(17, 112, 80),
            Color(108, 65, 166), Color(157, 76, 31)
        };
        const Rgba chartColor = lightTheme ? daylightAccents[index] : accents[index];

        static const wchar_t* labels[] = {L"CPU", L"RAM", L"GPU", L"NET"};
        const float left = rect.left + 15.0F;
        Text(labels[index], D2D1::RectF(left, rect.top + 4.0F, rect.right - 10.0F, rect.top + 24.0F),
            14, chartColor, false, true, DWRITE_TEXT_ALIGNMENT_LEADING, true);

        std::wstring value;
        std::wstring suffix;
        const float valueRight = rect.right - 10.0F;
        const NetworkReadout* net = nullptr;
        switch (index) {
        case 0:
            value = metrics.cpuPercent < 0.0 ? L"--" : Number(metrics.cpuPercent);
            suffix = metrics.cpuPercent < 0.0 ? L"" : L"%";
            break;
        case 1:
            if (metrics.memoryTotalBytes == 0) {
                value = L"--";
            } else {
                value = GigaBytes(metrics.memoryUsedBytes, 1) + L"/" +
                    GigaBytes(metrics.memoryTotalBytes, 1);
                suffix = L" GB";
            }
            break;
        case 2:
            value = metrics.gpuPercent < 0.0 ? L"--" : Number(metrics.gpuPercent);
            suffix = metrics.gpuPercent < 0.0 ? L"" : L"%";
            break;
        default:
            net = &GetNetworkReadout(metrics.downloadMBps, valueRight - left);
            break;
        }

        if (index == 1 && metrics.memoryTotalBytes != 0) {
            DrawRamReadout(metrics.memoryUsedBytes, metrics.memoryTotalBytes,
                left, valueRight, rect.top);
        } else {
            const int valueSize = net ? net->numberSize : kReadoutSize;
            const float numberWidth = net ? net->numberWidth : static_cast<float>(value.size()) * 24.0F;
            const auto& readout = net ? net->display.value : value;
            const auto& readoutSuffix = net ? net->display.suffix : suffix;
            if (net) {
                ReadoutText(readout, D2D1::RectF(left, rect.top + 24.0F, valueRight, rect.top + 69.0F),
                    valueSize, lightTheme ? Color(34, 46, 66) : Color(242, 245, 251));
            } else {
                Text(readout, D2D1::RectF(left, rect.top + 24.0F, valueRight, rect.top + 69.0F),
                    valueSize, lightTheme ? Color(34, 46, 66) : Color(242, 245, 251), true, true,
                    DWRITE_TEXT_ALIGNMENT_LEADING, true);
            }
            if (!readoutSuffix.empty()) {
                const float suffixLeft = left + numberWidth + (net ? kNetworkSuffixGap : 2.0F);
                Text(readoutSuffix, D2D1::RectF(suffixLeft, rect.top + 44.0F, valueRight, rect.top + 66.0F),
                    kReadoutSuffixSize, lightTheme ? Color(48, 63, 85) : Color(224, 232, 244), true, true, DWRITE_TEXT_ALIGNMENT_LEADING, true);
            }
        }

        DrawHistory(history, historyCount, index, rect.left + 15.0F,
            rect.bottom - 64.0F, rect.right - rect.left - 30.0F, 62.0F,
            settings.chartStyle, chartColor, wave, metrics.downloadCapacityMBps);
    }

    bool ResolveLightTheme(ColorTheme requested) noexcept {
        if (requested == ColorTheme::Daylight) return true;
        if (requested == ColorTheme::Midnight) return false;

        const ULONGLONG now = GetTickCount64();
        if (systemThemeCheckedAt == 0 || now < systemThemeCheckedAt ||
            now - systemThemeCheckedAt >= 1000) {
            DWORD value = 1;
            DWORD valueSize = sizeof(value);
            const LSTATUS status = RegGetValueW(HKEY_CURRENT_USER,
                L"Software\\Microsoft\\Windows\\CurrentVersion\\Themes\\Personalize",
                L"AppsUseLightTheme", RRF_RT_REG_DWORD, nullptr, &value, &valueSize);
            if (status == ERROR_SUCCESS) systemLightTheme = value != 0;
            systemThemeCheckedAt = now;
        }
        return systemLightTheme;
    }

    bool Draw(const Settings& settings, const MetricsSnapshot& metrics,
        const MetricHistory& history, std::size_t historyCount, bool busy,
        const std::wstring& status, UINT actualWidth = 0, UINT actualHeight = 0,
        bool memoryActionHover = false, const WaveTrace* wave = nullptr) {
        if (!d2dFactory || !writeFactory || !wicFactory) {
            return false;
        }
        const UINT width = actualWidth == 0 ? static_cast<UINT>(std::clamp(settings.widthDip, 340, 560)) : actualWidth;
        const UINT height = actualHeight == 0 ? static_cast<UINT>(std::clamp(settings.heightDip, 240, 420)) : actualHeight;
        if (!EnsureSurface(width, height)) {
            return false;
        }

        lightTheme = ResolveLightTheme(settings.colorTheme);
        target->BeginDraw();
        target->SetTransform(D2D1::Matrix3x2F::Scale(
            static_cast<float>(width) / kBaseWidth,
            static_cast<float>(height) / kBaseHeight));
        target->Clear(D2D1::ColorF(0, 0, 0, 0));

        // Layered windows pass fully transparent pixels through before hit testing.
        // Cover the shell's 8-DIP resize edges and its upper drag surface with real
        // low-alpha pixels, accounting for the independently configurable size.
        const float edgeX = 16.0F * kBaseWidth / static_cast<float>(std::clamp(settings.widthDip, 340, 560));
        const float edgeY = 16.0F * kBaseHeight / static_cast<float>(std::clamp(settings.heightDip, 240, 420));
        const Rgba grabColor = Color(83, 91, 99, 0.012F);
        Fill(D2D1::RectF(0, 0, kBaseWidth, edgeY), grabColor);
        Fill(D2D1::RectF(0, kBaseHeight - edgeY, kBaseWidth, kBaseHeight), grabColor);
        Fill(D2D1::RectF(0, edgeY, edgeX, kBaseHeight - edgeY), grabColor);
        Fill(D2D1::RectF(kBaseWidth - edgeX, edgeY, kBaseWidth, kBaseHeight - edgeY), grabColor);
        Fill(D2D1::RectF(edgeX, edgeY, kBaseWidth - edgeX, 46.0F), grabColor);

        const D2D1_RECT_F tiles[] = {
            D2D1::RectF(10, 10, 205, 145),
            D2D1::RectF(215, 10, 410, 145),
            D2D1::RectF(10, 155, 205, 290),
            D2D1::RectF(215, 155, 410, 290),
        };
        for (std::size_t i = 0; i < std::size(tiles); ++i) {
            DrawTile(settings, metrics, history, historyCount, i, tiles[i], wave);
        }

        // Borderless RAM action, with a nearly invisible hit surface in
        // transparent mode so every pixel of the label remains clickable.
        const auto actionRect = D2D1::RectF(layout::MemoryActionLeft, layout::MemoryActionTop,
            layout::MemoryActionRight, layout::MemoryActionBottom);
        Fill(actionRect, Color(83, 91, 99, 0.012F));
        const Rgba actionColor = lightTheme
            ? (memoryActionHover ? Color(17, 134, 97) : Color(17, 112, 80))
            : (memoryActionHover ? Color(103, 239, 187) : Color(79, 220, 169));
        const std::wstring actionText = busy ? L"优化中…" :
            (status.empty() ? L"内存优化" : status);
        Text(actionText, actionRect, actionText.size() > 8 ? 11 : 12, actionColor,
            false, true, DWRITE_TEXT_ALIGNMENT_CENTER, true);
        if (memoryActionHover) {
            Line(D2D1::Point2F(actionRect.left + 25.0F, actionRect.bottom - 2.0F),
                D2D1::Point2F(actionRect.right - 25.0F, actionRect.bottom - 2.0F), actionColor, 1.2F);
        }

        target->SetTransform(D2D1::Matrix3x2F::Identity());
        const HRESULT result = target->EndDraw();
        if (FAILED(result)) {
            if (result == D2DERR_RECREATE_TARGET) {
                ResetSurface();
            }
            error = HResultText(L"绘制组件失败", result);
            return false;
        }
        error.clear();
        return true;
    }

    bool CopyBitmapToDib() {
        if (!bitmap || surfaceWidth == 0 || surfaceHeight == 0) {
            error = L"离屏画布尚未生成。";
            return false;
        }
        if (!dib || dibWidth != surfaceWidth || dibHeight != surfaceHeight) {
            ResetDib();
            dibDc = CreateCompatibleDC(nullptr);
            if (!dibDc) {
                error = L"创建分层窗口缓冲区失败。";
                return false;
            }
            BITMAPINFO info{};
            info.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
            info.bmiHeader.biWidth = static_cast<LONG>(surfaceWidth);
            info.bmiHeader.biHeight = -static_cast<LONG>(surfaceHeight);
            info.bmiHeader.biPlanes = 1;
            info.bmiHeader.biBitCount = 32;
            info.bmiHeader.biCompression = BI_RGB;
            dib = CreateDIBSection(dibDc, &info, DIB_RGB_COLORS, &dibPixels, nullptr, 0);
            if (!dib || !dibPixels) {
                error = L"分配分层窗口像素缓冲区失败。";
                ResetDib();
                return false;
            }
            oldDib = SelectObject(dibDc, dib);
            dibWidth = surfaceWidth;
            dibHeight = surfaceHeight;
        }

        const WICRect rect{0, 0, static_cast<INT>(surfaceWidth), static_cast<INT>(surfaceHeight)};
        ComPtr<IWICBitmapLock> lock;
        HRESULT result = bitmap->Lock(&rect, WICBitmapLockRead, lock.GetAddressOf());
        if (FAILED(result)) {
            error = HResultText(L"读取离屏画布失败", result);
            return false;
        }
        UINT stride = 0;
        UINT bufferSize = 0;
        BYTE* source = nullptr;
        result = lock->GetStride(&stride);
        if (SUCCEEDED(result)) {
            result = lock->GetDataPointer(&bufferSize, &source);
        }
        if (FAILED(result) || !source || stride < surfaceWidth * 4) {
            error = HResultText(L"读取像素数据失败", FAILED(result) ? result : E_FAIL);
            return false;
        }
        const std::size_t rowBytes = static_cast<std::size_t>(surfaceWidth) * 4U;
        auto* destination = static_cast<BYTE*>(dibPixels);
        for (UINT row = 0; row < surfaceHeight; ++row) {
            std::memcpy(destination + static_cast<std::size_t>(row) * rowBytes,
                source + static_cast<std::size_t>(row) * stride, rowBytes);
        }
        (void)bufferSize;
        return true;
    }

    bool Export(const std::wstring& path) {
        if (path.empty() || !bitmap) {
            error = L"PNG 路径无效或画布尚未生成。";
            return false;
        }
        ComPtr<IWICStream> stream;
        HRESULT result = wicFactory->CreateStream(stream.GetAddressOf());
        if (SUCCEEDED(result)) {
            result = stream->InitializeFromFilename(path.c_str(), GENERIC_WRITE);
        }
        if (FAILED(result)) {
            error = HResultText(L"创建 PNG 文件失败", result);
            return false;
        }

        ComPtr<IWICBitmapEncoder> encoder;
        result = wicFactory->CreateEncoder(GUID_ContainerFormatPng, nullptr,
            encoder.GetAddressOf());
        if (SUCCEEDED(result)) {
            result = encoder->Initialize(stream.Get(), WICBitmapEncoderNoCache);
        }
        ComPtr<IWICBitmapFrameEncode> frame;
        ComPtr<IPropertyBag2> properties;
        if (SUCCEEDED(result)) {
            result = encoder->CreateNewFrame(frame.GetAddressOf(), properties.GetAddressOf());
        }
        if (SUCCEEDED(result)) {
            result = frame->Initialize(properties.Get());
        }
        if (SUCCEEDED(result)) {
            result = frame->SetSize(surfaceWidth, surfaceHeight);
        }
        WICPixelFormatGUID pixelFormat = GUID_WICPixelFormat32bppBGRA;
        if (SUCCEEDED(result)) {
            result = frame->SetPixelFormat(&pixelFormat);
        }
        ComPtr<IWICFormatConverter> converter;
        if (SUCCEEDED(result)) {
            result = wicFactory->CreateFormatConverter(converter.GetAddressOf());
        }
        if (SUCCEEDED(result)) {
            result = converter->Initialize(bitmap.Get(), GUID_WICPixelFormat32bppBGRA,
                WICBitmapDitherTypeNone, nullptr, 0.0, WICBitmapPaletteTypeCustom);
        }
        if (SUCCEEDED(result)) {
            result = frame->WriteSource(converter.Get(), nullptr);
        }
        if (SUCCEEDED(result)) {
            result = frame->Commit();
        }
        if (SUCCEEDED(result)) {
            result = encoder->Commit();
        }
        if (FAILED(result)) {
            error = HResultText(L"写入 PNG 失败", result);
            return false;
        }
        error.clear();
        return true;
    }
};

Renderer::Renderer() : state_(std::make_unique<State>()) {}
Renderer::~Renderer() = default;

bool Renderer::Render(HWND hwnd, const Settings& settings,
    const MetricsSnapshot& metrics, const MetricHistory& history,
    std::size_t historyCount, bool busy, const std::wstring& status, bool memoryActionHover,
    const WaveTrace* wave) {
    if (!hwnd || !IsWindow(hwnd)) {
        state_->error = L"主窗口句柄无效。";
        return false;
    }
    RECT clientRect{};
    if (!GetClientRect(hwnd, &clientRect)) {
        state_->error = L"读取组件尺寸失败。";
        return false;
    }
    const UINT width = static_cast<UINT>(std::max<LONG>(clientRect.right - clientRect.left, 1));
    const UINT height = static_cast<UINT>(std::max<LONG>(clientRect.bottom - clientRect.top, 1));
    RECT windowRect{};
    if (!GetWindowRect(hwnd, &windowRect)) {
        state_->error = L"读取组件窗口位置失败。";
        return false;
    }
    if (!state_->Draw(settings, metrics, history, historyCount, busy, status, width, height, memoryActionHover, wave) ||
        !state_->CopyBitmapToDib()) {
        return false;
    }
    SIZE size{static_cast<LONG>(state_->surfaceWidth), static_cast<LONG>(state_->surfaceHeight)};
    POINT destination{windowRect.left, windowRect.top};
    POINT source{0, 0};
    BLENDFUNCTION blend{AC_SRC_OVER, 0, 255, AC_SRC_ALPHA};
    if (!UpdateLayeredWindow(hwnd, nullptr, &destination, &size, state_->dibDc,
        &source, 0, &blend, ULW_ALPHA)) {
        state_->error = L"更新分层窗口失败，错误码 " + std::to_wstring(GetLastError()) + L"。";
        return false;
    }
    state_->error.clear();
    return true;
}

bool Renderer::ExportPng(const std::wstring& path, const Settings& settings,
    const MetricsSnapshot& metrics, const MetricHistory& history,
    std::size_t historyCount, bool busy, const std::wstring& status, bool memoryActionHover,
    const WaveTrace* wave) {
    if (!state_->Draw(settings, metrics, history, historyCount, busy, status, 0, 0, memoryActionHover, wave)) {
        return false;
    }
    return state_->Export(path);
}

const std::wstring& Renderer::LastError() const noexcept {
    return state_->error;
}

} // namespace sysdash
