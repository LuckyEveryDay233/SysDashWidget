#pragma once

#include <string>

namespace sysdash {

// Numeric value 1 is retained for older settings and normalized to Wave.
enum class ChartStyle { Bars = 0, LegacyLine = 1, Donut = 2, Wave = 3 };
// Preserve numeric values stored by earlier releases. System is appended.
enum class ColorTheme { Midnight, Daylight, System };
enum class Anchor {
    TopLeft,
    TopCenter,
    TopRight,
    MiddleLeft,
    Center,
    MiddleRight,
    BottomLeft,
    BottomCenter,
    BottomRight,
    Free
};

struct Settings {
    ChartStyle chartStyle = ChartStyle::Bars;
    ColorTheme colorTheme = ColorTheme::Daylight;
    Anchor anchor = Anchor::BottomRight;
    int widthDip = 420;
    int heightDip = 300;
    int offsetXDip = 0;
    int offsetYDip = 0;
    bool desktopPinned = true;
    bool clickThrough = false;
    std::wstring monitorDevice;
};

class SettingsStore final {
public:
    static Settings Load();
    static bool Save(const Settings& settings) noexcept;
    static bool VerifyLegacySettingsCompatibility() noexcept;
};

} // namespace sysdash
