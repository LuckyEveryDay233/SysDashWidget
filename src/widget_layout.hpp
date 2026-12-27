#pragma once

namespace sysdash::layout {

// Shared by rendering and native hit testing, in the 420 x 300 design space.
constexpr int Width = 420;
constexpr int Height = 300;
constexpr int MemoryActionLeft = 300;
constexpr int MemoryActionTop = 12;
constexpr int MemoryActionRight = 398;
constexpr int MemoryActionBottom = 34;

constexpr bool HitsMemoryAction(int x, int y, int width, int height) noexcept {
    return width > 0 && height > 0 &&
        static_cast<long long>(x) * Width >= static_cast<long long>(MemoryActionLeft) * width &&
        static_cast<long long>(x) * Width < static_cast<long long>(MemoryActionRight) * width &&
        static_cast<long long>(y) * Height >= static_cast<long long>(MemoryActionTop) * height &&
        static_cast<long long>(y) * Height < static_cast<long long>(MemoryActionBottom) * height;
}

constexpr bool ShouldEnableMemoryActionHitTest(int x, int y, int width, int height,
    bool desktopIsForeground) noexcept {
    return desktopIsForeground && HitsMemoryAction(x, y, width, height);
}

} // namespace sysdash::layout
