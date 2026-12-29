#pragma once
#include "ui_text.h"
#include "ui_canvas.h"
#include <iterator>

namespace ui {

enum Page { Overview, Profiles, Graphics, Engine, Cpu, Lua, Loading, Network, Preferences, Updates, PageCount, Search=PageCount, Active };
struct Place { Icon glyph; Label name; };
inline constexpr Place pages[]={
    {Icon::Home,{L"Overview",L"Обзор"}},
    {Icon::Layers,{L"Profiles",L"Профили"}},
    {Icon::Screen,{L"Graphics",L"Графика"}},
    {Icon::Pulse,{L"Engine",L"Движок"}},
    {Icon::Chip,{L"Processor",L"Процессор"}},
    {Icon::Code,{L"Lua",L"Lua"}},
    {Icon::Rocket,{L"Loading",L"Загрузка"}},
    {Icon::Network,{L"Network",L"Сеть"}},
    {Icon::Tune,{L"Preferences",L"Настройки"}},
    {Icon::Download,{L"Updates",L"Обновления"}},
    {Icon::Search,{L"Search",L"Поиск"}},
    {Icon::Bolt,{L"Enabled in profile",L"Включено в профиле"}}
};

struct Profile {
    TurboPreset preset;
    Label name,desc;
    Icon glyph;
};
inline constexpr Profile profiles[]={
    {TurboPreset::Quality,{L"Quality",L"Качество"},
        {L"Keep the original effects, materials, models and addons.",
         L"Сохраняет исходные эффекты, материалы, модели и аддоны."},Icon::Cube},
    {TurboPreset::Balanced,{L"Balanced",L"Баланс"},
        {L"Trim shadows, lights and model decals. Cull small or hidden objects.",
         L"Упрощает тени, свет и декали. Скрывает мелкие и перекрытые объекты."},Icon::Tune},
    {TurboPreset::MaxFPS,{L"Performance",L"Производительность"},
        {L"Also reduce animation, particles, facial detail and water effects.",
         L"Дополнительно упрощает анимацию, частицы, мимику и эффекты воды."},Icon::Bolt},
    {TurboPreset::Custom,{L"Custom",L"Свой профиль"},
        {L"Keep your switches and release the profile’s engine graphics overrides.",
         L"Сохраняет переключатели и отменяет графические команды профиля."},Icon::Layers},
    {TurboPreset::Extreme,{L"Extreme (legacy)",L"Extreme (архив)"},
        {L"Aggressive visual reductions from an older configuration.",
         L"Значительное упрощение графики из старой конфигурации."},Icon::Clock}
};
inline const Profile& profile(TurboPreset preset) {
    for(auto& entry:profiles) if(entry.preset==preset) return entry;
    return profiles[0];
}

enum class Kind { Toggle, Volume, Language, Hyper, Fps, Spike, Export, Import, Reset,
                  Number, Auto, Projection, Hotkeys };
enum Flags { Live=0, Visual=1, Session=2, CustomOnly=4, Preference=8 };
using BoolField=bool TurboConfig::*;
using IntField=int TurboConfig::*;
struct Entry {
    Page page;
    int flags;
    Label title,desc;
    BoolField toggle;
    IntField number=nullptr;
    Kind kind=Kind::Toggle;

    // Consult the serialized key and lifecycle from the INI schema.
    enum Timing { Live, Boot, Install };
    struct Meta { const wchar_t *key; Timing timing; int lo,hi; const wchar_t *section; };
    constexpr Meta meta() const {
#define UI_WIDE(x) L##x
#define BOOL_FIELD(section,key,member,mode) if(toggle==&TurboConfig::member)return {UI_WIDE(#key),mode,0,1,UI_WIDE(#section)};
#define INT_FIELD(section,key,member,mode,lo,hi) if(number==&TurboConfig::member)return {UI_WIDE(#key),mode,lo,hi,UI_WIDE(#section)};
#include "settings.def"
#undef INT_FIELD
#undef BOOL_FIELD
#undef UI_WIDE
        return {L"",Live,0,0,L""};
    }
    bool enabled(const TurboConfig& cfg) const {
        return toggle ? cfg.*toggle : kind==Kind::Hyper && cfg.fastjoin_mode>=1;
    }
    bool customRequired(const TurboConfig& cfg) const {
        if (enabled(cfg)) return false;
        return ((flags&Visual) && cfg.preset==TurboPreset::Quality) ||
               ((flags&CustomOnly) && cfg.preset!=TurboPreset::Custom);
    }
    // A disabled parent preserves a child preference for later. Do not present it
    // as an active optimization or as a conflict the user has to resolve.
    enum Status { Ready, Idle, Conflict };
    struct Issue {
        const wchar_t* message=nullptr;
        BoolField parent=nullptr;
        Status status=Ready;
    };
    Issue issue(const TurboConfig& cfg) const {
        if ((kind==Kind::Hyper || toggle==&TurboConfig::enable_parallel_lua_unpack ||
             toggle==&TurboConfig::enable_postspawn_prewarm || toggle==&TurboConfig::remember_join_files ||
             toggle==&TurboConfig::enable_fastdl_parallel) && !cfg.enable_fast_join)
            return {tr(L"Requires FastJoin",L"Нужен быстрый вход FastJoin"),&TurboConfig::enable_fast_join,Idle};
        if(toggle==&TurboConfig::enable_fast_disconnect && !cfg.enable_fast_join)
            return {tr(L"Some effects require FastJoin",L"Часть функций требует FastJoin"),&TurboConfig::enable_fast_join,Conflict};
        if(toggle==&TurboConfig::fastboot_v4 && !cfg.enable_fast_boot)
            return {tr(L"Requires FastBoot",L"Нужен быстрый запуск FastBoot"),&TurboConfig::enable_fast_boot,Idle};
        if((toggle==&TurboConfig::pipeline_static_props || toggle==&TurboConfig::native_prop_commands ||
            kind==Kind::Projection) && !cfg.parallel_scene)
            return {tr(L"Requires Parallel scene",L"Нужна параллельная сцена"),&TurboConfig::parallel_scene,
                toggle==&TurboConfig::native_prop_commands?Conflict:Idle};
        if(toggle==&TurboConfig::pipeline_static_props || toggle==&TurboConfig::native_prop_commands) {
            if(!cfg.enable_staticprop_cull)
                return {tr(L"Requires Static culling",L"Нужно отсечение объектов"),&TurboConfig::enable_staticprop_cull,
                    toggle==&TurboConfig::native_prop_commands?Conflict:Idle};
            if(!cfg.parallel_projection)
                return {tr(L"Requires Parallel projection",L"Нужна параллельная проекция"),nullptr,
                    toggle==&TurboConfig::native_prop_commands?Conflict:Idle};
        }
        if((toggle==&TurboConfig::enable_frame_budget_gc || number==&TurboConfig::luajit_maxmcode_kb ||
            number==&TurboConfig::luajit_maxtrace || number==&TurboConfig::luajit_gc_pause ||
            number==&TurboConfig::luajit_gc_stepmul || number==&TurboConfig::luajit_gc_budget_us) && !cfg.enable_luajit_turbo)
            return {tr(L"Requires LuaJIT tuning",L"Нужна настройка LuaJIT"),&TurboConfig::enable_luajit_turbo,Idle};
        if(number==&TurboConfig::luajit_gc_budget_us && !cfg.enable_frame_budget_gc)
            return {tr(L"Requires Lua garbage collection",L"Нужна сборка мусора Lua"),&TurboConfig::enable_frame_budget_gc,Idle};
        if(toggle==&TurboConfig::enable_smart_shadows && cfg.preset!=TurboPreset::Custom)
            return {tr(L"Requires Custom",L"Нужен свой профиль"),nullptr,Conflict};
        if((toggle==&TurboConfig::server_browser_populated_first || toggle==&TurboConfig::server_browser_prewarm ||
            toggle==&TurboConfig::server_browser_game_route_only || number==&TurboConfig::server_browser_threads) &&
           !cfg.enable_server_browser_turbo)
            return {tr(L"Requires Server browser",L"Нужен поиск серверов"),&TurboConfig::enable_server_browser_turbo,Idle};
        if(number==&TurboConfig::workshop_extract_threads && !cfg.enable_workshop_turbo)
            return {tr(L"Requires Workshop downloads",L"Нужны загрузки Workshop"),&TurboConfig::enable_workshop_turbo,Idle};
        if(number==&TurboConfig::net_speed_mbps && !cfg.show_loading_hud)
            return {tr(L"Requires Loading monitor",L"Нужен индикатор загрузки"),&TurboConfig::show_loading_hud,Idle};
        if(kind==Kind::Volume && !cfg.ui_sounds)
            return {tr(L"Interface sounds are off",L"Звуки интерфейса отключены"),&TurboConfig::ui_sounds,Idle};
        if(kind==Kind::Spike && !cfg.enable_spike_catcher)
            return {tr(L"Stall detection is off",L"Поиск зависаний отключён"),&TurboConfig::enable_spike_catcher,Idle};
        if(toggle==&TurboConfig::frame_profile && !cfg.log_stats)
            return {tr(L"Enable logging to see reports",L"Для вывода отчётов включите запись статистики"),&TurboConfig::log_stats,Conflict};
        if(number==&TurboConfig::threadpool_max_threads && !cfg.enable_threadpool_unlock)
            return {tr(L"Requires CPU worker pool",L"Нужен пул потоков CPU"),&TurboConfig::enable_threadpool_unlock,Idle};
        if(toggle==&TurboConfig::pin_visibility_workers && !cfg.enable_hybrid_affinity)
            return {tr(L"Requires Prefer fast cores",L"Нужен приоритет быстрых ядер"),&TurboConfig::enable_hybrid_affinity,Idle};
        if(toggle==&TurboConfig::trim_material_uploads && !cfg.enable_shader_const_cache)
            return {tr(L"Requires Shader constants",L"Нужен кэш констант шейдеров"),&TurboConfig::enable_shader_const_cache,Idle};
        if((toggle==&TurboConfig::trim_material_uploads || toggle==&TurboConfig::queued_materials) &&
           (!cfg.use_dxvk || !g_stats.dxvk_active.load(std::memory_order_relaxed)))
            return {tr(L"Only used with active DXVK",L"Применяется при работе через DXVK"),&TurboConfig::use_dxvk,Idle};
        if(toggle==&TurboConfig::use_dxvk && cfg.use_dxvk && !g_stats.dxvk_active.load(std::memory_order_relaxed))
            return {tr(L"Currently using Direct3D 9. Check Vulkan support after restarting.",
                       L"Сейчас работает Direct3D 9. После перезапуска проверьте поддержку Vulkan."),nullptr,Idle};
        bool network=number==&TurboConfig::net_rate || number==&TurboConfig::net_splitpacket_maxrate ||
            number==&TurboConfig::net_splitrate || number==&TurboConfig::net_maxroutable;
        if(network && !cfg.enable_network_turbo)
            return {tr(L"Requires Network tuning",L"Нужна настройка сети"),&TurboConfig::enable_network_turbo,Idle};
        if((network || (kind==Kind::Fps && cfg.fps_max!=-2) || toggle==&TurboConfig::disable_3dsky ||
            toggle==&TurboConfig::skip_remote_loadingurl || toggle==&TurboConfig::enable_async_asset_load ||
            toggle==&TurboConfig::enable_network_turbo || toggle==&TurboConfig::queued_materials ||
            toggle==&TurboConfig::skip_fastdl_sounds) && !cfg.enable_cvar_enforcer)
            return {tr(L"Requires Engine variables",L"Нужны переменные движка"),&TurboConfig::enable_cvar_enforcer,Idle};
        return {};
    }
    bool active(const TurboConfig& cfg) const {
        return !(flags&Preference) && enabled(cfg) && issue(cfg).status!=Idle;
    }
    const wchar_t* conflict(const TurboConfig& cfg) const { return issue(cfg).message; }
};

// One row owns its translation, side effects, target and apply policy. Independently
// persisted settings stay independent even when older menu versions paired them.
inline constexpr Entry entries[]={
    {Graphics,Live,{L"State cache",L"Кэш состояний"},
        {L"Skip repeated Direct3D state changes. Disable if a material looks incorrect.",
         L"Пропускает повторы команд Direct3D. Отключите при ошибках отображения материалов."},&TurboConfig::enable_state_cache},
    {Graphics,Live,{L"Shader constants",L"Константы шейдеров"},
        {L"Reuse identical shader parameters. Turn off if shading looks wrong.",
         L"Повторно использует параметры шейдеров. Отключите при ошибках освещения."},&TurboConfig::enable_shader_const_cache},
    {Graphics,Live,{L"Resource cache",L"Кэш ресурсов"},
        {L"Skip duplicate texture and buffer bindings. Disable if textures appear incorrect.",
         L"Пропускает повторную привязку текстур и буферов. Отключите при ошибках текстур."},&TurboConfig::enable_resource_cache},
    {Graphics,Live,{L"DXVK · Vulkan",L"DXVK · Vulkan"},
        {L"Use Vulkan if supported. First-time shader compilation can cause brief stalls.",
         L"Включает Vulkan при поддержке драйвером. Возможны паузы при первой компиляции шейдеров."},&TurboConfig::use_dxvk},
    {Graphics,Live,{L"Borderless window",L"Окно без рамки"},
        {L"Use desktop resolution for easier switching between applications.",
         L"Использует разрешение рабочего стола и упрощает переключение между окнами."},&TurboConfig::enable_borderless_fullscreen},
    {Graphics,Live,{L"Frame rate limit",L"Ограничение FPS"},
        {L"−2 keeps the current cap. −1 lifts only the stock 150 FPS cap. 0 removes the limit and may use more power.",
         L"−2 сохраняет лимит игры. −1 снимает только штатные 150 FPS. 0 снимает лимит и повышает расход энергии."},nullptr,&TurboConfig::fps_max,Kind::Fps},
    {Graphics,Visual,{L"Animation cache",L"Кэш анимаций"},
        {L"Reuse bone poses across frames. Distant animation can look less smooth.",
         L"Повторно использует позы моделей. Дальние анимации могут стать менее плавными."},&TurboConfig::enable_bone_cache},
    {Graphics,Visual|CustomOnly,{L"Half-rate shadows",L"Редкое обновление теней"},
        {L"Refresh dynamic shadows every other frame. Moving shadows may lag behind.",
         L"Обновляет динамические тени через кадр. Тень может отставать от объекта."},&TurboConfig::enable_smart_shadows},
    {Graphics,Visual,{L"Hi-Z occlusion",L"Отсечение по глубине Hi-Z"},
        {L"Skip models behind walls. Disable if geometry disappears unexpectedly.",
         L"Пропускает модели за стенами. Отключите, если геометрия пропадает."},&TurboConfig::enable_hiz_occlusion},
    {Graphics,Visual,{L"Static culling",L"Отсечение объектов"},
        {L"Omit hidden or small static props. Distant details may pop into view.",
         L"Скрывает мелкие или перекрытые объекты карты. Вдали возможны резкие появления деталей."},&TurboConfig::enable_staticprop_cull},
    {Graphics,Visual,{L"Particle culling",L"Отсечение частиц"},
        {L"Skip distant or hidden particles. Some effects may become less visible.",
         L"Пропускает далёкие или скрытые частицы. Некоторые эффекты станут менее заметны."},&TurboConfig::enable_particle_cull},
    {Graphics,Visual,{L"Animation throttling",L"Ограничение анимаций"},
        {L"Reduce distant entity updates. Motion can look uneven.",
         L"Реже обновляет удалённые объекты. Движение может выглядеть прерывистым."},&TurboConfig::enable_interp_throttle},
    {Graphics,Visual,{L"Parallel scene",L"Параллельная сцена"},
        {L"Schedule visibility work across CPU cores. Synchronization may cost more on smaller maps.",
         L"Распределяет расчёт видимости по ядрам. На малых картах синхронизация может стоить дороже."},&TurboConfig::parallel_scene},
    {Graphics,Live,{L"Parallel projection",L"Параллельная проекция"},
        {L"0 disables extra projection work. 1 adapts to cost. 2 prefers parallel work and may slow simple scenes.",
         L"0 отключает параллельную проекцию. 1 сравнивает время расчёта. 2 может замедлить простые сцены."},nullptr, &TurboConfig::parallel_projection,Kind::Projection},
    {Graphics,Visual,{L"Native prop commands",L"Команды объектов карты"},
        {L"Batch drawing commands for static props. Disable if objects appear incorrectly.",
         L"Группирует команды для объектов карты. Отключите при ошибках их отрисовки."},&TurboConfig::native_prop_commands},
    {Graphics,Live,{L"Static prop pipeline",L"Конвейер объектов карты"},
        {L"Overlap preparation and culling for large groups of props. Coordination takes CPU time.",
         L"Совмещает подготовку и отсечение больших групп объектов. Синхронизация занимает время CPU."},&TurboConfig::pipeline_static_props},
    {Graphics,Live,{L"Material queue",L"Очередь материалов"},
        {L"Request a render queue on DXVK with at least four fast cores. May add input latency.",
         L"Включает очередь рендера в DXVK на 4 и более быстрых ядрах. Возможна задержка ввода."},&TurboConfig::queued_materials},
    {Graphics,Live,{L"Partial shader uploads",L"Частичная передача констант"},
        {L"With DXVK, send just the changed range of shader constants. Disable if shading looks wrong.",
         L"С DXVK передаёт изменённый диапазон констант. Отключите при ошибках освещения."},&TurboConfig::trim_material_uploads},
    {Graphics,Visual,{L"60 Hz HUD cache",L"Кэш HUD на 60 Гц"},
        {L"Reuse HUD draws between updates. Fast indicators may feel delayed.",
         L"Использует готовые кадры HUD между обновлениями. Быстрые индикаторы могут запаздывать."},&TurboConfig::enable_hud_rt_cache},
    {Graphics,Visual,{L"Disable 3D sky",L"Отключить 3D-небо"},
        {L"Remove the distant 3D backdrop. The map skyline changes.",
         L"Убирает дальний трёхмерный фон. Меняет вид горизонта карты."},&TurboConfig::disable_3dsky},
    {Graphics,Visual,{L"Skip skybox Lua pass",L"Пропуск Lua в 3D-небе"},
        {L"Skip addon drawing callbacks for the skybox. Custom sky effects can disappear.",
         L"Пропускает отрисовку аддонами внутри 3D-неба. Эффекты аддонов могут исчезнуть."},&TurboConfig::skip_skybox_lua_pass},

    {Engine,Live,{L"Engine variables",L"Переменные движка"},
        {L"Apply CPU, graphics, loading and network commands. Turning off can leave earlier values in place.",
         L"Задаёт команды CPU, графики, загрузки и сети. После отключения часть значений сохраняется."},&TurboConfig::enable_cvar_enforcer},
    {Engine,Live,{L"Small allocation pool",L"Пул мелких выделений памяти"},
        {L"Reserve space for small allocations. Uses additional address space.",
         L"Резервирует область для мелких выделений памяти. Требует дополнительного адресного пространства."},&TurboConfig::enable_slab_allocator},
    {Engine,Live,{L"VGUI cache",L"Кэш VGUI"},
        {L"Cache text sizes. Outside Quality, skip repeated texture uploads. Disable for UI glitches.",
         L"Кэширует размеры текста. Вне «Качества» пропускает повторы загрузки текстур. Возможны искажения."},&TurboConfig::enable_surface_turbo},
    {Engine,Live,{L"File lookup cache",L"Кэш поиска файлов"},
        {L"Remember missing files to reduce disk calls. Newly created files may appear later.",
         L"Запоминает отсутствующие файлы и уменьшает обращения к диску. Новые файлы могут появиться позже."},&TurboConfig::enable_filesystem_cache},
    {Engine,Live,{L"SQLite WAL",L"Журнал SQLite WAL"},
        {L"Use a write-ahead log for game databases. Additional files are created on disk.",
         L"Включает журнал предварительной записи баз игры. На диске появляются дополнительные файлы."},&TurboConfig::enable_sqlite_wal},
    {Engine,Session,{L"Spawn icon queue",L"Очередь иконок"},
        {L"Spread icon creation over frames. Thumbnails can take longer to appear.",
         L"Распределяет создание иконок по кадрам. Миниатюры могут появиться с задержкой."},&TurboConfig::enable_spawnicon_throttle},
    {Engine,Preference,{L"Write statistics to log",L"Статистика в журнале"},
        {L"Write a performance report each interval. FPS stays visible on Overview even without the log.",
         L"Пишет периодические отчёты в журнал. В обзоре FPS виден и без записи."},&TurboConfig::log_stats},
    {Engine,Preference,{L"Report interval",L"Интервал отчётов"},
        {L"Update average FPS and 1% low in seconds. Short intervals make readings more variable.",
         L"Задаёт интервал обновления FPS и 1% худших кадров в секундах. Малые окна дают больший разброс."},nullptr, &TurboConfig::stats_interval_sec,Kind::Number},
    {Engine,Live,{L"Frame profiler",L"Профилировщик кадров"},
        {L"Sample frame stages and Lua timing for diagnostics. Adds measurement overhead.",
         L"Измеряет этапы кадра и время Lua. Сбор данных для диагностики создаёт дополнительную нагрузку."},&TurboConfig::frame_profile},
    {Engine,Live,{L"Stall detection",L"Поиск зависаний"},
        {L"Capture diagnostic samples on long frames. Adds work during stalls.",
         L"Собирает диагностику длинных кадров. Создаёт дополнительную нагрузку во время задержек."},&TurboConfig::enable_spike_catcher},
    {Engine,Live,{L"Stall threshold",L"Порог задержки"},
        {L"Choose the frame duration that triggers sampling. Low thresholds generate more reports.",
         L"Задаёт длительность кадра для сбора диагностики. Низкий порог увеличивает число отчётов."},nullptr,&TurboConfig::spike_threshold_ms,Kind::Spike},

    {Cpu,Live,{L"CPU worker pool",L"Пул потоков CPU"},
        {L"Allow more engine workers. Excess concurrency can increase CPU contention.",
         L"Расширяет пул потоков движка. На загруженном CPU возможна конкуренция за ядра."},&TurboConfig::enable_threadpool_unlock},
    {Cpu,Live,{L"Worker limit",L"Лимит потоков"},
        {L"Auto follows CPU topology. Use 4–16 threads to tune contention with other applications.",
         L"Авто учитывает ядра CPU. Выберите 4–16 потоков с учётом нагрузки других программ."},nullptr, &TurboConfig::threadpool_max_threads,Kind::Auto},
    {Cpu,Live,{L"Prefer fast cores",L"Приоритет быстрых ядер"},
        {L"Assign game and rendering threads to fast cores. This restricts how Windows can move them.",
         L"Назначает потоки игры и рендера быстрым ядрам. Ограничивает выбор ядер для Windows."},&TurboConfig::enable_hybrid_affinity},
    {Cpu,Live,{L"Pin visibility workers",L"Привязка потоков видимости"},
        {L"Restrict visibility workers to selected CPU cores. Busy cores may increase waiting time.",
         L"Закрепляет потоки расчёта видимости за ядрами CPU. На занятых ядрах ожидание может вырасти."},&TurboConfig::pin_visibility_workers},
    {Cpu,Live,{L"Lower Chromium priority",L"Снижать приоритет Chromium"},
        {L"Reduce browser priority while playing. In-game web pages may respond more slowly.",
         L"Снижает приоритет браузера во время игры. Встроенные веб-страницы могут отвечать медленнее."},&TurboConfig::demote_chromium_subprocesses},
    {Cpu,Live,{L"High game priority",L"Высокий приоритет игры"},
        {L"Request high process priority in Windows. Other apps may become less responsive.",
         L"Повышает приоритет процесса игры в Windows. Другие приложения могут отвечать медленнее."},&TurboConfig::high_process_priority},
    {Cpu,Live,{L"High-resolution timer",L"Точный таймер"},
        {L"Request 0.5 ms timer resolution for shorter waits. Can increase power use.",
         L"Запрашивает шаг таймера 0,5 мс для коротких ожиданий. Возможен рост энергопотребления."},&TurboConfig::timer_resolution_05ms},

    {Lua,Live,{L"LuaJIT tuning",L"Настройка LuaJIT"},
        {L"Expand the compiled code budget. Can increase memory use.",
         L"Повышает лимит скомпилированного кода. Может увеличить расход памяти."},&TurboConfig::enable_luajit_turbo},
    {Lua,Live,{L"Machine code limit",L"Лимит машинного кода"},
        {L"Set the LuaJIT code cache in KiB. A larger cache uses more memory and may reduce recompilation.",
         L"Задаёт лимит кода LuaJIT в КиБ. Большой кэш занимает память и сокращает повторную компиляцию."},nullptr, &TurboConfig::luajit_maxmcode_kb,Kind::Number},
    {Lua,Live,{L"JIT trace limit",L"Лимит трасс LuaJIT"},
        {L"Allow more compiled code paths before LuaJIT clears its cache. Higher limits use memory.",
         L"Задаёт число трасс до очистки кэша LuaJIT. Большой лимит увеличивает расход памяти."},nullptr, &TurboConfig::luajit_maxtrace,Kind::Number},
    {Lua,Session,{L"Lua entity cache",L"Кэш объектов Lua"},
        {L"Reuse entity lists within a frame. Changes may appear on the next frame.",
         L"Использует список объектов до конца кадра. Изменения могут появиться кадром позже."},&TurboConfig::enable_lua_ent_cache},
    {Lua,Session,{L"Font reuse",L"Повторное использование шрифтов"},
        {L"Skip repeated font creation. Disable to diagnose addon font issues.",
         L"Пропускает повторное создание шрифтов. Отключите при проблемах со шрифтами аддонов."},&TurboConfig::enable_font_dedup},
    {Lua,Session,{L"Parallel Lua unpacking",L"Параллельная распаковка Lua"},
        {L"Distribute script unpacking across cores. CPU load may spike during connection.",
         L"Распределяет распаковку скриптов по ядрам. На входе может вырасти нагрузка на CPU."},&TurboConfig::enable_parallel_lua_unpack},
    {Lua,Live,{L"Lua garbage collection",L"Сборка мусора Lua"},
        {L"Spread garbage collection across frames. Temporary memory use may grow.",
         L"Распределяет сборку мусора по кадрам. Временный расход памяти может вырасти."},&TurboConfig::enable_frame_budget_gc},
    {Lua,Live,{L"GC frame budget",L"Бюджет сборки на кадр"},
        {L"Target time per frame in microseconds. A low budget may let unused memory accumulate.",
         L"Целевое время на кадр в микросекундах. При малом бюджете может накапливаться мусор."},nullptr, &TurboConfig::luajit_gc_budget_us,Kind::Number},
    {Lua,Live,{L"GC pause",L"Пауза сборщика мусора"},
        {L"Set the memory growth threshold between collections. Higher values delay cleanup and use more RAM.",
         L"Задаёт порог роста памяти между сборками. Большое значение откладывает очистку и расходует ОЗУ."},nullptr, &TurboConfig::luajit_gc_pause,Kind::Number},
    {Lua,Live,{L"GC step multiplier",L"Множитель шага сборки"},
        {L"Raise collection speed relative to allocation. Larger steps can lengthen individual frames.",
         L"Меняет скорость сборки относительно выделения памяти. Большой шаг может удлинить кадр."},nullptr, &TurboConfig::luajit_gc_stepmul,Kind::Number},

    {Loading,Live,{L"FastBoot",L"Быстрый запуск FastBoot"},
        {L"Read common files ahead at startup. May compete with other disk activity.",
         L"Заранее читает файлы при запуске. Может мешать другим операциям с диском."},&TurboConfig::enable_fast_boot},
    {Loading,Live,{L"FastBoot v4",L"FastBoot v4"},
        {L"Prioritize fonts and previously used files during startup. Records a local read history.",
         L"Даёт приоритет шрифтам и ранее открытым файлам при запуске. Сохраняет историю чтения на диске."},&TurboConfig::fastboot_v4},
    {Loading,Live,{L"Background file reads",L"Фоновое чтение файлов"},
        {L"Use overlapped file reads and a 512 MB data cache. Models still load synchronously.",
         L"Совмещает чтение файлов с работой игры. Кэш данных до 512 МБ, модели загружаются синхронно."},&TurboConfig::enable_async_asset_load},
    {Loading,Visual,{L"Skip local addons",L"Пропуск локальных аддонов"},
        {L"Skip local Workshop content at launch. Subscribed addons may be missing in single player.",
         L"Пропускает локальный Workshop при запуске. В одиночной игре подписки могут быть недоступны."},&TurboConfig::enable_skip_startup_workshop},
    {Loading,Preference,{L"Startup profiler",L"Профилировщик запуска"},
        {L"Collect startup samples to diagnose slow launches. Sampling adds some CPU work.",
         L"Собирает данные для поиска причин медленного запуска. Немного увеличивает нагрузку на CPU."},&TurboConfig::boot_profiler},
    {Loading,Live,{L"Loading monitor",L"Индикатор загрузки"},
        {L"Show download and extraction progress. Adds an overlay while connecting.",
         L"Показывает загрузку и распаковку поверх игрового экрана при подключении."},&TurboConfig::show_loading_hud},
    {Loading,Session,{L"FastJoin",L"Быстрый вход FastJoin"},
        {L"Prepare Lua and assets during connection. May increase CPU and disk use.",
         L"Готовит Lua и ресурсы при подключении. Может сильнее загрузить CPU и диск."},&TurboConfig::enable_fast_join},
    {Loading,Session,{L"FastJoin Hyper",L"Ускоренный режим FastJoin Hyper"},
        {L"Allow bursts of Workshop work and uncapped menu FPS. May increase power use.",
         L"Усиливает загрузку из Workshop и снимает лимит FPS меню. Может увеличить расход энергии."},nullptr,&TurboConfig::fastjoin_mode,Kind::Hyper},
    {Loading,Session,{L"Fast disconnect",L"Быстрое отключение"},
        {L"Reduce cache cleanup when leaving a server. More data may remain in memory.",
         L"Сокращает очистку кэша при выходе с сервера. В памяти может остаться больше данных."},&TurboConfig::enable_fast_disconnect},
    {Loading,Session,{L"Remember join files",L"Запоминать файлы сервера"},
        {L"Reuse a file history for repeat joins. Stores local metadata.",
         L"Использует историю файлов при повторном входе. Сохраняет локальные метаданные."},&TurboConfig::remember_join_files},
    {Loading,Session,{L"Asset prefetch",L"Упреждающее чтение ресурсов"},
        {L"Warm recently used content after spawning. Uses disk bandwidth.",
         L"Прогревает ресурсы после появления на карте. Задействует диск."},&TurboConfig::enable_postspawn_prewarm},
    {Loading,Session,{L"Model prefetch",L"Предзагрузка моделей"},
        {L"Prepare models during idle time to reduce first-use pauses. Requires memory.",
         L"Готовит модели в простое для сокращения пауз при первом показе. Требует памяти."},&TurboConfig::enable_model_prewarm},

    {Network,Live,{L"Workshop downloads",L"Загрузки Workshop"},
        {L"Download Workshop items in parallel. Uses more network bandwidth.",
         L"Скачивает аддоны Workshop параллельно. Увеличивает нагрузку на канал связи."},&TurboConfig::enable_workshop_turbo},
    {Network,Live,{L"Workshop extraction threads",L"Потоки распаковки Workshop"},
        {L"Auto chooses a worker count. Using 2–12 threads can speed extraction but compete for disk access.",
         L"Авто подбирает число потоков. От 2 до 12 потоков могут ускорить распаковку и нагрузить диск."},nullptr, &TurboConfig::workshop_extract_threads,Kind::Auto},
    {Network,Session,{L"Parallel FastDL",L"Параллельный FastDL"},
        {L"Request multiple server files at once. Limited by the download host.",
         L"Запрашивает несколько файлов сервера сразу. Скорость зависит от хостинга."},&TurboConfig::enable_fastdl_parallel},
    {Network,Session,{L"Async Lua cache",L"Фоновая запись кэша Lua"},
        {L"Write Lua files on a worker. Queued writes use memory.",
         L"Записывает файлы Lua в фоне. Очередь занимает память."},&TurboConfig::enable_async_lua_cache},
    {Network,Session|Visual,{L"Skip server loading page",L"Пропуск страницы загрузки"},
        {L"Skip the server web page while joining. You may miss rules or announcements.",
         L"Не загружает веб-страницу сервера при входе. Можно пропустить правила или объявления."},&TurboConfig::skip_remote_loadingurl},
    {Network,Session|Visual,{L"Skip FastDL sounds",L"Пропуск звуков FastDL"},
        {L"Do not download optional server sounds. Some sounds may be missing.",
         L"Пропускает скачивание звуков сервера. Часть звуков может отсутствовать."},&TurboConfig::skip_fastdl_sounds},
    {Network,Live,{L"Server browser",L"Поиск серверов"},
        {L"Refresh the server list in parallel. Increases traffic while browsing.",
         L"Параллельно обновляет список серверов. Во время поиска растёт трафик."},&TurboConfig::enable_server_browser_turbo},
    {Network,Session,{L"Server query threads",L"Потоки поиска серверов"},
        {L"Set simultaneous server query workers. Auto adapts to the CPU. More threads increase traffic bursts.",
         L"Задаёт число потоков поиска. Авто учитывает CPU. Больше потоков повышают пиковый трафик."},nullptr, &TurboConfig::server_browser_threads,Kind::Auto},
    {Network,Live,{L"Populated servers first",L"Сначала серверы с игроками"},
        {L"Prioritize servers with players. Empty servers may arrive later.",
         L"Даёт приоритет серверам с игроками. Пустые серверы могут появиться позже."},&TurboConfig::server_browser_populated_first},
    {Network,Session,{L"Refresh servers at startup",L"Поиск серверов при запуске"},
        {L"Update known servers before opening the list. Sends queries in the background at startup.",
         L"Обновляет известные серверы до открытия списка. Отправляет фоновые запросы при запуске."},&TurboConfig::server_browser_prewarm},
    {Network,Preference,{L"Use game route only",L"Только маршрут игры"},
        {L"Use the game process for server queries. Turning off allows a helper and alternate network routes.",
         L"Ищет серверы из процесса игры. При отключении доступны внешняя утилита и другие сетевые маршруты."},&TurboConfig::server_browser_game_route_only},
    {Network,Preference,{L"Speed gauge scale",L"Шкала скорости"},
        {L"Set the loading monitor scale in Mbps. Auto adapts to measured traffic. Download speed is unchanged.",
         L"Задаёт шкалу индикатора в Мбит/с. Авто учитывает трафик. На скорость загрузки не влияет."},nullptr, &TurboConfig::net_speed_mbps,Kind::Auto},
    {Network,Live,{L"Network tuning",L"Настройка сети"},
        {L"Set packet and rate limits for Lua downloads. Existing limits can remain after switching off.",
         L"Задаёт лимиты пакетов и скорости для загрузки Lua. При отключении прежние лимиты могут остаться."},&TurboConfig::enable_network_turbo},
    {Network,Live,{L"Receive rate",L"Скорость приёма"},
        {L"Request a receive limit in bytes per second. Excess traffic can increase latency on a slow link.",
         L"Лимит приёма в байтах в секунду. На слабом канале возможен рост задержки."},nullptr, &TurboConfig::net_rate,Kind::Number},
    {Network,Live,{L"Split packet rate",L"Скорость передачи фрагментов"},
        {L"Limit split packet traffic in bytes per second. Low values may slow Lua transfers.",
         L"Лимит передачи фрагментов в байтах в секунду. Малое значение может замедлить загрузку Lua."},nullptr, &TurboConfig::net_splitpacket_maxrate,Kind::Number},
    {Network,Live,{L"Fragments per frame",L"Фрагменты за кадр"},
        {L"Set the number of fragments to send per frame. High values may cause traffic spikes.",
         L"Задаёт число фрагментов для отправки за кадр. Возможны краткие всплески трафика."},nullptr, &TurboConfig::net_splitrate,Kind::Number},
    {Network,Live,{L"Maximum packet size",L"Лимит размера пакета"},
        {L"Set the packet size in bytes. Oversized packets can fragment on some connections.",
         L"Задаёт размер пакета в байтах. Туннели могут разбивать крупные пакеты на части."},nullptr, &TurboConfig::net_maxroutable,Kind::Number},

    {Preferences,Preference,{L"Language",L"Язык"},
        {L"Switch the menu and Turbo interface between English and Russian.",
         L"Переключает меню и интерфейс Turbo между русским и английским."},&TurboConfig::ui_russian,nullptr,Kind::Language},
    {Preferences,Preference,{L"Interface sounds",L"Звуки интерфейса"},
        {L"Play short sounds for menu actions. In-game audio is unchanged.",
         L"Короткие звуки при работе с меню. Громкость игры не меняется."},&TurboConfig::ui_sounds},
    {Preferences,Preference,{L"Volume",L"Громкость"},
        {L"Adjust the menu sound volume. Zero mutes all menu sounds.",
         L"Регулирует громкость звуков меню. При нуле меню работает без звука."},nullptr,&TurboConfig::ui_volume,Kind::Volume},
    {Preferences,Preference,{L"Export settings",L"Экспорт настроек"},
        {L"Save a copy to gmod_turbo.profile.ini next to d3d9.dll. Replaces the previous export.",
         L"Сохраняет копию в gmod_turbo.profile.ini рядом с d3d9.dll. Заменяет прошлый экспорт."},nullptr,nullptr,Kind::Export},
    {Preferences,Preference,{L"Import settings",L"Импорт настроек"},
        {L"Load gmod_turbo.profile.ini from the d3d9.dll folder. Replaces current settings.",
         L"Загружает gmod_turbo.profile.ini из папки d3d9.dll. Заменяет текущие настройки."},nullptr,nullptr,Kind::Import},
    {Preferences,Preference,{L"Restore defaults",L"Вернуть настройки по умолчанию"},
        {L"Replace the current configuration with the Turbo defaults.",
         L"Заменяет текущую конфигурацию стандартными настройками Turbo."},nullptr,nullptr,Kind::Reset},
    {Preferences,Preference,{L"Turbo console",L"Консоль Turbo"},
        {L"Use the Turbo console for commands and message filtering.",
         L"Использует консоль Turbo для команд и фильтрации сообщений."},&TurboConfig::modernConsole},
    {Preferences,Live,{L"Suppress duplicates",L"Фильтр повторов"},
        {L"Suppress repeated console messages. Errors are always shown.",
         L"Пропускает повторные сообщения консоли. Ошибки выводятся всегда."},&TurboConfig::enable_console_dedup},
    {Preferences,Preference,{L"Startup message",L"Сообщение при запуске"},
        {L"Show a startup summary in the console after 30 frames. Disabling it also skips the startup reading.",
         L"Выводит сводку в консоль через 30 кадров. При отключении время запуска не записывается."},&TurboConfig::print_console_banner},
    {Preferences,Preference,{L"F11 shortcuts",L"Горячие клавиши F11"},
        {L"Turning off blocks F11. To restore it, set EnableHotkeys=1 in gmod_turbo.ini and restart.",
         L"Без F11 меню недоступно. Для возврата укажите EnableHotkeys=1 в gmod_turbo.ini и перезапустите игру."},&TurboConfig::enable_hotkeys, nullptr,Kind::Hotkeys},
};
inline constexpr int entryCount=int(std::size(entries));
} // namespace ui
