#pragma once
#include "ui_text.h"

namespace console::detail {
using ui::Label;
using ui::tr;
enum Action {
    ShowAll, ShowErrors, ShowWarnings, ShowLua, Copy, Clear, Run, ShowTurbo,
    Group, Save, Older, Newer, Live, ActionCount
};
constexpr Label labels[]={
    {L"All",L"Все"}, {L"Errors",L"Ошибки"}, {L"Warnings",L"Предупреждения"},
    {L"Lua",nullptr}, {L"Copy",L"Копировать"}, {L"Clear",L"Очистить"},
    {L"Run",L"Выполнить"}, {L"Turbo",nullptr}, {L"Group",L"Повторы"},
    {L"Save log",L"Экспорт"}, {L"‹",nullptr}, {L"›",nullptr}, {L"Latest",L"В конец"}
};
constexpr Label hints[]={
    {L"Ctrl+1    All messages matching the search",L"Ctrl+1    Все сообщения с учётом поиска"},
    {L"Ctrl+2    Errors and failed commands",L"Ctrl+2    Ошибки и неудачные команды"},
    {L"Ctrl+3    Warnings and missing resources",L"Ctrl+3    Предупреждения и недостающие ресурсы"},
    {L"Ctrl+4    Lua messages, including errors",L"Ctrl+4    Сообщения Lua, включая ошибки"},
    {L"Copy the selection or every matching message",L"Скопировать выделение или все найденные сообщения"},
    {L"Ctrl+L    Clear the console and search",L"Ctrl+L    Очистить консоль и сбросить поиск"},
    {L"Enter    Run command",L"Enter    Выполнить команду"},
    {L"Ctrl+5    Turbo diagnostics and entered commands",L"Ctrl+5    Диагностика Turbo и введённые команды"},
    {L"Ctrl+G    Group consecutive identical messages",L"Ctrl+G    Свернуть соседние одинаковые сообщения"},
    {L"Ctrl+S    Save the full retained log next to the Turbo DLL",L"Ctrl+S    Сохранить весь доступный журнал рядом с DLL Turbo"},
    {L"Ctrl+PgUp    Previous page",L"Ctrl+PgUp    Предыдущая страница"},
    {L"Ctrl+PgDn    Next page",L"Ctrl+PgDn    Следующая страница"},
    {L"Ctrl+End    Follow new messages",L"Ctrl+End    Следить за новыми сообщениями"}
};
static_assert(std::size(labels)==ActionCount && std::size(hints)==ActionCount);
struct LocalCommand {
    const wchar_t* name;
    Label help;
};
constexpr LocalCommand localCommands[]={
    {L"/help", {L"Show keyboard shortcuts",L"Показать сочетания клавиш"}},
    {L"/status", {L"Show renderer, Lua, cache and Workshop statistics",L"Показать статистику рендера, Lua, кеша и Workshop"}},
    {L"/save", {L"Export the full log as UTF-8",L"Сохранить полный журнал в UTF-8"}}
};
} // namespace console::detail
