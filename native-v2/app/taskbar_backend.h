#pragma once
#include <windows.h>

#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

constexpr wchar_t kAppVersion[] = L"0.3.0";

struct TaskbarItem {
    std::wstring section;     // "live", "history", "saved"
    std::wstring identity;
    std::wstring title;
    std::wstring processKey;
    std::wstring iconBase64;
    int windows = 1;
    bool iconOnly = false;
    std::wstring stack;       // "stack", "separate", ""
    bool knownPinnedOnly = false;
};

struct AutoStackEntry {
    std::wstring iconKey;      // lowercased
    std::wstring stackKey;     // lowercased
    bool restoreSeparate = false;
};

struct RuleSet {
    std::unordered_set<std::wstring> iconOnly;
    std::unordered_set<std::wstring> showSet;
    std::unordered_set<std::wstring> stackSet;
    std::unordered_set<std::wstring> separateSet;
    std::vector<AutoStackEntry> autoStacks;
};

struct AliasRecord {
    std::wstring processKey;
    int windowCount = 0;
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
    bool HandleWebMessage(const std::wstring& json, HWND mainWindow);

    bool IsStartupEnabled() const;
    bool SetStartupEnabled(bool enable);
    void CleanupRuntimeAndStartup();

    // Testable helpers exposed for regression tests
    static std::wstring JsonEscape(const std::wstring& s);
    static std::wstring ExtractJsonString(const std::wstring& json, const std::wstring& key);
    static bool ExtractJsonBool(const std::wstring& json, const std::wstring& key, bool fallback = false);
    static std::vector<std::wstring> ExtractJsonStringArray(const std::wstring& json, const std::wstring& key);
    static bool IsStableKey(const std::wstring& key);
    static std::wstring HistoryHashUpper(const std::wstring& identity);
    static bool DecodeAutoStackRule(const std::wstring& raw, AutoStackEntry& out);
    static std::wstring EncodeAutoStackRule(const AutoStackEntry& entry);

private:
    void LoadRules(RuleSet& rules) const;
    void SaveRules(const RuleSet& rules) const;
    std::unordered_map<std::wstring, AliasRecord> ReadAliases() const;

    std::wstring ReadSmallFile(const std::wstring& path, const std::wstring& fallback) const;
    void WriteSmallFile(const std::wstring& path, const std::wstring& content) const;

    void ApplyRuleChange(const std::wstring& identity, const std::wstring& processKey, const std::wstring& field, bool value);
    void ClearIdentities(const std::vector<std::wstring>& identities);
    void ApplyAutoNewIfNeeded(const TaskbarItem& item, const std::unordered_set<std::wstring>& existingHistKeys,
                              const std::unordered_set<std::wstring>& existingHistProcs, RuleSet& rules, bool& rulesDirty) const;
    void EnforceMaxApps(RuleSet& rules) const;

    std::vector<TaskbarItem> EnumLiveItems(const std::unordered_map<std::wstring, AliasRecord>& aliases) const;

    std::wstring profileDir_;
    std::wstring runtimeDir_;
    HMODULE selfModule_ = nullptr;
};
