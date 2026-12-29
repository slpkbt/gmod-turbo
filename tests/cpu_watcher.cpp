#define WIN32_LEAN_AND_MEAN
#include "../src/cpu_watcher.h"
#include <algorithm>
#include <array>
#include <cassert>
#include <cstdio>

// Isolated DLL classification benchmark, with no game modules loaded.
// Excludes enumeration, TID checks, OS scheduling, and the game itself.
static bool baseline(uintptr_t addr) {
    static const char* names[] = {"libcef.dll", "html_chromium.dll", "chrome_elf.dll", "bass.dll",
        "vaudio_speex.dll", "d3d9_dxvk.dll", "materialsystem.dll", "vstdlib.dll", "studiorender.dll"};
    for (auto name : names) {
        HMODULE h = GetModuleHandleA(name);
        if (!h) continue;
        auto base = uintptr_t(h);
        auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(h);
        auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS*>(base + dos->e_lfanew);
        if (addr >= base && addr < base + nt->OptionalHeader.SizeOfImage) return true;
    }
    return false;
}

template<bool Old>
static double scan(unsigned n) {
    LARGE_INTEGER begin{}, end{}, freq{};
    QueryPerformanceFrequency(&freq);
    unsigned matches = 0;
    QueryPerformanceCounter(&begin);
    if constexpr (Old) {
        for (unsigned i=0;i<n;++i) matches += baseline(uintptr_t(&scan<true>)+i);
    } else {
        cpu::Images dll(true);
        for (unsigned i=0;i<n;++i) {
            auto addr = uintptr_t(&scan<true>)+i;
            matches += dll.chromium(addr) || dll.audio.has(addr) || dll.speech.has(addr) ||
                       dll.dxvk.has(addr) || dll.worker(addr);
        }
    }
    QueryPerformanceCounter(&end);
    assert(!matches);
    return double(end.QuadPart - begin.QuadPart) * 1e6 / double(freq.QuadPart);
}

static void stale() {
    cpu::Chromium saved;
    std::atomic<bool> active{true};
    DWORD id = 0;
    HANDLE signal = CreateEventW(nullptr,TRUE,FALSE,nullptr);
    assert(signal);
    HANDLE th = CreateThread(nullptr,0,[](LPVOID e) -> DWORD {
        return WaitForSingleObject(e,5000);
    },signal,0,&id);
    assert(th && saved.demote(th,id,false,0,active));
    assert(saved.contains(id,false));
    assert(SetEvent(signal) && WaitForSingleObject(th,2000)==WAIT_OBJECT_0);
    saved.prune();
    assert(!saved.contains(id,false));
    CloseHandle(signal);
}

int main() {
    cpu::Image known("kernel32.dll");
    assert(known.base && known.has(known.base) && known.has(known.base+known.size-1));
    assert(!known.has(known.base-1) && !known.has(known.base+known.size));
    assert(!cpu::Image(nullptr).has(0));
    stale();
    for (auto n : {1u,16u,128u}) {
        std::array<double,31> old{}, now{};
        scan<true>(n);
        scan<false>(n);
        for (size_t i=0;i<old.size();++i) {
            if (i%2) {old[i]=scan<true>(n); now[i]=scan<false>(n);}
            else {now[i]=scan<false>(n); old[i]=scan<true>(n);}
        }
        std::sort(old.begin(),old.end());
        std::sort(now.begin(),now.end());
        std::printf("unknown=%u old_median_us=%.1f new_median_us=%.1f\n",n,old[15],now[15]);
    }
}
