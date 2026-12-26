#pragma once
// Included beside SpikeCatcher so both users share one bounded stack walker.
static std::atomic<int64_t> bootGameUI{}, bootMenu{};
static int64_t BootTick() {
    LARGE_INTEGER now{};
    QueryPerformanceCounter(&now);
    return now.QuadPart;
}
static void BootMark(std::atomic<int64_t>& marker) {
    int64_t empty = 0;
    marker.compare_exchange_strong(empty, BootTick());
}

template<class Capture, class Refresh, class Find>
static void RunBootProfile(HANDLE main, Capture capture, Refresh refresh, Find find) {
    struct Trace {
        uintptr_t chain[16]{};
        uint8_t n{};
        bool inWait{}, jitTop{};
    };
    LARGE_INTEGER freq{};
    QueryPerformanceFrequency(&freq);
    const auto start = BootTick();
    auto ms = [&](int64_t t) { return (t-start)*1000.0/freq.QuadPart; };
    std::string rows;
    rows.reserve(512*1024);
    int count = 0;
    double nextRefresh = 0;
    while (g_running.load() && !bootMenu.load() && count < 5000) {
        auto t = ms(BootTick());
        if (t >= 30000) break;
        if (t >= nextRefresh) { refresh(); nextRefresh = t + 100; }
        Trace trace{};
        t = ms(BootTick());
        capture(trace, 16, true);
        FILETIME creation{}, exit{}, kernel{}, user{};
        IO_COUNTERS io{};
        auto ticks = [](FILETIME f) { return (uint64_t(f.dwHighDateTime)<<32) | f.dwLowDateTime; };
        double cpu = GetThreadTimes(main,&creation,&exit,&kernel,&user)
            ? (ticks(kernel)+ticks(user))/10000.0 : -1;
        char buf[256];
        snprintf(buf,sizeof(buf),"%.3f\t%.3f\t%lld\t", t,cpu,
                 GetProcessIoCounters(GetCurrentProcess(),&io) ? (long long)io.ReadTransferCount : -1LL);
        rows += buf;
        for (unsigned i=0; i<trace.n; ++i) {
            if (i) rows += ' ';
            auto ip = trace.chain[i];
            if (auto m = find(ip)) {
                snprintf(buf,sizeof(buf),"+%llx",(unsigned long long)(ip-m->base));
                rows += m->name;
                rows += buf;
            } else rows += "unknown";
        }
        rows += '\n';
        ++count;
        Sleep(6);
    }
    auto ui = bootGameUI.load(), menu = bootMenu.load();
    auto path = std::wstring(g_moduleDir) + L"\\boot_profile.tsv";
    FILE* out = _wfopen(path.c_str(), L"wb");
    if (!out) { TurboLog("BootProfiler: cannot open output"); return; }
    int header = fprintf(out,"# tid=%lu gameui_ms=%.3f menu_ms=%.3f\ntime_ms\tcpu_ms\tprocess_read_bytes\tstack\n",
                         g_mainThreadId,ui ? ms(ui) : -1.,menu ? ms(menu) : -1.);
    bool ok = header>0 && fwrite(rows.data(),1,rows.size(),out)==rows.size();
    ok = fclose(out)==0 && ok;
    // Retain the last slow trace across subsequent warm launches.
    if (ok && ui && menu > ui && ms(menu) - ms(ui) >= 1000.) {
        auto slow = std::wstring(g_moduleDir) + L"\\boot_profile_slow.tsv";
        if (!CopyFileW(path.c_str(), slow.c_str(), FALSE))
            TurboLog("BootProfiler: slow trace copy failed (%lu)", GetLastError());
    }
    TurboLog("BootProfiler: %s samples=%d GameUI to Menu Lua=%.2f ms (-1 if unavailable)",
             ok ? "boot_profile.tsv" : "write failed", count, ui && menu && menu>ui ? ms(menu)-ms(ui) : -1.);
}
