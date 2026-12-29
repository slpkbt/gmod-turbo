#pragma once
#include <cstdint>

// Values are RGB for the overlay. Win32 COLORREF uses a different byte order.
namespace ui {
inline constexpr uint32_t bg       = 0x10141D;
inline constexpr uint32_t rail     = 0x141A25;
inline constexpr uint32_t panel    = 0x19212E;
inline constexpr uint32_t line     = 0x2B3647;
inline constexpr uint32_t hover    = 0x233044;
inline constexpr uint32_t accent   = 0x6FD8FF;
inline constexpr uint32_t selected = 0x17384E;
inline constexpr uint32_t text     = 0xF0F5FC;
inline constexpr uint32_t muted    = 0xAABBD1;
inline constexpr uint32_t good     = 0x6CE4BD;
inline constexpr uint32_t warn     = 0xFFD188;
inline constexpr uint32_t error    = 0xFF969D;
constexpr uint32_t rgb(uint32_t c) {
    return ((c & 255) << 16) | (c & 0xFF00) | ((c >> 16) & 255);
}
} // namespace ui
