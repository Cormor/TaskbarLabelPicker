#pragma once
#include <windows.h>

#include <initializer_list>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

#include "minhook_x64.h"
#include "symbol_resolver.h"

inline void Wh_Log(const wchar_t* fmt, ...) {
    static std::mutex s_logMutex;
    std::lock_guard<std::mutex> lk(s_logMutex);
    wchar_t dir[MAX_PATH]{};
    if (GetEnvironmentVariableW(L"LOCALAPPDATA", dir, MAX_PATH)) {
        std::wstring logPath = std::wstring(dir) + L"\\Lixing\\TaskbarLabelPicker\\runtime\\hook.log";
        // Rotate log once it exceeds 512 KiB to keep disk usage bounded.
        WIN32_FILE_ATTRIBUTE_DATA fad{};
        if (GetFileAttributesExW(logPath.c_str(), GetFileExInfoStandard, &fad)) {
            ULONGLONG fsize = (static_cast<ULONGLONG>(fad.nFileSizeHigh) << 32) | fad.nFileSizeLow;
            if (fsize > 512ULL * 1024ULL) {
                std::wstring oldPath = logPath + L".old";
                MoveFileExW(logPath.c_str(), oldPath.c_str(), MOVEFILE_REPLACE_EXISTING);
            }
        }
        FILE* f = _wfopen(logPath.c_str(), L"a, ccs=UTF-8");
        if (f) {
            va_list ap;
            va_start(ap, fmt);
            vfwprintf(f, fmt, ap);
            va_end(ap);
            fputwc(L'\n', f);
            fclose(f);
        }
    }
}

inline BOOL Wh_ApplyHookOperations() {
    return MiniHook::EnableAllHooks() ? TRUE : FALSE;
}

namespace WindhawkUtils {

template <typename T>
inline bool SetFunctionHook(T target, T detour, T* original) {
    return MiniHook::CreateHook(reinterpret_cast<void*>(target),
                                reinterpret_cast<void*>(detour),
                                reinterpret_cast<void**>(original));
}

struct SYMBOL_HOOK {
    std::vector<std::wstring> symbols;
    void** pOriginalFunction = nullptr;
    void* hookFunction = nullptr;
    bool optional = false;

    SYMBOL_HOOK(std::initializer_list<const wchar_t*> syms,
                void* pOrig,
                void* pHook = nullptr,
                bool isOptional = false)
        : pOriginalFunction(reinterpret_cast<void**>(pOrig)),
          hookFunction(pHook),
          optional(isOptional) {
        for (const wchar_t* s : syms) {
            if (s) symbols.emplace_back(s);
        }
    }
};

inline bool HookSymbols(HMODULE module, const SYMBOL_HOOK* hooks, size_t count) {
    std::vector<std::wstring> allNames;
    for (size_t i = 0; i < count; ++i) {
        for (const auto& s : hooks[i].symbols) {
            allNames.push_back(s);
        }
    }

    std::unordered_map<std::wstring, void*> resolved;
    SymbolResolver::ResolveModuleSymbols(module, allNames, resolved);

    for (size_t i = 0; i < count; ++i) {
        void* addr = nullptr;
        for (const auto& s : hooks[i].symbols) {
            auto it = resolved.find(s);
            if (it != resolved.end() && it->second) {
                addr = it->second;
                break;
            }
        }
        if (!addr) {
            if (hooks[i].optional) continue;
            return false;
        }
        if (hooks[i].hookFunction) {
            if (!MiniHook::CreateHook(addr, hooks[i].hookFunction, hooks[i].pOriginalFunction)) {
                Wh_Log(L"CreateHook failed for %s", hooks[i].symbols.empty() ? L"?" : hooks[i].symbols[0].c_str());
                if (hooks[i].optional) continue;
                return false;
            }
        } else if (hooks[i].pOriginalFunction) {
            *hooks[i].pOriginalFunction = addr;
        }
    }
    return true;
}

}  // namespace WindhawkUtils
