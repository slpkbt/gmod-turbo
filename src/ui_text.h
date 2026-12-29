#pragma once
#include "config.h"

namespace ui {
// Narrow strings are UTF-8. Windows controls and the overlay use UTF-16.
// A locale can be explicitly pinned while painting a frame or building a log.
template<class Char>
constexpr const Char* tr(const Char* en, const Char* ru, bool russian) {
    return russian && ru && *ru ? ru : en;
}
template<class Char>
inline const Char* tr(const Char* en, const Char* ru) {
    return tr(en, ru, g_cfg.ui_russian);
}
struct Label {
    const wchar_t *en, *ru;
    const wchar_t* get() const { return tr(en, ru); }
};
} // namespace ui
