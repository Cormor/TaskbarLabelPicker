#pragma once
#include <windows.h>

namespace MiniHook {

bool Initialize();
void Uninitialize();
bool CreateHook(void* target, void* detour, void** original);
bool EnableAllHooks();
bool DisableAllHooks();

}  // namespace MiniHook
