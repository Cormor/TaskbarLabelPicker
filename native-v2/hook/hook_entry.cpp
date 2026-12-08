#include "windhawk_utils.h"

// Reuse the proven taskbar hook logic directly without Windhawk runtime.
#include "../../mod/taskbar-label-picker.wh.cpp"

namespace {

HMODULE g_selfModule = nullptr;
HANDLE g_lifecycleThread = nullptr;

DWORD WINAPI LifecycleThread(LPVOID) {
    MiniHook::Initialize();
    if (!Wh_ModInit()) {
        Wh_Log(L"Wh_ModInit failed");
        MiniHook::Uninitialize();
        FreeLibraryAndExitThread(g_selfModule, 1);
        return 1;
    }
    Wh_ApplyHookOperations();
    Wh_ModAfterInit();

    wchar_t eventName[128]{};
    swprintf_s(eventName, L"Local\\Lixing.TaskbarLabelPicker.Unload.%lu", GetCurrentProcessId());
    HANDLE unloadEvent = CreateEventW(nullptr, FALSE, FALSE, eventName);
    if (unloadEvent) {
        // Clear any stale signal left over from a prior version unloading in the same explorer PID.
        ResetEvent(unloadEvent);
        WaitForSingleObject(unloadEvent, INFINITE);
        CloseHandle(unloadEvent);
    }

    Wh_ModBeforeUninit();
    MiniHook::DisableAllHooks();
    Wh_ModUninit();
    MiniHook::Uninitialize();

    FreeLibraryAndExitThread(g_selfModule, 0);
    return 0;
}

}  // namespace

BOOL APIENTRY DllMain(HMODULE hModule, DWORD ul_reason_for_call, LPVOID /*lpReserved*/) {
    if (ul_reason_for_call == DLL_PROCESS_ATTACH) {
        g_selfModule = hModule;
        DisableThreadLibraryCalls(hModule);
        g_lifecycleThread = CreateThread(nullptr, 0, LifecycleThread, nullptr, 0, nullptr);
        if (g_lifecycleThread) {
            CloseHandle(g_lifecycleThread);
            g_lifecycleThread = nullptr;
        }
    }
    return TRUE;
}
