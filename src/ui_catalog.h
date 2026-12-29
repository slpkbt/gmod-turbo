#pragma once
#include "ui_text.h"
#include "ui_canvas.h"
#include <iterator>

namespace ui {

enum Page { Overview, Profiles, Graphics, Engine, Loading, Network, Preferences, PageCount, Search=PageCount, Active };
struct Place { Icon glyph; Label name; };
inline constexpr Place pages[]={
    {Icon::Home,{L"Overview",L"Обзор"}},
    {Icon::Layers,{L"Profiles",L"Профили"}},
    {Icon::Screen,{L"Graphics",L"Графика"}},
    {Icon::Chip,{L"Engine",L"Движок"}},
    {Icon::Rocket,{L"Loading",L"Загрузка"}},
    {Icon::Network,{L"Network",L"Сеть"}},
    {Icon::Tune,{L"Preferences",L"Настройки"}},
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
        {L"Simplify shadows and model decals. Keep water and facial animation.",
         L"Упрощает тени и декали моделей. Сохраняет воду и мимику."},Icon::Tune},
    {TurboPreset::MaxFPS,{L"Performance",L"Производительность"},
        {L"Reduce shadows, facial detail and water reflections for more FPS.",
         L"Упрощает тени, мимику и отражения на воде ради частоты кадров."},Icon::Bolt},
    {TurboPreset::Custom,{L"Custom",L"Свой профиль"},
        {L"Choose individual settings, including changes to visual quality.",
         L"Ручная настройка, в том числе с изменением качества графики."},Icon::Layers},
    {TurboPreset::Extreme,{L"Extreme (legacy)",L"Extreme (архив)"},
        {L"Aggressive visual reductions from an older configuration.",
         L"Значительное упрощение графики из старой конфигурации."},Icon::Clock}
};
inline const Profile& profile(TurboPreset preset) {
    for(auto& entry:profiles) if(entry.preset==preset) return entry;
    return profiles[0];
}

enum class Kind { Toggle, Volume, Language, Hyper, Fps, Spike, Export, Import, Reset };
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
    struct Meta {const wchar_t* key; Timing timing;};
    constexpr Meta meta() const {
#define UI_WIDE(x) L##x
#define BOOL_FIELD(section,key,member,mode) if(toggle==&TurboConfig::member)return {UI_WIDE(#key),mode};
#define INT_FIELD(section,key,member,mode,lo,hi) if(number==&TurboConfig::member)return {UI_WIDE(#key),mode};
#include "settings.def"
#undef INT_FIELD
#undef BOOL_FIELD
#undef UI_WIDE
        return {L"",Live};
    }
    bool enabled(const TurboConfig& cfg) const {
        return toggle ? cfg.*toggle : kind==Kind::Hyper && cfg.fastjoin_mode>=1;
    }
    bool active(const TurboConfig& cfg) const {
        return !(flags&Preference) && enabled(cfg);
    }
    bool customRequired(const TurboConfig& cfg) const {
        if (enabled(cfg)) return false;
        return ((flags&Visual) && cfg.preset==TurboPreset::Quality) ||
               ((flags&CustomOnly) && cfg.preset!=TurboPreset::Custom);
    }
    const wchar_t* conflict(const TurboConfig& cfg) const {
        if(kind==Kind::Hyper && !cfg.enable_fast_join)
            return tr(L"Requires FastJoin",L"Нужен FastJoin");
        if(toggle==&TurboConfig::native_prop_commands && (!cfg.enable_staticprop_cull || !cfg.parallel_scene))
            return tr(L"Requires static culling and parallel scene",L"Нужны отсечение объектов и параллельная сцена");
        if(toggle==&TurboConfig::enable_frame_budget_gc && !cfg.enable_luajit_turbo)
            return tr(L"Requires LuaJIT tuning",L"Нужна настройка LuaJIT");
        if(toggle==&TurboConfig::enable_smart_shadows && cfg.preset!=TurboPreset::Custom)
            return tr(L"Requires Custom",L"Нужен свой профиль");
        if(toggle==&TurboConfig::server_browser_populated_first && !cfg.enable_server_browser_turbo)
            return tr(L"Requires server browser",L"Нужен поиск серверов");
        if(toggle==&TurboConfig::enable_fast_disconnect && !cfg.enable_fast_join)
            return tr(L"FastJoin required for all effects",L"Часть функций требует FastJoin");
        if(kind==Kind::Volume && !cfg.ui_sounds)
            return tr(L"Interface sounds are off",L"Звуки меню отключены");
        if(kind==Kind::Spike && !cfg.enable_spike_catcher)
            return tr(L"Stall detection is off",L"Поиск зависаний отключён");
        if((kind==Kind::Fps || toggle==&TurboConfig::disable_3dsky || toggle==&TurboConfig::skip_remote_loadingurl ||
            toggle==&TurboConfig::skip_fastdl_sounds) && !cfg.enable_cvar_enforcer)
            return tr(L"Requires engine variables",L"Нужна настройка переменных движка");
        return nullptr;
    }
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
        {L"Auto lifts the stock 150 FPS cap. Unlimited may increase power use. Game leaves the current cap intact.",
         L"Авто снимает штатный лимит 150 FPS. Без лимита выше расход энергии. «Игра» оставляет текущий лимит."},nullptr,&TurboConfig::fps_max,Kind::Fps},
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
    {Graphics,Visual|Session,{L"60 Hz HUD cache",L"Кэш HUD на 60 Гц"},
        {L"Reuse HUD draws between updates. Fast indicators may feel delayed.",
         L"Использует готовые кадры HUD между обновлениями. Быстрые индикаторы могут запаздывать."},&TurboConfig::enable_hud_rt_cache},
    {Graphics,Visual,{L"Disable 3D sky",L"Отключить 3D-небо"},
        {L"Remove the distant 3D backdrop. The map skyline changes.",
         L"Убирает дальний трёхмерный фон. Меняет вид горизонта карты."},&TurboConfig::disable_3dsky},
    {Graphics,Session|Visual,{L"Skip skybox Lua pass",L"Пропуск Lua в 3D-небе"},
        {L"Skip addon drawing callbacks for the skybox. Custom sky effects can disappear.",
         L"Пропускает отрисовку аддонами внутри 3D-неба. Эффекты аддонов могут исчезнуть."},&TurboConfig::skip_skybox_lua_pass},
    {Graphics,Visual,{L"Parallel scene",L"Параллельная сцена"},
        {L"Schedule visibility work across CPU cores. Synchronization may cost more on smaller maps.",
         L"Распределяет расчёт видимости по ядрам. На малых картах синхронизация может стоить дороже."},&TurboConfig::parallel_scene},
    {Graphics,Visual,{L"Native prop commands",L"Команды объектов карты"},
        {L"Batch drawing commands for static props. Disable if objects appear incorrectly.",
         L"Группирует команды для объектов карты. Отключите при ошибках их отрисовки."},&TurboConfig::native_prop_commands},

    {Engine,Live,{L"CPU worker pool",L"Пул потоков CPU"},
        {L"Allow more engine workers. Excess concurrency can increase CPU contention.",
         L"Расширяет пул потоков движка. На загруженном CPU возможна конкуренция за ядра."},&TurboConfig::enable_threadpool_unlock},
    {Engine,Live,{L"Small allocation pool",L"Пул мелких выделений памяти"},
        {L"Reserve space for small allocations. Uses additional address space.",
         L"Резервирует область для мелких выделений памяти. Требует дополнительного адресного пространства."},&TurboConfig::enable_slab_allocator},
    {Engine,Live,{L"VGUI cache",L"Кэш VGUI"},
        {L"Cache font metrics and skip repeated texture uploads. Disable if game UI looks incorrect.",
         L"Кэширует размеры текста и пропускает повторы загрузки текстур. Отключите при ошибках интерфейса."},&TurboConfig::enable_surface_turbo},
    {Engine,Live,{L"File lookup cache",L"Кэш поиска файлов"},
        {L"Remember missing files to reduce disk calls. Newly created files may appear later.",
         L"Запоминает отсутствующие файлы и уменьшает обращения к диску. Новые файлы могут появиться позже."},&TurboConfig::enable_filesystem_cache},
    {Engine,Session,{L"Lua entity cache",L"Кэш объектов Lua"},
        {L"Reuse entity lists within a frame. Changes may appear on the next frame.",
         L"Использует список объектов до конца кадра. Изменения могут появиться кадром позже."},&TurboConfig::enable_lua_ent_cache},
    {Engine,Live,{L"SQLite WAL",L"Журнал SQLite WAL"},
        {L"Use a write-ahead log for game databases. Additional files are created on disk.",
         L"Включает журнал предварительной записи баз игры. На диске появляются дополнительные файлы."},&TurboConfig::enable_sqlite_wal},
    {Engine,Session,{L"Spawn icon queue",L"Очередь иконок"},
        {L"Spread icon creation over frames. Thumbnails can take longer to appear.",
         L"Распределяет создание иконок по кадрам. Миниатюры могут появиться с задержкой."},&TurboConfig::enable_spawnicon_throttle},
    {Engine,Session,{L"Font reuse",L"Повторное использование шрифтов"},
        {L"Skip repeated font creation. Disable to diagnose addon font issues.",
         L"Пропускает повторное создание шрифтов. Отключите при проблемах со шрифтами аддонов."},&TurboConfig::enable_font_dedup},
    {Engine,Live,{L"LuaJIT tuning",L"Настройка LuaJIT"},
        {L"Expand the compiled code budget. Can increase memory use.",
         L"Повышает лимит скомпилированного кода. Может увеличить расход памяти."},&TurboConfig::enable_luajit_turbo},
    {Engine,Live,{L"Lua garbage collection",L"Сборка мусора Lua"},
        {L"Spread garbage collection across frames. Temporary memory use may grow.",
         L"Распределяет сборку мусора по кадрам. Временный расход памяти может вырасти."},&TurboConfig::enable_frame_budget_gc},
    {Engine,Live,{L"Stall detection",L"Поиск зависаний"},
        {L"Capture diagnostic samples on long frames. Adds work during stalls.",
         L"Собирает диагностику длинных кадров. Создаёт дополнительную нагрузку во время задержек."},&TurboConfig::enable_spike_catcher},
    {Engine,Live,{L"Stall threshold",L"Порог задержки"},
        {L"Choose the frame duration that triggers sampling. Low thresholds generate more reports.",
         L"Задаёт длительность кадра для сбора диагностики. Низкий порог увеличивает число отчётов."},nullptr,&TurboConfig::spike_threshold_ms,Kind::Spike},

    {Loading,Live,{L"FastBoot",L"Быстрый запуск FastBoot"},
        {L"Read common files ahead at startup. May compete with other disk activity.",
         L"Заранее читает файлы при запуске. Может мешать другим операциям с диском."},&TurboConfig::enable_fast_boot},
    {Loading,Visual,{L"Skip local addons",L"Пропуск локальных аддонов"},
        {L"Skip local Workshop content at launch. Subscribed addons may be missing in single player.",
         L"Пропускает локальный Workshop при запуске. В одиночной игре подписки могут быть недоступны."},&TurboConfig::enable_skip_startup_workshop},
    {Loading,Session,{L"FastJoin",L"Быстрый вход FastJoin"},
        {L"Prepare Lua and assets during connection. May increase CPU and disk use.",
         L"Готовит Lua и ресурсы при подключении. Может сильнее загрузить CPU и диск."},&TurboConfig::enable_fast_join},
    {Loading,Session,{L"FastJoin Hyper",L"Ускоренный режим FastJoin Hyper"},
        {L"Allow bursts of Workshop work and uncapped menu FPS. May increase power use.",
         L"Усиливает загрузку из Workshop и снимает лимит FPS меню. Может увеличить расход энергии."},nullptr,&TurboConfig::fastjoin_mode,Kind::Hyper},
    {Loading,Session,{L"Fast disconnect",L"Быстрое отключение"},
        {L"Reduce cache cleanup when leaving a server. More data may remain in memory.",
         L"Сокращает очистку кэша при выходе с сервера. В памяти может остаться больше данных."},&TurboConfig::enable_fast_disconnect},
    {Loading,Live,{L"Loading monitor",L"Индикатор загрузки"},
        {L"Show download and extraction progress. Adds an overlay while connecting.",
         L"Показывает загрузку и распаковку поверх игрового экрана при подключении."},&TurboConfig::show_loading_hud},
    {Loading,Session,{L"Asset prefetch",L"Упреждающее чтение ресурсов"},
        {L"Warm recently used content after spawning. Uses disk bandwidth.",
         L"Прогревает ресурсы после появления на карте. Задействует диск."},&TurboConfig::enable_postspawn_prewarm},
    {Loading,Session,{L"Remember join files",L"Запоминать файлы сервера"},
        {L"Reuse a file history for repeat joins. Stores local metadata.",
         L"Использует историю файлов при повторном входе. Сохраняет локальные метаданные."},&TurboConfig::remember_join_files},
    {Loading,Session,{L"Model prefetch",L"Предзагрузка моделей"},
        {L"Prepare models during idle time to reduce first-use pauses. Requires memory.",
         L"Готовит модели в простое для сокращения пауз при первом показе. Требует памяти."},&TurboConfig::enable_model_prewarm},
    {Loading,Session,{L"Parallel Lua unpacking",L"Параллельная распаковка Lua"},
        {L"Distribute script unpacking across cores. CPU load may spike during connection.",
         L"Распределяет распаковку скриптов по ядрам. На входе может вырасти нагрузка на CPU."},&TurboConfig::enable_parallel_lua_unpack},

    {Network,Live,{L"Workshop downloads",L"Загрузки Workshop"},
        {L"Download Workshop items in parallel. Uses more network bandwidth.",
         L"Скачивает аддоны Workshop параллельно. Увеличивает нагрузку на канал связи."},&TurboConfig::enable_workshop_turbo},
    {Network,Session,{L"Parallel FastDL",L"Параллельный FastDL"},
        {L"Request multiple server files at once. Limited by the download host.",
         L"Запрашивает несколько файлов сервера сразу. Скорость зависит от хостинга."},&TurboConfig::enable_fastdl_parallel},
    {Network,Session,{L"Async Lua cache",L"Фоновая запись кэша Lua"},
        {L"Write Lua files on a worker. Queued writes use memory.",
         L"Записывает файлы Lua в фоне. Очередь занимает память."},&TurboConfig::enable_async_lua_cache},
    {Network,Live,{L"Server browser",L"Поиск серверов"},
        {L"Refresh the server list in parallel. Increases traffic while browsing.",
         L"Параллельно обновляет список серверов. Во время поиска растёт трафик."},&TurboConfig::enable_server_browser_turbo},
    {Network,Session,{L"Populated servers first",L"Сначала серверы с игроками"},
        {L"Prioritize servers with players. Empty servers may arrive later.",
         L"Даёт приоритет серверам с игроками. Пустые серверы могут появиться позже."},&TurboConfig::server_browser_populated_first},
    {Network,Session|Visual,{L"Skip server loading page",L"Пропуск страницы загрузки"},
        {L"Skip the server web page while joining. You may miss rules or announcements.",
         L"Не загружает веб-страницу сервера при входе. Можно пропустить правила или объявления."},&TurboConfig::skip_remote_loadingurl},
    {Network,Session|Visual,{L"Skip FastDL sounds",L"Пропуск звуков FastDL"},
        {L"Do not download optional server sounds. Some sounds may be missing.",
         L"Пропускает скачивание звуков сервера. Часть звуков может отсутствовать."},&TurboConfig::skip_fastdl_sounds},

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
    {Preferences,Live,{L"Turbo console",L"Консоль Turbo"},
        {L"Use the Turbo console for commands and message filtering.",
         L"Использует консоль Turbo для команд и фильтрации сообщений."},&TurboConfig::modernConsole},
    {Preferences,Live,{L"Group duplicate messages",L"Объединение повторов"},
        {L"Reduce repeated console output. Individual duplicate lines may be grouped.",
         L"Сокращает повторный вывод в консоли. Одинаковые строки могут группироваться."},&TurboConfig::enable_console_dedup},
};
inline constexpr int entryCount=int(std::size(entries));
} // namespace ui
