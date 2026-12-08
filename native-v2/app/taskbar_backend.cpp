#include "taskbar_backend.h"

#include <shlobj.h>
#include <shlwapi.h>
#include <uiautomation.h>

#include <algorithm>
#include <fstream>
#include <map>
#include <sstream>

#pragma comment(lib, "shell32.lib")
#pragma comment(lib, "shlwapi.lib")
#pragma comment(lib, "ole32.lib")
#pragma comment(lib, "oleaut32.lib")

namespace {

constexpr wchar_t kTrayProperty[] = L"Lixing.TaskbarLabelPicker.Active.1";
constexpr int kResHookDll = 101;

std::string WideToUtf8(const std::wstring& s) {
    if (s.empty()) return {};
    int len = WideCharToMultiByte(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), nullptr, 0, nullptr, nullptr);
    std::string out(len, '\0');
    WideCharToMultiByte(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), out.data(), len, nullptr, nullptr);
    return out;
}

std::wstring Utf8ToWide(const std::string& s) {
    if (s.empty()) return {};
    int len = MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), nullptr, 0);
    std::wstring out(len, L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), out.data(), len);
    return out;
}

std::wstring ToLower(std::wstring s) {
    std::transform(s.begin(), s.end(), s.begin(), [](wchar_t c) { return towlower(c); });
    return s;
}

std::wstring JsonEscape(const std::wstring& s) {
    std::wstring out;
    out.reserve(s.size() + 8);
    for (wchar_t c : s) {
        switch (c) {
            case L'"': out += L"\\\""; break;
            case L'\\': out += L"\\\\"; break;
            case L'\b': out += L"\\b"; break;
            case L'\f': out += L"\\f"; break;
            case L'\n': out += L"\\n"; break;
            case L'\r': out += L"\\r"; break;
            case L'\t': out += L"\\t"; break;
            default:
                if (c < 0x20) {
                    wchar_t buf[8]{};
                    swprintf_s(buf, L"\\u%04x", c);
                    out += buf;
                } else {
                    out.push_back(c);
                }
        }
    }
    return out;
}

// Lightweight JSON string extractor for flat command payloads
std::wstring ExtractJsonString(const std::wstring& json, const std::wstring& key) {
    std::wstring needle = L"\"" + key + L"\"";
    auto pos = json.find(needle);
    if (pos == std::wstring::npos) return {};
    pos = json.find(L':', pos + needle.size());
    if (pos == std::wstring::npos) return {};
    pos = json.find(L'"', pos + 1);
    if (pos == std::wstring::npos) return {};
    std::wstring val;
    for (size_t i = pos + 1; i < json.size(); ++i) {
        if (json[i] == L'\\' && i + 1 < json.size()) {
            wchar_t n = json[++i];
            if (n == L'"' || n == L'\\' || n == L'/') val.push_back(n);
            else if (n == L'n') val.push_back(L'\n');
            else if (n == L'r') val.push_back(L'\r');
            else if (n == L't') val.push_back(L'\t');
        } else if (json[i] == L'"') {
            break;
        } else {
            val.push_back(json[i]);
        }
    }
    return val;
}

bool ExtractJsonBool(const std::wstring& json, const std::wstring& key, bool fallback = false) {
    std::wstring needle = L"\"" + key + L"\"";
    auto pos = json.find(needle);
    if (pos == std::wstring::npos) return fallback;
    pos = json.find(L':', pos + needle.size());
    if (pos == std::wstring::npos) return fallback;
    while (pos + 1 < json.size() && iswspace(json[pos + 1])) pos++;
    if (json.compare(pos + 1, 4, L"true") == 0) return true;
    if (json.compare(pos + 1, 5, L"false") == 0) return false;
    return fallback;
}

std::vector<std::wstring> ExtractJsonStringArray(const std::wstring& json, const std::wstring& key) {
    std::vector<std::wstring> out;
    std::wstring needle = L"\"" + key + L"\"";
    auto pos = json.find(needle);
    if (pos == std::wstring::npos) return out;
    pos = json.find(L'[', pos + needle.size());
    if (pos == std::wstring::npos) return out;
    auto end = json.find(L']', pos + 1);
    if (end == std::wstring::npos) return out;
    size_t i = pos + 1;
    while (i < end) {
        auto q1 = json.find(L'"', i);
        if (q1 == std::wstring::npos || q1 >= end) break;
        std::wstring s;
        size_t j = q1 + 1;
        for (; j < end; ++j) {
            if (json[j] == L'\\' && j + 1 < end) {
                s.push_back(json[++j]);
            } else if (json[j] == L'"') {
                break;
            } else {
                s.push_back(json[j]);
            }
        }
        if (!s.empty()) out.push_back(s);
        i = j + 1;
    }
    return out;
}

std::wstring GetProcessPathFromHwnd(HWND hwnd) {
    DWORD pid = 0;
    GetWindowThreadProcessId(hwnd, &pid);
    if (!pid) return {};
    HANDLE h = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
    if (!h) return {};
    wchar_t buf[MAX_PATH]{};
    DWORD len = MAX_PATH;
    std::wstring res;
    if (QueryFullProcessImageNameW(h, 0, buf, &len)) {
        res.assign(buf, len);
    }
    CloseHandle(h);
    return res;
}

}  // namespace

TaskbarBackend::TaskbarBackend() {
    wchar_t profile[MAX_PATH]{};
    if (SUCCEEDED(SHGetFolderPathW(nullptr, CSIDL_PROFILE, nullptr, SHGFP_TYPE_CURRENT, profile))) {
        profileDir_ = std::wstring(profile) + L"\\.lixing\\TaskbarLabelPicker";
        SHCreateDirectoryExW(nullptr, profileDir_.c_str(), nullptr);
    }
    wchar_t localApp[MAX_PATH]{};
    if (SUCCEEDED(SHGetFolderPathW(nullptr, CSIDL_LOCAL_APPDATA, nullptr, SHGFP_TYPE_CURRENT, localApp))) {
        runtimeDir_ = std::wstring(localApp) + L"\\Lixing\\TaskbarLabelPicker\\runtime";
        SHCreateDirectoryExW(nullptr, runtimeDir_.c_str(), nullptr);
    }
}

TaskbarBackend::~TaskbarBackend() = default;

std::wstring TaskbarBackend::GetProfileDir() const { return profileDir_; }
std::wstring TaskbarBackend::GetRuntimeDir() const { return runtimeDir_; }

bool TaskbarBackend::IsHookActive() const {
    HWND tray = FindWindowW(L"Shell_TrayWnd", nullptr);
    return tray && GetPropW(tray, kTrayProperty) != nullptr;
}

bool TaskbarBackend::EnsureHookInjected(HMODULE selfModule) {
    if (IsHookActive()) return true;
    HWND tray = FindWindowW(L"Shell_TrayWnd", nullptr);
    if (!tray) return false;

    HRSRC res = FindResourceW(selfModule, MAKEINTRESOURCEW(kResHookDll), RT_RCDATA);
    if (!res) return false;
    HGLOBAL loaded = LoadResource(selfModule, res);
    if (!loaded) return false;
    const void* data = LockResource(loaded);
    DWORD size = SizeofResource(selfModule, res);
    if (!data || size == 0) return false;

    std::wstring dllPath = runtimeDir_ + L"\\taskbar-hook.dll";
    // Write DLL if missing or different size
    WIN32_FILE_ATTRIBUTE_DATA fad{};
    bool needWrite = true;
    if (GetFileAttributesExW(dllPath.c_str(), GetFileExInfoStandard, &fad) && fad.nFileSizeLow == size) {
        needWrite = false;
    }
    if (needWrite) {
        HANDLE f = CreateFileW(dllPath.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (f != INVALID_HANDLE_VALUE) {
            DWORD written = 0;
            WriteFile(f, data, size, &written, nullptr);
            CloseHandle(f);
        }
    }

    DWORD explorerPid = 0;
    GetWindowThreadProcessId(tray, &explorerPid);
    if (!explorerPid) return false;

    HANDLE hProc = OpenProcess(PROCESS_CREATE_THREAD | PROCESS_QUERY_INFORMATION |
                               PROCESS_VM_OPERATION | PROCESS_VM_WRITE | PROCESS_VM_READ,
                               FALSE, explorerPid);
    if (!hProc) return false;

    size_t pathBytes = (dllPath.size() + 1) * sizeof(wchar_t);
    void* remoteMem = VirtualAllocEx(hProc, nullptr, pathBytes, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
    bool ok = false;
    if (remoteMem) {
        if (WriteProcessMemory(hProc, remoteMem, dllPath.c_str(), pathBytes, nullptr)) {
            auto loadLib = reinterpret_cast<LPTHREAD_START_ROUTINE>(
                GetProcAddress(GetModuleHandleW(L"kernel32.dll"), "LoadLibraryW"));
            HANDLE hThread = CreateRemoteThread(hProc, nullptr, 0, loadLib, remoteMem, 0, nullptr);
            if (hThread) {
                WaitForSingleObject(hThread, 5000);
                CloseHandle(hThread);
                ok = true;
            }
        }
        VirtualFreeEx(hProc, remoteMem, 0, MEM_RELEASE);
    }
    CloseHandle(hProc);
    return ok;
}

void TaskbarBackend::UnloadHook() {
    HWND tray = FindWindowW(L"Shell_TrayWnd", nullptr);
    if (!tray) return;
    DWORD pid = 0;
    GetWindowThreadProcessId(tray, &pid);
    if (!pid) return;
    wchar_t eventName[128]{};
    swprintf_s(eventName, L"Local\\Lixing.TaskbarLabelPicker.Unload.%lu", pid);
    HANDLE hEv = OpenEventW(EVENT_MODIFY_STATE, FALSE, eventName);
    if (hEv) {
        SetEvent(hEv);
        CloseHandle(hEv);
    }
}

void TaskbarBackend::LoadRules(std::unordered_set<std::wstring>& iconOnly,
                               std::unordered_set<std::wstring>& stackSet,
                               std::unordered_set<std::wstring>& separateSet,
                               std::unordered_set<std::wstring>& autoStackSet) const {
    std::ifstream f(profileDir_ + L"\\rules.dat", std::ios::binary);
    if (!f.is_open()) return;
    std::string line;
    while (std::getline(f, line)) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        if (line.empty()) continue;
        std::wstring w = Utf8ToWide(line);
        if (w.rfind(L"stack:", 0) == 0) stackSet.insert(ToLower(w.substr(6)));
        else if (w.rfind(L"separate:", 0) == 0) separateSet.insert(ToLower(w.substr(9)));
        else if (w.rfind(L"auto-stack:", 0) == 0) autoStackSet.insert(ToLower(w.substr(11)));
        else if (w.rfind(L"show:", 0) == 0) { /* explicit show */ }
        else iconOnly.insert(ToLower(w));
    }
}

void TaskbarBackend::SaveRules(const std::unordered_set<std::wstring>& iconOnly,
                               const std::unordered_set<std::wstring>& stackSet,
                               const std::unordered_set<std::wstring>& separateSet,
                               const std::unordered_set<std::wstring>& autoStackSet) const {
    std::wstring path = profileDir_ + L"\\rules.dat";
    std::wstring tmp = path + L".tmp";
    std::ofstream f(tmp, std::ios::binary | std::ios::trunc);
    if (!f.is_open()) return;
    for (const auto& s : iconOnly) f << WideToUtf8(s) << "\n";
    for (const auto& s : stackSet) f << "stack:" << WideToUtf8(s) << "\n";
    for (const auto& s : separateSet) f << "separate:" << WideToUtf8(s) << "\n";
    for (const auto& s : autoStackSet) f << "auto-stack:" << WideToUtf8(s) << "\n";
    f.close();
    MoveFileExW(tmp.c_str(), path.c_str(), MOVEFILE_REPLACE_EXISTING);
}

std::wstring TaskbarBackend::ReadSmallFile(const std::wstring& path, const std::wstring& fallback) const {
    std::ifstream f(path, std::ios::binary);
    if (!f.is_open()) return fallback;
    std::string content((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
    while (!content.empty() && (content.back() == '\r' || content.back() == '\n' || content.back() == ' ')) {
        content.pop_back();
    }
    return content.empty() ? fallback : Utf8ToWide(content);
}

void TaskbarBackend::WriteSmallFile(const std::wstring& path, const std::wstring& content) const {
    std::wstring tmp = path + L".tmp";
    std::ofstream f(tmp, std::ios::binary | std::ios::trunc);
    if (!f.is_open()) return;
    f << WideToUtf8(content);
    f.close();
    MoveFileExW(tmp.c_str(), path.c_str(), MOVEFILE_REPLACE_EXISTING);
}

bool TaskbarBackend::IsStartupEnabled() const {
    HKEY hKey = nullptr;
    if (RegOpenKeyExW(HKEY_CURRENT_USER, L"Software\\Microsoft\\Windows\\CurrentVersion\\Run", 0, KEY_READ, &hKey) != ERROR_SUCCESS) {
        return false;
    }
    wchar_t val[1024]{};
    DWORD cb = sizeof(val);
    bool exists = (RegQueryValueExW(hKey, L"TaskbarLabelPicker", nullptr, nullptr, reinterpret_cast<BYTE*>(val), &cb) == ERROR_SUCCESS);
    RegCloseKey(hKey);
    return exists;
}

bool TaskbarBackend::SetStartupEnabled(bool enable) {
    HKEY hKey = nullptr;
    if (RegCreateKeyExW(HKEY_CURRENT_USER, L"Software\\Microsoft\\Windows\\CurrentVersion\\Run", 0, nullptr, 0, KEY_WRITE, nullptr, &hKey, nullptr) != ERROR_SUCCESS) {
        return false;
    }
    LONG rc = ERROR_SUCCESS;
    if (enable) {
        wchar_t exePath[MAX_PATH]{};
        GetModuleFileNameW(nullptr, exePath, MAX_PATH);
        std::wstring cmd = L"\"" + std::wstring(exePath) + L"\" --tray";
        rc = RegSetValueExW(hKey, L"TaskbarLabelPicker", 0, REG_SZ,
                            reinterpret_cast<const BYTE*>(cmd.c_str()),
                            static_cast<DWORD>((cmd.size() + 1) * sizeof(wchar_t)));
    } else {
        rc = RegDeleteValueW(hKey, L"TaskbarLabelPicker");
        if (rc == ERROR_FILE_NOT_FOUND) rc = ERROR_SUCCESS;
    }
    RegCloseKey(hKey);
    return rc == ERROR_SUCCESS;
}

void TaskbarBackend::CleanupRuntimeAndStartup() {
    SetStartupEnabled(false);
    UnloadHook();
    Sleep(300);
    DeleteFileW((runtimeDir_ + L"\\taskbar-hook.dll").c_str());
}

std::vector<TaskbarItem> TaskbarBackend::EnumLiveItems() const {
    std::vector<TaskbarItem> out;
    IUIAutomation* uia = nullptr;
    if (FAILED(CoCreateInstance(CLSID_CUIAutomation, nullptr, CLSCTX_INPROC_SERVER, IID_IUIAutomation, reinterpret_cast<void**>(&uia))) || !uia) {
        return out;
    }

    auto collectFromTray = [&](HWND tray) {
        if (!tray) return;
        IUIAutomationElement* root = nullptr;
        if (FAILED(uia->ElementFromHandle(tray, &root)) || !root) return;

        VARIANT varClass{};
        varClass.vt = VT_BSTR;
        varClass.bstrVal = SysAllocString(L"Taskbar.TaskListButtonAutomationPeer");
        IUIAutomationCondition* cond = nullptr;
        if (SUCCEEDED(uia->CreatePropertyCondition(UIA_ClassNamePropertyId, varClass, &cond)) && cond) {
            IUIAutomationElementArray* arr = nullptr;
            if (SUCCEEDED(root->FindAll(TreeScope_Descendants, cond, &arr)) && arr) {
                int len = 0;
                arr->get_Length(&len);
                for (int i = 0; i < len; ++i) {
                    IUIAutomationElement* el = nullptr;
                    if (SUCCEEDED(arr->GetElement(i, &el)) && el) {
                        BSTR name = nullptr;
                        BSTR autoId = nullptr;
                        el->get_CurrentName(&name);
                        el->get_CurrentAutomationId(&autoId);
                        if (autoId && SysStringLen(autoId) > 0) {
                            std::wstring aid(autoId);
                            std::wstring identity;
                            std::wstring procKey;
                            if (aid.rfind(L"Appid: ", 0) == 0) {
                                identity = aid.substr(7);
                                procKey = identity;
                            } else if (aid.rfind(L"Window: 0x", 0) == 0) {
                                uintptr_t hv = wcstoull(aid.c_str() + 10, nullptr, 16);
                                HWND hwnd = reinterpret_cast<HWND>(hv);
                                procKey = GetProcessPathFromHwnd(hwnd);
                                identity = procKey.empty() ? aid : procKey;
                            }
                            if (!identity.empty()) {
                                std::wstring lowId = ToLower(identity);
                                bool merged = false;
                                for (auto& existing : out) {
                                    if (ToLower(existing.identity) == lowId) {
                                        existing.windows++;
                                        merged = true;
                                        break;
                                    }
                                }
                                if (!merged) {
                                    TaskbarItem item{};
                                    item.section = L"live";
                                    item.identity = identity;
                                    item.title = (name && SysStringLen(name) > 0) ? std::wstring(name) : identity;
                                    item.processKey = procKey;
                                    item.windows = 1;
                                    out.push_back(std::move(item));
                                }
                            }
                        }
                        if (name) SysFreeString(name);
                        if (autoId) SysFreeString(autoId);
                        el->Release();
                    }
                }
                arr->Release();
            }
            cond->Release();
        }
        VariantClear(&varClass);
        root->Release();
    };

    collectFromTray(FindWindowW(L"Shell_TrayWnd", nullptr));
    HWND sec = nullptr;
    while ((sec = FindWindowExW(nullptr, sec, L"Shell_SecondaryTrayWnd", nullptr)) != nullptr) {
        collectFromTray(sec);
    }

    uia->Release();
    return out;
}

std::wstring TaskbarBackend::BuildStateJson() {
    std::unordered_set<std::wstring> iconOnly, stackSet, separateSet, autoStackSet;
    LoadRules(iconOnly, stackSet, separateSet, autoStackSet);

    auto items = EnumLiveItems();
    std::unordered_set<std::wstring> seen;
    for (auto& it : items) {
        std::wstring low = ToLower(it.identity);
        seen.insert(low);
        it.iconOnly = iconOnly.count(low) > 0;
        if (stackSet.count(low) > 0) it.stack = L"stack";
        else if (separateSet.count(low) > 0) it.stack = L"separate";
    }

    // Add saved rules that are not currently live
    std::unordered_set<std::wstring> allSaved;
    allSaved.insert(iconOnly.begin(), iconOnly.end());
    allSaved.insert(stackSet.begin(), stackSet.end());
    allSaved.insert(separateSet.begin(), separateSet.end());
    for (const auto& low : allSaved) {
        if (seen.count(low)) continue;
        TaskbarItem it{};
        it.section = L"saved";
        it.identity = low;
        it.title = PathFindFileNameW(low.c_str());
        it.processKey = low;
        it.windows = 0;
        it.iconOnly = iconOnly.count(low) > 0;
        if (stackSet.count(low) > 0) it.stack = L"stack";
        else if (separateSet.count(low) > 0) it.stack = L"separate";
        items.push_back(std::move(it));
    }

    std::wstring theme = ReadSmallFile(profileDir_ + L"\\theme.dat", L"system");
    std::wstring autoNew = ReadSmallFile(profileDir_ + L"\\auto-new.dat", L"keep");

    std::wstringstream ss;
    ss << L"{\"type\":\"state\",\"applied\":" << (IsHookActive() ? L"true" : L"false")
       << L",\"theme\":\"" << JsonEscape(theme)
       << L"\",\"autoNew\":\"" << JsonEscape(autoNew)
       << L"\",\"startup\":" << (IsStartupEnabled() ? L"true" : L"false")
       << L",\"items\":[";
    for (size_t i = 0; i < items.size(); ++i) {
        if (i > 0) ss << L",";
        const auto& it = items[i];
        ss << L"{\"section\":\"" << JsonEscape(it.section)
           << L"\",\"identity\":\"" << JsonEscape(it.identity)
           << L"\",\"title\":\"" << JsonEscape(it.title)
           << L"\",\"processKey\":\"" << JsonEscape(it.processKey)
           << L"\",\"icon\":\"" << JsonEscape(it.iconBase64)
           << L"\",\"windows\":" << it.windows
           << L",\"iconOnly\":" << (it.iconOnly ? L"true" : L"false")
           << L",\"stack\":\"" << JsonEscape(it.stack) << L"\"}";
    }
    ss << L"]}";
    return ss.str();
}

void TaskbarBackend::ApplyRuleChange(const std::wstring& identity, const std::wstring& field, bool value) {
    std::unordered_set<std::wstring> iconOnly, stackSet, separateSet, autoStackSet;
    LoadRules(iconOnly, stackSet, separateSet, autoStackSet);
    std::wstring low = ToLower(identity);

    if (field == L"icon") {
        if (value) {
            iconOnly.insert(low);
            if (!stackSet.count(low)) {
                stackSet.insert(low);
                separateSet.erase(low);
                autoStackSet.insert(low);
            }
        } else {
            iconOnly.erase(low);
            if (autoStackSet.count(low)) {
                stackSet.erase(low);
                autoStackSet.erase(low);
            }
        }
    } else if (field == L"stack") {
        autoStackSet.erase(low);
        if (value) {
            stackSet.insert(low);
            separateSet.erase(low);
        } else {
            stackSet.erase(low);
            separateSet.insert(low);
        }
    }
    SaveRules(iconOnly, stackSet, separateSet, autoStackSet);
}

void TaskbarBackend::ClearIdentities(const std::vector<std::wstring>& identities) {
    std::unordered_set<std::wstring> iconOnly, stackSet, separateSet, autoStackSet;
    LoadRules(iconOnly, stackSet, separateSet, autoStackSet);
    for (const auto& id : identities) {
        std::wstring low = ToLower(id);
        iconOnly.erase(low);
        stackSet.erase(low);
        separateSet.erase(low);
        autoStackSet.erase(low);
    }
    SaveRules(iconOnly, stackSet, separateSet, autoStackSet);
}

void TaskbarBackend::HandleWebMessage(const std::wstring& json, HWND mainWindow) {
    std::wstring cmd = ExtractJsonString(json, L"cmd");
    if (cmd == L"setRule") {
        ApplyRuleChange(ExtractJsonString(json, L"identity"),
                        ExtractJsonString(json, L"field"),
                        ExtractJsonBool(json, L"value"));
    } else if (cmd == L"batchSet") {
        auto ids = ExtractJsonStringArray(json, L"identities");
        std::wstring field = ExtractJsonString(json, L"field");
        bool val = ExtractJsonBool(json, L"value");
        for (const auto& id : ids) ApplyRuleChange(id, field, val);
    } else if (cmd == L"clearItems") {
        ClearIdentities(ExtractJsonStringArray(json, L"identities"));
    } else if (cmd == L"setTheme") {
        WriteSmallFile(profileDir_ + L"\\theme.dat", ExtractJsonString(json, L"value"));
    } else if (cmd == L"setAutoNew") {
        WriteSmallFile(profileDir_ + L"\\auto-new.dat", ExtractJsonString(json, L"value"));
    } else if (cmd == L"setStartup") {
        SetStartupEnabled(ExtractJsonBool(json, L"value"));
    } else if (cmd == L"openReleases") {
        ShellExecuteW(nullptr, L"open", L"https://github.com/Cormor/TaskbarLabelPicker/releases", nullptr, nullptr, SW_SHOWNORMAL);
    } else if (cmd == L"cleanupAndExit") {
        CleanupRuntimeAndStartup();
        PostMessageW(mainWindow, WM_USER + 99, 0, 0);
    }
}
