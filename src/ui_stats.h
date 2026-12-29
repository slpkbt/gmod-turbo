#pragma once
#include "ui_catalog.h"

namespace ui {

// Counters describe the whole session. A count can outlive the switch that
// produced it. Zero never implies a feature is missing or working.
inline bool counter(const Entry& e,wchar_t (&buffer)[96]) {
    const auto field=e.toggle;
    auto number=[](const auto& x){return x.load(std::memory_order_relaxed);};
    auto value=[&](const wchar_t* title,uint64_t count) {
        if(!count)return false;
        swprintf(buffer,96,L"%ls   %llu",title,static_cast<unsigned long long>(count));
        return true;
    };
    auto hits=tr(L"Cache hits",L"Попадания");
    auto filtered=tr(L"Calls skipped",L"Пропуски вызовов");
    auto culled=tr(L"Skipped",L"Пропущено");
    if(field==&TurboConfig::enable_state_cache)return value(filtered,number(g_stats.state_calls_filtered));
    if(field==&TurboConfig::enable_shader_const_cache)return value(filtered,number(g_stats.const_calls_filtered));
    if(field==&TurboConfig::enable_resource_cache)return value(filtered,number(g_stats.res_calls_filtered));
    if(field==&TurboConfig::enable_bone_cache)return value(hits,number(g_stats.bones_cached_hits));
    if(field==&TurboConfig::enable_smart_shadows)return value(culled,number(g_stats.shadows_throttled));
    if(field==&TurboConfig::enable_hiz_occlusion)return value(culled,number(g_stats.hiz_culled_models));
    if(field==&TurboConfig::enable_staticprop_cull)return value(culled,number(g_stats.staticprops_culled)+number(g_stats.small_models_culled));
    if(field==&TurboConfig::enable_particle_cull)return value(culled,number(g_stats.particles_culled));
    if(field==&TurboConfig::enable_interp_throttle)return value(filtered,number(g_stats.interp_throttled)+
        number(g_stats.anim_throttled)+number(g_stats.think_throttled));
    if(field==&TurboConfig::enable_surface_turbo)return value(hits,number(g_stats.surface_text_hits));
    if(field==&TurboConfig::enable_threadpool_unlock)return value(tr(L"Worker threads",L"Рабочие потоки"),number(g_stats.threadpool_threads));
    if(field==&TurboConfig::enable_filesystem_cache)return value(hits,number(g_stats.fs_neg_cache_hits));
    if(field==&TurboConfig::enable_postspawn_prewarm)return value(tr(L"Read, MiB",L"Прочитано, МиБ"),number(g_stats.postspawn_prewarmed_mb));
    if(field==&TurboConfig::enable_console_dedup)return value(culled,number(g_stats.console_spam_filtered));
    if(field==&TurboConfig::enable_font_dedup)return value(culled,number(g_stats.fonts_deduped));
    if(field==&TurboConfig::enable_frame_budget_gc)return value(tr(L"GC steps",L"Шаги сборки"),number(g_stats.luajit_gc_steps));
    if(field==&TurboConfig::enable_workshop_turbo)return value(tr(L"Extracted",L"Распаковано"),number(g_stats.workshop_extracted));
    if(field==&TurboConfig::enable_async_lua_cache)return value(tr(L"Files cached",L"Файлов в кэше"),number(g_stats.lua_files_cached_async));
    if(field==&TurboConfig::enable_fastdl_parallel)return value(tr(L"Files prefetched",L"Загружено заранее"),number(g_stats.fastdl_prefetched));
    if(field==&TurboConfig::enable_server_browser_turbo)return value(tr(L"Servers cached",L"Серверов в кэше"),number(g_stats.servers_cached_count));
    if(field==&TurboConfig::enable_slab_allocator)return value(tr(L"Allocations",L"Выделения"),number(g_stats.slab_alloc_hits));
    if(field==&TurboConfig::enable_skip_startup_workshop)return value(culled,number(g_stats.fastboot_addons_skipped));
    if(field==&TurboConfig::enable_fast_disconnect && number(g_stats.fastdisconnect_last_ms)>0) {
        swprintf(buffer,96,tr(L"Last   %.0f ms",L"Последний выход   %.0f мс"),number(g_stats.fastdisconnect_last_ms));
        return true;
    }
    if((field==&TurboConfig::enable_fast_join || e.kind==Kind::Hyper) && number(g_stats.fastjoin_last_sec)>0) {
        swprintf(buffer,96,tr(L"Last   %.1f s",L"Последний вход   %.1f с"),number(g_stats.fastjoin_last_sec));
        return true;
    }
    return false;
}
} // namespace ui
