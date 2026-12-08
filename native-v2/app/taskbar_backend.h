#pragma once
#include <windows.h>

#include <string>
#include <unordered_set>
#include <vector>

struct TaskbarItem {
    std::wstring section;     // "live", "history", "saved"
    std::wstring identity;
    std::wstring title;
    std::wstring processKey;
    std::wstring iconBase64;
    int windows = 1;
    bool iconOnly = false;
    std::wstring stack;       // "stack", "separate", ""
};

class TaskbarBackend {
public:
    TaskbarBackend();
    ~TaskbarBackend();

    std::wstring GetProfileDir() const;
    std::wstring GetRuntimeDir() const;

    bool IsHookActive() const;
    bool EnsureHookInjected(HMODULE selfModule);
    void UnloadHook();

    std::wstring BuildStateJson();
    void HandleWebMessage(const std::wstring& json, HWND mainWindow);

    bool IsStartupEnabled() const;
    bool SetStartupEnabled(bool enable);
    void CleanupRuntimeAndStartup();

private:
    void LoadRules(std::unordered_set<std::wstring>& iconOnly,
                   std::unordered_set<std::wstring>& showSet,
                   std::unordered_set<std::wstring>& stackSet,
                   std::unordered_set<std::wstring>& separateSet,
                   std::unordered_set<std::wstring>& autoStackSet) const;
    void SaveRules(const std::unordered_set<std::wstring>& iconOnly,
                   const std::unordered_set<std::wstring>& showSet,
                   const std::unordered_set<std::wstring>& stackSet,
                   const std::unordered_set<std::wstring>& separateSet,
                   const std::unordered_set<std::wstring>& autoStackSet) const;

    std::wstring ReadSmallFile(const std::wstring& path, const std::wstring& fallback) const;
    void WriteSmallFile(const std::wstring& path, const std::wstring& content) const;

    void ApplyRuleChange(const std::wstring& identity, const std::wstring& processKey, const std::wstring& field, bool value);
    void ClearIdentities(const std::vector<std::wstring>& identities);

    std::vector<TaskbarItem> EnumLiveItems() const;

    std::wstring profileDir_;
    std::wstring runtimeDir_;
};
