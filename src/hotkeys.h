#pragma once
#include <atomic>
namespace hotkeys {
enum Key : unsigned { None, Menu, Reload, Hud, Profile };
constexpr Key choose(bool ctrl,bool shift,bool alt) {
    return alt ? Profile : ctrl ? Hud : shift ? Reload : Menu;
}
// Keep one edge even when both key messages arrive between Lua cycles.
// One consumer on the engine thread. Autorepeat never enqueues a toggle.
struct Latch {
    std::atomic<unsigned> pending{None};
    void edge(Key key,bool repeat) noexcept {
        if (!repeat) pending.store(key,std::memory_order_release);
    }
    unsigned take() noexcept {
        if (pending.load(std::memory_order_acquire)==None) return None;
        return pending.exchange(None,std::memory_order_acq_rel);
    }
};
inline Latch f11;
}
