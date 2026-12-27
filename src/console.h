#pragma once
#include <windows.h>
#include <string>

namespace console {
using Complete = std::string(*)(void*, const char*);
void attach(HWND game);
void cycle(void* lua, bool client, Complete complete);
}
