#include "windhawk_utils.h"

// Reuse the proven taskbar hook logic directly without Windhawk runtime.
#include "../../mod/taskbar-label-picker.wh.cpp"

namespace {

HMODULE g_selfModule = nullptr;
HANDLE g_lifecycleThread = nullptr;
PVOID g_vehHandle = nullptr;
std::atomic<bool> g_fatalLogged{false};

LONG CALLBACK FatalCrashLogger(PEXCEPTION_POINTERS info) {
    if (!info || !info->ExceptionRecord) return EXCEPTION_CONTINUE_SEARCH;
    DWORD code = info->ExceptionRecord->ExceptionCode;
    // Only log real fatal access/guard/stack faults, ignore benign C++/WinRT/RPC exceptions.
    if (code != EXCEPTION_ACCESS_VIOLATION && code != EXCEPTION_STACK_OVERFLOW &&
        code != EXCEPTION_ILLEGAL_INSTRUCTION && code != 0xC0000409) {
        return EXCEPTION_CONTINUE_SEARCH;
    }
    if (!g_fatalLogged.exchange(true)) {
        void* addr = info->ExceptionRecord->ExceptionAddress;
        HMODULE mod = nullptr;
        wchar_t modName[MAX_PATH] = L"<unknown>";
        uintptr_t rva = 0;
        if (GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                               static_cast<LPCWSTR>(addr), &mod) && mod) {
            GetModuleFileNameW(mod, modName, MAX_PATH);
            rva = reinterpret_cast<uintptr_t>(addr) - reinterpret_cast<uintptr_t>(mod);
        }
        Wh_Log(L"FATAL: code=0x%08X addr=%p mod=%s+0x%zX", code, addr, modName, rva);
    }
    return EXCEPTION_CONTINUE_SEARCH;
}

DWORD WINAPI LifecycleThread(LPVOID) {
    g_vehHandle = AddVectoredExceptionHandler(0, FatalCrashLogger);
    MiniHook::Initialize();
    if (!Wh_ModInit()) {
        Wh_Log(L"Wh_ModInit failed");
        MiniHook::Uninitialize();
        if (g_vehHandle) { RemoveVectoredExceptionHandler(g_vehHandle); g_vehHandle = nullptr; }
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
    if (g_vehHandle) { RemoveVectoredExceptionHandler(g_vehHandle); g_vehHandle = nullptr; }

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
