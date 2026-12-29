#pragma once
#include <windows.h>
#include <tlhelp32.h>
#include <atomic>
#include <cstdint>
#include <iterator>
#include <mutex>

namespace cpu {
// Capture each address range once per scan. Take a loader reference while
// reading the PE headers, never keep pointers into the module across scans.
struct Image {
    uintptr_t base = 0, size = 0;

    explicit Image(const char* name) {
        HMODULE h = nullptr;
        if (!name || !GetModuleHandleExA(0, name, &h)) return;
        base = reinterpret_cast<uintptr_t>(h);
        const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(h);
        const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS*>(base + dos->e_lfanew);
        size = nt->OptionalHeader.SizeOfImage;
        FreeLibrary(h);
    }
    bool has(uintptr_t address) const { return address - base < size; }
};

struct Images {
    Image cef, html, chrome, audio{"bass.dll"}, speech{"vaudio_speex.dll"};
    Image dxvk{"d3d9_dxvk.dll"}, materials{"materialsystem.dll"};
    Image pool{"vstdlib.dll"}, studio{"studiorender.dll"};

    explicit Images(bool inGame) : cef(inGame ? "libcef.dll" : nullptr),
        html(inGame ? "html_chromium.dll" : nullptr), chrome(inGame ? "chrome_elf.dll" : nullptr) {}
    bool chromium(uintptr_t p) const { return cef.has(p) || html.has(p) || chrome.has(p); }
    bool worker(uintptr_t p) const { return materials.has(p) || pool.has(p) || studio.has(p); }
};

// Win64 GMod uses its own executable as a CEF helper. Exclude other tools
// and secondary game instances without CEF, even when launched by the game.
inline bool sameImage(HANDLE child) {
    WCHAR parentPath[1024], childPath[1024];
    DWORD a = 1024, b = 1024;
    return QueryFullProcessImageNameW(GetCurrentProcess(), 0, parentPath, &a) &&
           QueryFullProcessImageNameW(child, 0, childPath, &b) &&
           CompareStringOrdinal(parentPath, int(a), childPath, int(b), TRUE) == CSTR_EQUAL;
}

inline bool hasCef(DWORD pid) {
    HANDLE modules = CreateToolhelp32Snapshot(TH32CS_SNAPMODULE, pid);
    if (modules == INVALID_HANDLE_VALUE) return false;
    MODULEENTRY32W mod{};
    mod.dwSize = sizeof(mod);
    bool match = false;
    if (Module32FirstW(modules, &mod)) {
        do {
            if (_wcsicmp(mod.szModule, L"libcef.dll") == 0) { match = true; break; }
        } while (Module32NextW(modules, &mod));
    }
    CloseHandle(modules);
    return match;
}

struct Saved {
    HANDLE h{};
    DWORD id{};
    bool process{};
    int priority{};
    bool priorityChanged{};
    DWORD_PTR original{}, applied{};

    DWORD_PTR mask() const {
        if (process) {
            DWORD_PTR allowed = 0, system = 0;
            return GetProcessAffinityMask(h, &allowed, &system) ? allowed : 0;
        }
        GROUP_AFFINITY group{};
        return GetThreadGroupAffinity(h, &group) && !group.Group ? group.Mask : 0;
    }

    bool setMask(DWORD_PTR m) const {
        return process ? SetProcessAffinityMask(h, m) != 0 : SetThreadAffinityMask(h, m) != 0;
    }

    bool lower(DWORD_PTR target) {
        if (process) {
            priority = int(GetPriorityClass(h));
            if (priority == NORMAL_PRIORITY_CLASS || priority == ABOVE_NORMAL_PRIORITY_CLASS ||
                priority == HIGH_PRIORITY_CLASS)
                priorityChanged = SetPriorityClass(h, BELOW_NORMAL_PRIORITY_CLASS) != 0;
        } else {
            priority = GetThreadPriority(h);
            if (priority != THREAD_PRIORITY_ERROR_RETURN && priority > THREAD_PRIORITY_BELOW_NORMAL)
                priorityChanged = SetThreadPriority(h, THREAD_PRIORITY_BELOW_NORMAL) != 0;
        }
        if (target) {
            original = mask();
            const auto subset = original & target;
            if (subset && subset != original && setMask(subset)) applied = subset;
        }
        return priorityChanged || applied;
    }

    void restore() const {
        // Respect any newer changes made by the application or user.
        if (applied && mask() == applied) setMask(original);
        if (!priorityChanged) return;
        if (process) {
            if (GetPriorityClass(h) == BELOW_NORMAL_PRIORITY_CLASS) SetPriorityClass(h, DWORD(priority));
        } else if (GetThreadPriority(h) == THREAD_PRIORITY_BELOW_NORMAL) {
            SetThreadPriority(h, priority);
        }
    }
};

// Only handles whose settings we changed are retained. A bounded list avoids
// stale PID/TID ownership, allocations or global snapshots on disconnect.
class Chromium {
    std::mutex lock;
    Saved records[128]{};
    size_t count = 0;

public:
    void prune() {
        std::lock_guard guard(lock);
        for (size_t i = 0; i < count;) {
            if (WaitForSingleObject(records[i].h, 0) == WAIT_TIMEOUT) { ++i; continue; }
            CloseHandle(records[i].h);
            records[i] = records[--count];
        }
    }

    bool contains(DWORD id, bool process) {
        std::lock_guard guard(lock);
        for (size_t i = 0; i < count; ++i)
            if (records[i].id == id && records[i].process == process) return true;
        return false;
    }

    // Only called by the watcher. No snapshots or loader calls under lock.
    // A true return transfers ownership of the handle until restore or exit.
    bool demote(HANDLE h, DWORD id, bool process, DWORD_PTR target, const std::atomic<bool>& active) {
        std::lock_guard guard(lock);
        if (!active.load(std::memory_order_acquire) || count == std::size(records) ||
            WaitForSingleObject(h, 0) != WAIT_TIMEOUT) return false;
        Saved item{h, id, process};
        if (!item.lower(target)) return false;
        records[count++] = item;
        return true;
    }

    void restore() {
        std::lock_guard guard(lock);
        while (count) {
            const Saved& item = records[--count];
            if (WaitForSingleObject(item.h, 0) == WAIT_TIMEOUT) item.restore();
            CloseHandle(item.h);
        }
    }
};
} // namespace cpu
