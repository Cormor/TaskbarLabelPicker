#include "taskbar_backend.h"

#include <propsys.h>
#include <propkey.h>
#include <setupapi.h>
#include <shlobj.h>
#include <shlwapi.h>
#include <tlhelp32.h>
#include <uiautomation.h>
#include <wincodec.h>
#include <wincrypt.h>

#include <algorithm>
#include <atomic>
#include <fstream>
#include <map>
#include <mutex>
#include <sstream>
#include <unordered_map>

#pragma comment(lib, "shell32.lib")
#pragma comment(lib, "shlwapi.lib")
#pragma comment(lib, "setupapi.lib")
#pragma comment(lib, "ole32.lib")
#pragma comment(lib, "oleaut32.lib")
#pragma comment(lib, "crypt32.lib")
#pragma comment(lib, "windowscodecs.lib")

namespace {

constexpr wchar_t kTrayProperty[] = L"Lixing.TaskbarLabelPicker.Active.1";
constexpr wchar_t kSettingsMutex[] = L"Local\\Lixing.TaskbarLabelPicker.Settings";
constexpr int kResHookDll = 101;

std::mutex g_iconCacheMutex;
std::unordered_map<std::wstring, std::wstring> g_iconCache;
std::atomic<ULONGLONG> g_lastSelfWriteTick{0};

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

std::wstring Base64Encode(const BYTE* data, DWORD len) {
    if (!data || len == 0) return {};
    DWORD outLen = 0;
    if (!CryptBinaryToStringW(data, len, CRYPT_STRING_BASE64 | CRYPT_STRING_NOCRLF, nullptr, &outLen)) return {};
    std::wstring out(outLen, L'\0');
    if (!CryptBinaryToStringW(data, len, CRYPT_STRING_BASE64 | CRYPT_STRING_NOCRLF, out.data(), &outLen)) return {};
    while (!out.empty() && out.back() == L'\0') out.pop_back();
    return out;
}

std::wstring Sha256HexUpper(const std::wstring& input) {
    std::string u8 = WideToUtf8(input);
    HCRYPTPROV hProv = 0;
    HCRYPTHASH hHash = 0;
    std::wstring hex;
    if (CryptAcquireContextW(&hProv, nullptr, nullptr, PROV_RSA_AES, CRYPT_VERIFYCONTEXT)) {
        if (CryptCreateHash(hProv, CALG_SHA_256, 0, 0, &hHash)) {
            if (CryptHashData(hHash, reinterpret_cast<const BYTE*>(u8.data()), static_cast<DWORD>(u8.size()), 0)) {
                BYTE digest[32]{};
                DWORD dlen = sizeof(digest);
                if (CryptGetHashParam(hHash, HP_HASHVAL, digest, &dlen, 0)) {
                    static constexpr wchar_t kHex[] = L"0123456789ABCDEF";
                    hex.reserve(64);
                    for (DWORD i = 0; i < dlen; ++i) {
                        hex.push_back(kHex[(digest[i] >> 4) & 0xF]);
                        hex.push_back(kHex[digest[i] & 0xF]);
                    }
                }
            }
            CryptDestroyHash(hHash);
        }
        CryptReleaseContext(hProv, 0);
    }
    return hex;
}

std::string Base64EncodeUtf8(const std::wstring& s) {
    std::string u8 = WideToUtf8(s);
    if (u8.empty()) return {};
    std::wstring b64 = Base64Encode(reinterpret_cast<const BYTE*>(u8.data()), static_cast<DWORD>(u8.size()));
    return WideToUtf8(b64);
}

long long CurrentUnixMs() {
    FILETIME ft{};
    GetSystemTimeAsFileTime(&ft);
    ULARGE_INTEGER uli{};
    uli.LowPart = ft.dwLowDateTime;
    uli.HighPart = ft.dwHighDateTime;
    constexpr unsigned long long kEpochDiff = 116444736000000000ULL;
    return static_cast<long long>((uli.QuadPart - kEpochDiff) / 10000ULL);
}

std::mutex g_histWriteMutex;
std::unordered_map<std::wstring, long long> g_lastHistWriteMs;

std::wstring Base64DecodeUtf8(const std::string& b64) {
    if (b64.empty()) return {};
    DWORD binLen = 0;
    if (!CryptStringToBinaryA(b64.c_str(), static_cast<DWORD>(b64.size()), CRYPT_STRING_BASE64, nullptr, &binLen, nullptr, nullptr)) return {};
    std::string bin(binLen, '\0');
    if (!CryptStringToBinaryA(b64.c_str(), static_cast<DWORD>(b64.size()), CRYPT_STRING_BASE64, reinterpret_cast<BYTE*>(bin.data()), &binLen, nullptr, nullptr)) return {};
    bin.resize(binLen);
    return Utf8ToWide(bin);
}

std::wstring HIconToBase64Png(HICON hIcon) {
    if (!hIcon) return {};
    IWICImagingFactory* factory = nullptr;
    if (FAILED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&factory))) || !factory) return {};

    std::wstring result;
    IWICBitmap* bitmap = nullptr;
    if (SUCCEEDED(factory->CreateBitmapFromHICON(hIcon, &bitmap)) && bitmap) {
        IStream* stream = nullptr;
        if (SUCCEEDED(CreateStreamOnHGlobal(nullptr, TRUE, &stream)) && stream) {
            IWICBitmapEncoder* encoder = nullptr;
            if (SUCCEEDED(factory->CreateEncoder(GUID_ContainerFormatPng, nullptr, &encoder)) && encoder) {
                if (SUCCEEDED(encoder->Initialize(stream, WICBitmapEncoderNoCache))) {
                    IWICBitmapFrameEncode* frame = nullptr;
                    if (SUCCEEDED(encoder->CreateNewFrame(&frame, nullptr)) && frame) {
                        if (SUCCEEDED(frame->Initialize(nullptr)) &&
                            SUCCEEDED(frame->WriteSource(bitmap, nullptr)) &&
                            SUCCEEDED(frame->Commit()) &&
                            SUCCEEDED(encoder->Commit())) {
                            HGLOBAL hMem = nullptr;
                            if (SUCCEEDED(GetHGlobalFromStream(stream, &hMem)) && hMem) {
                                SIZE_T sz = GlobalSize(hMem);
                                void* ptr = GlobalLock(hMem);
                                if (ptr && sz > 0) {
                                    result = Base64Encode(static_cast<const BYTE*>(ptr), static_cast<DWORD>(sz));
                                    GlobalUnlock(hMem);
                                }
                            }
                        }
                        frame->Release();
                    }
                }
                encoder->Release();
            }
            stream->Release();
        }
        bitmap->Release();
    }
    factory->Release();
    return result;
}

std::wstring ExtractAppIconBase64(HWND hwnd, const std::wstring& exePath, const std::wstring& cacheKey) {
    {
        std::lock_guard<std::mutex> lk(g_iconCacheMutex);
        auto it = g_iconCache.find(cacheKey);
        if (it != g_iconCache.end()) return it->second;
    }

    HICON hIcon = nullptr;
    bool owned = false;
    if (hwnd) {
        DWORD_PTR res = 0;
        if (SendMessageTimeoutW(hwnd, WM_GETICON, ICON_BIG, 0, SMTO_ABORTIFHUNG, 120, &res) && res) {
            hIcon = reinterpret_cast<HICON>(res);
        }
        if (!hIcon) hIcon = reinterpret_cast<HICON>(GetClassLongPtrW(hwnd, GCLP_HICON));
        if (!hIcon) hIcon = reinterpret_cast<HICON>(GetClassLongPtrW(hwnd, GCLP_HICONSM));
    }
    if (!hIcon && !exePath.empty()) {
        SHFILEINFOW sfi{};
        if (SHGetFileInfoW(exePath.c_str(), 0, &sfi, sizeof(sfi), SHGFI_ICON | SHGFI_LARGEICON) && sfi.hIcon) {
            hIcon = sfi.hIcon;
            owned = true;
        }
    }
    std::wstring b64 = HIconToBase64Png(hIcon);
    if (owned && hIcon) DestroyIcon(hIcon);
    if (!b64.empty()) {
        std::lock_guard<std::mutex> lk(g_iconCacheMutex);
        g_iconCache[cacheKey] = b64;
    }
    return b64;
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
            if (json[j] == L'\\' && j + 1 < end) s.push_back(json[++j]);
            else if (json[j] == L'"') break;
            else s.push_back(json[j]);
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
    if (QueryFullProcessImageNameW(h, 0, buf, &len)) res.assign(buf, len);
    CloseHandle(h);
    return res;
}

std::wstring GetWindowAppUserModelId(HWND hwnd) {
    if (!hwnd) return {};
    IPropertyStore* store = nullptr;
    if (FAILED(SHGetPropertyStoreForWindow(hwnd, IID_PPV_ARGS(&store))) || !store) return {};
    PROPVARIANT pv{};
    PropVariantInit(&pv);
    std::wstring res;
    if (SUCCEEDED(store->GetValue(PKEY_AppUserModel_ID, &pv))) {
        if (pv.vt == VT_LPWSTR && pv.pwszVal && *pv.pwszVal) {
            res = pv.pwszVal;
        }
        PropVariantClear(&pv);
    }
    store->Release();
    return res;
}

bool IsModuleLoadedInProcess(DWORD pid, const std::wstring& moduleFileNameLower) {
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPMODULE | TH32CS_SNAPMODULE32, pid);
    if (snap == INVALID_HANDLE_VALUE) return false;
    MODULEENTRY32W me{sizeof(me)};
    bool found = false;
    if (Module32FirstW(snap, &me)) {
        do {
            if (ToLower(me.szModule) == moduleFileNameLower) {
                found = true;
                break;
            }
        } while (Module32NextW(snap, &me));
    }
    CloseHandle(snap);
    return found;
}

void CleanupOldHookDlls(const std::wstring& runtimeDir, const std::wstring& keepNameLower) {
    WIN32_FIND_DATAW fd{};
    HANDLE hFind = FindFirstFileW((runtimeDir + L"\\taskbar-hook*.dll*").c_str(), &fd);
    if (hFind == INVALID_HANDLE_VALUE) return;
    do {
        if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) continue;
        if (ToLower(fd.cFileName) == keepNameLower) continue;
        DeleteFileW((runtimeDir + L"\\" + fd.cFileName).c_str());
    } while (FindNextFileW(hFind, &fd));
    FindClose(hFind);
}

struct TlpCabContext {
    const std::wstring* dir = nullptr;
    bool skippedAny = false;
};

UINT CALLBACK TlpCabCallback(PVOID ctx, UINT notif, UINT_PTR p1, UINT_PTR) {
    if (notif == SPFILENOTIFY_FILEINCABINET) {
        auto* info = reinterpret_cast<FILE_IN_CABINET_INFO_W*>(p1);
        auto* cabCtx = static_cast<TlpCabContext*>(ctx);
        std::wstring dst = *cabCtx->dir + L"\\" + info->NameInCabinet;
        if (GetFileAttributesW(dst.c_str()) != INVALID_FILE_ATTRIBUTES) {
            HANDLE test = CreateFileW(dst.c_str(), GENERIC_WRITE, 0, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
            if (test == INVALID_HANDLE_VALUE) {
                // Windows allows renaming a loaded DLL so the new version can take its place cleanly.
                std::wstring moved = dst + L".old";
                DeleteFileW(moved.c_str());
                if (!MoveFileExW(dst.c_str(), moved.c_str(), MOVEFILE_REPLACE_EXISTING)) {
                    cabCtx->skippedAny = true;
                    return FILEOP_SKIP;
                }
            } else {
                CloseHandle(test);
            }
        }
        wcscpy_s(info->FullTargetName, MAX_PATH, dst.c_str());
        return FILEOP_DOIT;
    }
    return NO_ERROR;
}

}  // namespace

TaskbarBackend::TaskbarBackend() {
    wchar_t profile[MAX_PATH]{};
    if (SUCCEEDED(SHGetFolderPathW(nullptr, CSIDL_PROFILE, nullptr, SHGFP_TYPE_CURRENT, profile))) {
        profileDir_ = std::wstring(profile) + L"\\.lixing\\TaskbarLabelPicker";
        SHCreateDirectoryExW(nullptr, profileDir_.c_str(), nullptr);
        // Ensure rules.dat and profile.ready exist on fresh machines.
        for (const wchar_t* initFile : {L"\\rules.dat", L"\\profile.ready"}) {
            std::wstring p = profileDir_ + initFile;
            HANDLE hf = CreateFileW(p.c_str(), GENERIC_WRITE, FILE_SHARE_READ, nullptr, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr);
            if (hf != INVALID_HANDLE_VALUE) CloseHandle(hf);
        }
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
    std::wstring versionedDllName = L"taskbar-hook.dll";
    HRSRC res = FindResourceW(selfModule, MAKEINTRESOURCEW(kResHookDll), RT_RCDATA);
    if (res) {
        HGLOBAL loaded = LoadResource(selfModule, res);
        const void* data = loaded ? LockResource(loaded) : nullptr;
        DWORD size = SizeofResource(selfModule, res);
        if (data && size > 0) {
            // Versioned DLL filename avoids Windows loader refcount/lock collisions with any prior DLL in explorer.exe.
            wchar_t vbuf[64]{};
            swprintf_s(vbuf, L"taskbar-hook-%lu.dll", size);
            versionedDllName = vbuf;
            std::wstring versionedDllPath = runtimeDir_ + L"\\" + versionedDllName;
            std::wstring markerPath = runtimeDir_ + L"\\.payload_size";
            std::wstring uiFile = runtimeDir_ + L"\\ui.html";
            bool needExtract = true;
            if (GetFileAttributesW(uiFile.c_str()) != INVALID_FILE_ATTRIBUTES &&
                GetFileAttributesW(versionedDllPath.c_str()) != INVALID_FILE_ATTRIBUTES) {
                HANDLE mf = CreateFileW(markerPath.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, 0, nullptr);
                if (mf != INVALID_HANDLE_VALUE) {
                    DWORD prevSize = 0, rd = 0;
                    if (ReadFile(mf, &prevSize, sizeof(prevSize), &rd, nullptr) && rd == sizeof(prevSize) && prevSize == size) {
                        needExtract = false;
                    }
                    CloseHandle(mf);
                }
            }
            if (needExtract) {
                // Gracefully unload any older hook DLL before activating the new versioned DLL.
                UnloadHook();
                DWORD explorerPid = 0;
                if (HWND tray = FindWindowW(L"Shell_TrayWnd", nullptr)) {
                    GetWindowThreadProcessId(tray, &explorerPid);
                }
                wchar_t evName[128]{};
                if (explorerPid) {
                    swprintf_s(evName, L"Local\\Lixing.TaskbarLabelPicker.Unload.%lu", explorerPid);
                }
                for (int waitMs = 0; waitMs < 2500; waitMs += 100) {
                    bool eventGone = true;
                    if (explorerPid) {
                        HANDLE hEv = OpenEventW(SYNCHRONIZE, FALSE, evName);
                        if (hEv) {
                            CloseHandle(hEv);
                            eventGone = false;
                        }
                    }
                    if (eventGone && !IsHookActive()) break;
                    Sleep(100);
                }
                std::wstring cabPath = runtimeDir_ + L"\\payload.cab";
                HANDLE f = CreateFileW(cabPath.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_TEMPORARY, nullptr);
                if (f != INVALID_HANDLE_VALUE) {
                    DWORD written = 0;
                    WriteFile(f, data, size, &written, nullptr);
                    CloseHandle(f);
                    TlpCabContext cabCtx{&runtimeDir_, false};
                    if (SetupIterateCabinetW(cabPath.c_str(), 0, TlpCabCallback, &cabCtx)) {
                        std::wstring extractedDll = runtimeDir_ + L"\\taskbar-hook.dll";
                        if (CopyFileW(extractedDll.c_str(), versionedDllPath.c_str(), FALSE)) {
                            HANDLE mf = CreateFileW(markerPath.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_HIDDEN, nullptr);
                            if (mf != INVALID_HANDLE_VALUE) {
                                DWORD w = 0;
                                WriteFile(mf, &size, sizeof(size), &w, nullptr);
                                CloseHandle(mf);
                            }
                        }
                    }
                    DeleteFileW(cabPath.c_str());
                }
                CleanupOldHookDlls(runtimeDir_, ToLower(versionedDllName));
            }
        }
    }

    if (IsHookActive()) return true;
    HWND tray = FindWindowW(L"Shell_TrayWnd", nullptr);
    if (!tray) return false;
    std::wstring dllPath = runtimeDir_ + L"\\" + versionedDllName;
    if (GetFileAttributesW(dllPath.c_str()) == INVALID_FILE_ATTRIBUTES) return false;

    DWORD explorerPid = 0;
    GetWindowThreadProcessId(tray, &explorerPid);
    if (!explorerPid) return false;

    // Never call LoadLibraryW twice on the same versioned DLL in the same explorer.exe (prevents refcount >= 2).
    if (IsModuleLoadedInProcess(explorerPid, ToLower(versionedDllName))) {
        return true;
    }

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

// UTF-16LE '\0'-delimited rules.dat format matching TaskbarBridge.cs & taskbar-label-picker.wh.cpp
void TaskbarBackend::LoadRules(std::unordered_set<std::wstring>& iconOnly,
                               std::unordered_set<std::wstring>& showSet,
                               std::unordered_set<std::wstring>& stackSet,
                               std::unordered_set<std::wstring>& separateSet,
                               std::unordered_set<std::wstring>& autoStackSet) const {
    HANDLE hMtx = CreateMutexW(nullptr, FALSE, kSettingsMutex);
    if (hMtx) WaitForSingleObject(hMtx, 2000);

    std::ifstream f(profileDir_ + L"\\rules.dat", std::ios::binary);
    if (f.is_open()) {
        std::string raw((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
        f.close();
        size_t wcount = raw.size() / sizeof(wchar_t);
        const auto* wp = reinterpret_cast<const wchar_t*>(raw.data());
        size_t start = 0;
        for (size_t i = 0; i <= wcount; ++i) {
            if (i == wcount || wp[i] == L'\0') {
                if (i > start) {
                    std::wstring entry(wp + start, i - start);
                    if (entry.rfind(L"stack:", 0) == 0) stackSet.insert(ToLower(entry.substr(6)));
                    else if (entry.rfind(L"separate:", 0) == 0) separateSet.insert(ToLower(entry.substr(9)));
                    else if (entry.rfind(L"auto-stack:", 0) == 0) autoStackSet.insert(entry.substr(11));
                    else if (entry.rfind(L"show:", 0) == 0) showSet.insert(ToLower(entry.substr(5)));
                    else iconOnly.insert(ToLower(entry));
                }
                start = i + 1;
            }
        }
    }

    if (hMtx) { ReleaseMutex(hMtx); CloseHandle(hMtx); }
}

void TaskbarBackend::SaveRules(const std::unordered_set<std::wstring>& iconOnly,
                               const std::unordered_set<std::wstring>& showSet,
                               const std::unordered_set<std::wstring>& stackSet,
                               const std::unordered_set<std::wstring>& separateSet,
                               const std::unordered_set<std::wstring>& autoStackSet) const {
    HANDLE hMtx = CreateMutexW(nullptr, FALSE, kSettingsMutex);
    if (hMtx) WaitForSingleObject(hMtx, 2000);

    std::wstring path = profileDir_ + L"\\rules.dat";
    std::wstring tmp = path + L".tmp";
    std::vector<wchar_t> buf;
    auto push = [&](const std::wstring& s) {
        buf.insert(buf.end(), s.begin(), s.end());
        buf.push_back(L'\0');
    };
    for (const auto& s : iconOnly) push(s);
    for (const auto& s : showSet) push(L"show:" + s);
    for (const auto& s : stackSet) push(L"stack:" + s);
    for (const auto& s : separateSet) push(L"separate:" + s);
    for (const auto& s : autoStackSet) push(L"auto-stack:" + s);

    HANDLE hf = CreateFileW(tmp.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (hf != INVALID_HANDLE_VALUE) {
        DWORD written = 0;
        if (!buf.empty()) {
            WriteFile(hf, buf.data(), static_cast<DWORD>(buf.size() * sizeof(wchar_t)), &written, nullptr);
        }
        CloseHandle(hf);
        g_lastSelfWriteTick = GetTickCount64();
        MoveFileExW(tmp.c_str(), path.c_str(), MOVEFILE_REPLACE_EXISTING);
    }

    if (hMtx) { ReleaseMutex(hMtx); CloseHandle(hMtx); }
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
    bool match = false;
    if (RegQueryValueExW(hKey, L"TaskbarLabelPicker", nullptr, nullptr, reinterpret_cast<BYTE*>(val), &cb) == ERROR_SUCCESS) {
        wchar_t exePath[MAX_PATH]{};
        GetModuleFileNameW(nullptr, exePath, MAX_PATH);
        std::wstring expected = ToLower(L"\"" + std::wstring(exePath) + L"\" --tray");
        match = (ToLower(val) == expected);
    }
    RegCloseKey(hKey);
    return match;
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

    auto collectButtons = [&](IUIAutomationElement* root, IUIAutomationCondition* cond) -> int {
        int foundCount = 0;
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
                        HWND hwnd = nullptr;
                        if (aid.rfind(L"Appid: ", 0) == 0) {
                            identity = L"id:" + aid.substr(7);
                            procKey = aid.substr(7);
                        } else if (aid.rfind(L"Window: 0x", 0) == 0) {
                            uintptr_t hv = wcstoull(aid.c_str() + 10, nullptr, 16);
                            hwnd = reinterpret_cast<HWND>(hv);
                            procKey = GetProcessPathFromHwnd(hwnd);
                            identity = procKey.empty() ? aid : (L"path:" + procKey);
                        }
                        if (!identity.empty()) {
                            ++foundCount;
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
                                item.title = (name && SysStringLen(name) > 0) ? std::wstring(name) : procKey;
                                item.processKey = procKey;
                                item.iconBase64 = ExtractAppIconBase64(hwnd, procKey, lowId);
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
        return foundCount;
    };

    auto collectFromTray = [&](HWND tray) {
        if (!tray) return;
        IUIAutomationElement* root = nullptr;
        if (FAILED(uia->ElementFromHandle(tray, &root)) || !root) return;

        int matched = 0;
        VARIANT varClass{};
        varClass.vt = VT_BSTR;
        varClass.bstrVal = SysAllocString(L"Taskbar.TaskListButtonAutomationPeer");
        IUIAutomationCondition* cond = nullptr;
        if (SUCCEEDED(uia->CreatePropertyCondition(UIA_ClassNamePropertyId, varClass, &cond)) && cond) {
            matched = collectButtons(root, cond);
            cond->Release();
        }
        VariantClear(&varClass);

        // Fallback for Windows 11 builds where the automation peer class name differs:
        // scan Button descendants whose AutomationId starts with "Appid: " or "Window: 0x".
        if (matched == 0) {
            VARIANT varBtn{};
            varBtn.vt = VT_I4;
            varBtn.lVal = UIA_ButtonControlTypeId;
            IUIAutomationCondition* btnCond = nullptr;
            if (SUCCEEDED(uia->CreatePropertyCondition(UIA_ControlTypePropertyId, varBtn, &btnCond)) && btnCond) {
                collectButtons(root, btnCond);
                btnCond->Release();
            }
        }
        root->Release();
    };

    collectFromTray(FindWindowW(L"Shell_TrayWnd", nullptr));
    HWND sec = nullptr;
    while ((sec = FindWindowExW(nullptr, sec, L"Shell_SecondaryTrayWnd", nullptr)) != nullptr) {
        collectFromTray(sec);
    }

    uia->Release();

    // Reliable Win32 EnumWindows fallback when UIA returns 0 taskbar buttons
    // (e.g. after explorer restart or on 23H2 builds where UIA AutomationId format differs).
    if (out.empty()) {
        struct EnumCtx {
            std::vector<TaskbarItem>* out;
        } ctx{&out};
        EnumWindows([](HWND hwnd, LPARAM lp) -> BOOL {
            if (!IsWindowVisible(hwnd)) return TRUE;
            LONG_PTR exStyle = GetWindowLongPtrW(hwnd, GWL_EXSTYLE);
            if ((exStyle & WS_EX_TOOLWINDOW) && !(exStyle & WS_EX_APPWINDOW)) return TRUE;
            if (GetWindow(hwnd, GW_OWNER) != nullptr && !(exStyle & WS_EX_APPWINDOW)) return TRUE;
            int tlen = GetWindowTextLengthW(hwnd);
            if (tlen <= 0) return TRUE;
            std::wstring title(tlen, L'\0');
            GetWindowTextW(hwnd, title.data(), tlen + 1);
            std::wstring procPath = GetProcessPathFromHwnd(hwnd);
            std::wstring aumid = GetWindowAppUserModelId(hwnd);
            if (procPath.empty() && aumid.empty()) return TRUE;
            std::wstring identity = !aumid.empty() ? (L"id:" + aumid) : (L"path:" + procPath);
            std::wstring lowId = ToLower(identity);
            auto* c = reinterpret_cast<EnumCtx*>(lp);
            for (auto& existing : *c->out) {
                if (ToLower(existing.identity) == lowId) {
                    existing.windows++;
                    return TRUE;
                }
            }
            TaskbarItem item{};
            item.section = L"live";
            item.identity = identity;
            item.title = title;
            item.processKey = procPath.empty() ? aumid : (L"path:" + procPath);
            item.iconBase64 = ExtractAppIconBase64(hwnd, procPath, lowId);
            item.windows = 1;
            c->out->push_back(std::move(item));
            return TRUE;
        }, reinterpret_cast<LPARAM>(&ctx));
    }
    return out;
}

std::wstring TaskbarBackend::BuildStateJson() {
    std::unordered_set<std::wstring> iconOnly, showSet, stackSet, separateSet, autoStackSet;
    LoadRules(iconOnly, showSet, stackSet, separateSet, autoStackSet);

    // Load aliases.dat (UTF-16LE '\0'-separated triplets: key, processKey, windowCount)
    // Note: some entries may have empty strings; split preserving empty tokens!
    std::unordered_map<std::wstring, std::pair<std::wstring, int>> aliases;
    std::unordered_map<std::wstring, std::wstring> procToId;
    {
        std::ifstream af(profileDir_ + L"\\aliases.dat", std::ios::binary);
        if (af.is_open()) {
            std::string raw((std::istreambuf_iterator<char>(af)), std::istreambuf_iterator<char>());
            size_t wc = raw.size() / sizeof(wchar_t);
            const auto* wp = reinterpret_cast<const wchar_t*>(raw.data());
            std::vector<std::wstring> toks;
            size_t st = 0;
            for (size_t i = 0; i < wc; ++i) {
                if (wp[i] == L'\0') {
                    toks.emplace_back(wp + st, i - st);
                    st = i + 1;
                }
            }
            for (size_t i = 0; i + 2 < toks.size(); i += 3) {
                std::wstring k = ToLower(toks[i]);
                std::wstring p = ToLower(toks[i + 1]);
                int cnt = _wtoi(toks[i + 2].c_str());
                if (!k.empty()) {
                    aliases[k] = {toks[i + 1], cnt};
                    if (k.rfind(L"id:", 0) == 0 && p.rfind(L"path:", 0) == 0) {
                        // Prefer an id: that already has a rule in rules.dat, otherwise keep first
                        if (!procToId.count(p) || iconOnly.count(k) || stackSet.count(k) || separateSet.count(k)) {
                            procToId[p] = toks[i];
                        }
                    }
                }
            }
        }
    }

    auto resolveRuleState = [&](TaskbarItem& it) {
        std::wstring lowId = ToLower(it.identity);
        // Reverse-map path:... to id:... using aliases.dat when EnumLiveItems only saw Window: 0x...
        if (lowId.rfind(L"path:", 0) == 0) {
            auto pit = procToId.find(lowId);
            if (pit != procToId.end()) {
                it.processKey = it.identity;
                it.identity = pit->second;
                lowId = ToLower(it.identity);
            }
        }
        auto ait = aliases.find(lowId);
        if (ait != aliases.end()) {
            if (it.processKey.empty() || it.processKey.rfind(L"path:", 0) != 0) {
                it.processKey = ait->second.first;
            }
            if (it.section == L"live" && ait->second.second > it.windows) {
                it.windows = ait->second.second;
            }
        }
        std::wstring lowProc = ToLower(it.processKey);
        if (!lowProc.empty() && lowProc.rfind(L"path:", 0) != 0 && lowProc.rfind(L"id:", 0) != 0) {
            if (lowProc.find(L":\\") != std::wstring::npos) lowProc = L"path:" + lowProc;
        }
        // Unified rule matching with mod/taskbar-label-picker.wh.cpp:
        // if either id: or path: enables icon-only / stack, it takes effect.
        it.iconOnly = (iconOnly.count(lowId) > 0) || (!lowProc.empty() && iconOnly.count(lowProc) > 0);
        if (stackSet.count(lowId) > 0 || (!lowProc.empty() && stackSet.count(lowProc) > 0)) {
            it.stack = L"stack";
        } else if (separateSet.count(lowId) > 0 || (!lowProc.empty() && separateSet.count(lowProc) > 0)) {
            it.stack = L"separate";
        } else {
            it.stack.clear();
        }
    };

    // Preload history entries first so live items with Appid-only AutomationId can reuse icons after explorer restarts.
    struct HistEntry { TaskbarItem item; long long lastSeen = 0; };
    std::vector<HistEntry> rawHist;
    std::unordered_map<std::wstring, std::wstring> iconFallback;
    std::wstring histDir = profileDir_ + L"\\history";
    SHCreateDirectoryExW(nullptr, histDir.c_str(), nullptr);
    {
        WIN32_FIND_DATAW fd{};
        HANDLE hFind = FindFirstFileW((histDir + L"\\*.entry").c_str(), &fd);
        if (hFind != INVALID_HANDLE_VALUE) {
            do {
                if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) continue;
                std::ifstream f(histDir + L"\\" + fd.cFileName, std::ios::binary);
                if (!f.is_open()) continue;
                std::string line;
                if (std::getline(f, line)) {
                    if (!line.empty() && line.back() == '\r') line.pop_back();
                    std::vector<std::string> parts;
                    size_t start = 0;
                    for (size_t i = 0; i <= line.size(); ++i) {
                        if (i == line.size() || line[i] == '\t') {
                            parts.push_back(line.substr(start, i - start));
                            start = i + 1;
                        }
                    }
                    if (parts.size() >= 5) {
                        std::wstring id = Base64DecodeUtf8(parts[1]);
                        if (!id.empty()) {
                            HistEntry he{};
                            he.item.section = L"history";
                            he.item.title = Base64DecodeUtf8(parts[0]);
                            he.item.identity = id;
                            he.item.processKey = Base64DecodeUtf8(parts[2]);
                            he.item.iconBase64 = Utf8ToWide(parts[3]);
                            he.item.windows = 0;
                            // Also populate procToId from history entries so path-only live items map back to id: rules (e.g. MSEdge/Chrome).
                            {
                                std::wstring hk = ToLower(he.item.identity);
                                std::wstring hp = ToLower(he.item.processKey);
                                if (!hp.empty() && hp.rfind(L"path:", 0) != 0 && hp.find(L":\\") != std::wstring::npos) {
                                    hp = L"path:" + hp;
                                }
                                if (hk.rfind(L"id:", 0) == 0 && hp.rfind(L"path:", 0) == 0) {
                                    if (!procToId.count(hp) || iconOnly.count(hk) || stackSet.count(hk) || separateSet.count(hk)) {
                                        procToId[hp] = he.item.identity;
                                    }
                                }
                            }
                            resolveRuleState(he.item);
                            he.lastSeen = _atoi64(parts[4].c_str());
                            if (!he.item.iconBase64.empty()) {
                                iconFallback[ToLower(he.item.identity)] = he.item.iconBase64;
                                if (!he.item.processKey.empty()) {
                                    iconFallback[ToLower(he.item.processKey)] = he.item.iconBase64;
                                }
                            }
                            rawHist.push_back(std::move(he));
                        }
                    }
                }
            } while (FindNextFileW(hFind, &fd));
            FindClose(hFind);
        }
    }

    auto items = EnumLiveItems();
    std::unordered_set<std::wstring> seen;
    const long long nowMs = CurrentUnixMs();

    for (auto& it : items) {
        resolveRuleState(it);
        std::wstring lowId = ToLower(it.identity);
        std::wstring lowProc = ToLower(it.processKey);
        if (it.iconBase64.empty()) {
            // Try extracting icon from resolved exe path (e.g. from aliases.dat for Appid-only pinned buttons).
            std::wstring exePath = it.processKey;
            if (exePath.rfind(L"path:", 0) == 0 || exePath.rfind(L"PATH:", 0) == 0) {
                exePath = exePath.substr(5);
            }
            if (exePath.find(L":\\") != std::wstring::npos) {
                it.iconBase64 = ExtractAppIconBase64(nullptr, exePath, lowId);
            }
            if (it.iconBase64.empty()) {
                auto fit = iconFallback.find(lowId);
                if (fit == iconFallback.end() && !lowProc.empty()) fit = iconFallback.find(lowProc);
                if (fit != iconFallback.end()) it.iconBase64 = fit->second;
            }
        }
        seen.insert(lowId);
        if (!lowProc.empty()) seen.insert(lowProc);

        // Persist/refresh live taskbar item into history/<SHA256(lowId)>.entry with latest LastSeenUnixMs
        bool shouldWrite = false;
        {
            std::lock_guard<std::mutex> lk(g_histWriteMutex);
            auto prev = g_lastHistWriteMs.find(lowId);
            if (prev == g_lastHistWriteMs.end() || (nowMs - prev->second) >= 15000) {
                g_lastHistWriteMs[lowId] = nowMs;
                shouldWrite = true;
            }
        }
        if (shouldWrite) {
            std::wstring hashName = Sha256HexUpper(lowId);
            if (!hashName.empty()) {
                std::wstring entryPath = histDir + L"\\" + hashName + L".entry";
                std::wstring tmpPath = entryPath + L".tmp";
                std::string line = Base64EncodeUtf8(it.title) + "\t" +
                                   Base64EncodeUtf8(it.identity) + "\t" +
                                   Base64EncodeUtf8(it.processKey) + "\t" +
                                   WideToUtf8(it.iconBase64) + "\t" +
                                   std::to_string(nowMs) + "\n";
                HANDLE hf = CreateFileW(tmpPath.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
                if (hf != INVALID_HANDLE_VALUE) {
                    DWORD w = 0;
                    WriteFile(hf, line.data(), static_cast<DWORD>(line.size()), &w, nullptr);
                    CloseHandle(hf);
                    MoveFileExW(tmpPath.c_str(), entryPath.c_str(), MOVEFILE_REPLACE_EXISTING);
                }
            }
        }
    }

    std::sort(rawHist.begin(), rawHist.end(), [](const HistEntry& a, const HistEntry& b) {
        if (a.lastSeen != b.lastSeen) return a.lastSeen > b.lastSeen;
        return a.item.title < b.item.title;
    });
    for (auto& he : rawHist) {
        std::wstring low = ToLower(he.item.identity);
        if (seen.count(low)) continue;
        seen.insert(low);
        if (!he.item.processKey.empty()) seen.insert(ToLower(he.item.processKey));
        items.push_back(std::move(he.item));
    }

    // Add remaining saved rules not in live or history
    std::unordered_set<std::wstring> allSaved;
    allSaved.insert(iconOnly.begin(), iconOnly.end());
    allSaved.insert(stackSet.begin(), stackSet.end());
    allSaved.insert(separateSet.begin(), separateSet.end());
    for (const auto& low : allSaved) {
        if (seen.count(low)) continue;
        TaskbarItem it{};
        it.section = L"saved";
        it.identity = low;
        std::wstring display = low;
        if (display.rfind(L"path:", 0) == 0) display = PathFindFileNameW(display.c_str() + 5);
        else if (display.rfind(L"id:", 0) == 0) display = display.substr(3);
        it.title = display;
        it.processKey = low;
        it.windows = 0;
        it.iconOnly = iconOnly.count(low) > 0;
        if (stackSet.count(low) > 0) it.stack = L"stack";
        else if (separateSet.count(low) > 0) it.stack = L"separate";
        items.push_back(std::move(it));
    }

    std::wstring theme = ReadSmallFile(profileDir_ + L"\\theme.dat", L"system");
    std::wstring rawAutoNew = ReadSmallFile(profileDir_ + L"\\auto-new.dat", L"0");
    std::wstring autoNew = (rawAutoNew == L"1" || rawAutoNew == L"icon_stack") ? L"icon_stack" : L"keep";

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

void TaskbarBackend::ApplyRuleChange(const std::wstring& identity, const std::wstring& processKey, const std::wstring& field, bool value) {
    std::unordered_set<std::wstring> iconOnly, showSet, stackSet, separateSet, autoStackSet;
    LoadRules(iconOnly, showSet, stackSet, separateSet, autoStackSet);
    std::wstring lowId = ToLower(identity);
    std::wstring lowProc = ToLower(processKey);
    if (!lowProc.empty() && lowProc.rfind(L"path:", 0) != 0 && lowProc.rfind(L"id:", 0) != 0) {
        if (lowProc.find(L":\\") != std::wstring::npos) lowProc = L"path:" + lowProc;
    }

    // Collect related alias keys sharing the same process path (e.g. Chrome / Edge multi-profile AppIDs)
    // so disabling icon-only or stack cleanly clears sibling rules instead of leaving stale keys active.
    std::vector<std::wstring> relatedKeys;
    relatedKeys.push_back(lowId);
    if (!lowProc.empty() && lowProc != lowId) relatedKeys.push_back(lowProc);
    {
        std::ifstream af(profileDir_ + L"\\aliases.dat", std::ios::binary);
        if (af.is_open()) {
            std::string raw((std::istreambuf_iterator<char>(af)), std::istreambuf_iterator<char>());
            size_t wc = raw.size() / sizeof(wchar_t);
            const auto* wp = reinterpret_cast<const wchar_t*>(raw.data());
            std::vector<std::wstring> toks;
            size_t st = 0;
            for (size_t i = 0; i < wc; ++i) {
                if (wp[i] == L'\0') {
                    toks.emplace_back(wp + st, i - st);
                    st = i + 1;
                }
            }
            // First find canonical path: for lowId if lowProc wasn't a path:
            std::wstring canonPath = (lowProc.rfind(L"path:", 0) == 0) ? lowProc : std::wstring{};
            if (canonPath.empty()) {
                for (size_t i = 0; i + 2 < toks.size(); i += 3) {
                    if (ToLower(toks[i]) == lowId) {
                        std::wstring p = ToLower(toks[i + 1]);
                        if (p.rfind(L"path:", 0) == 0) {
                            canonPath = p;
                            relatedKeys.push_back(canonPath);
                            break;
                        }
                    }
                }
            }
            if (!canonPath.empty()) {
                for (size_t i = 0; i + 2 < toks.size(); i += 3) {
                    std::wstring k = ToLower(toks[i]);
                    std::wstring p = ToLower(toks[i + 1]);
                    if (p == canonPath && k.rfind(L"id:", 0) == 0) {
                        if (std::find(relatedKeys.begin(), relatedKeys.end(), k) == relatedKeys.end()) {
                            relatedKeys.push_back(k);
                        }
                    }
                }
            }
        }
        // Also collect sibling keys from history/*.entry sharing the same process path (handles stale id: rules when aliases.dat is incomplete).
        std::wstring histDir = profileDir_ + L"\\history";
        std::wstring canonPath = (lowProc.rfind(L"path:", 0) == 0) ? lowProc : std::wstring{};
        for (const auto& rk : relatedKeys) {
            if (rk.rfind(L"path:", 0) == 0) { canonPath = rk; break; }
        }
        WIN32_FIND_DATAW fd{};
        HANDLE hFind = FindFirstFileW((histDir + L"\\*.entry").c_str(), &fd);
        if (hFind != INVALID_HANDLE_VALUE) {
            std::vector<std::pair<std::wstring, std::wstring>> histPairs;
            do {
                if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) continue;
                std::ifstream hf(histDir + L"\\" + fd.cFileName, std::ios::binary);
                std::string line;
                if (hf.is_open() && std::getline(hf, line)) {
                    std::vector<std::string> parts;
                    size_t st = 0;
                    for (size_t i = 0; i <= line.size(); ++i) {
                        if (i == line.size() || line[i] == '\t') {
                            parts.push_back(line.substr(st, i - st));
                            st = i + 1;
                        }
                    }
                    if (parts.size() >= 3) {
                        std::wstring hid = ToLower(Base64DecodeUtf8(parts[1]));
                        std::wstring hproc = ToLower(Base64DecodeUtf8(parts[2]));
                        if (!hproc.empty() && hproc.rfind(L"path:", 0) != 0 && hproc.find(L":\\") != std::wstring::npos) {
                            hproc = L"path:" + hproc;
                        }
                        if (!hid.empty() && !hproc.empty()) {
                            if (canonPath.empty() && hid == lowId && hproc.rfind(L"path:", 0) == 0) {
                                canonPath = hproc;
                                if (std::find(relatedKeys.begin(), relatedKeys.end(), canonPath) == relatedKeys.end()) {
                                    relatedKeys.push_back(canonPath);
                                }
                            }
                            histPairs.emplace_back(std::move(hid), std::move(hproc));
                        }
                    }
                }
            } while (FindNextFileW(hFind, &fd));
            FindClose(hFind);
            if (!canonPath.empty()) {
                for (const auto& [hid, hproc] : histPairs) {
                    if (hproc == canonPath && std::find(relatedKeys.begin(), relatedKeys.end(), hid) == relatedKeys.end()) {
                        relatedKeys.push_back(hid);
                    }
                }
            }
        }
    }

    if (field == L"icon") {
        if (value) {
            for (const auto& k : relatedKeys) showSet.erase(k);
            iconOnly.insert(lowId);
            if (!stackSet.count(lowId) && (lowProc.empty() || !stackSet.count(lowProc))) {
                stackSet.insert(lowId);
                for (const auto& k : relatedKeys) separateSet.erase(k);
                autoStackSet.insert(lowId);
            }
        } else {
            for (const auto& k : relatedKeys) iconOnly.erase(k);
            showSet.insert(lowId);
            for (const auto& k : relatedKeys) {
                if (autoStackSet.count(k)) {
                    stackSet.erase(k);
                    autoStackSet.erase(k);
                }
            }
        }
    } else if (field == L"stack") {
        for (const auto& k : relatedKeys) autoStackSet.erase(k);
        if (value) {
            stackSet.insert(lowId);
            for (const auto& k : relatedKeys) separateSet.erase(k);
        } else {
            for (const auto& k : relatedKeys) stackSet.erase(k);
            separateSet.insert(lowId);
        }
    }
    SaveRules(iconOnly, showSet, stackSet, separateSet, autoStackSet);
}

void TaskbarBackend::ClearIdentities(const std::vector<std::wstring>& identities) {
    std::unordered_set<std::wstring> iconOnly, showSet, stackSet, separateSet, autoStackSet;
    LoadRules(iconOnly, showSet, stackSet, separateSet, autoStackSet);
    for (const auto& id : identities) {
        std::wstring low = ToLower(id);
        iconOnly.erase(low);
        showSet.erase(low);
        stackSet.erase(low);
        separateSet.erase(low);
        autoStackSet.erase(low);
    }
    SaveRules(iconOnly, showSet, stackSet, separateSet, autoStackSet);
}

void TaskbarBackend::HandleWebMessage(const std::wstring& json, HWND mainWindow) {
    std::wstring cmd = ExtractJsonString(json, L"cmd");
    if (cmd == L"setRule") {
        ApplyRuleChange(ExtractJsonString(json, L"identity"),
                        ExtractJsonString(json, L"processKey"),
                        ExtractJsonString(json, L"field"),
                        ExtractJsonBool(json, L"value"));
    } else if (cmd == L"batchSet") {
        auto ids = ExtractJsonStringArray(json, L"identities");
        std::wstring field = ExtractJsonString(json, L"field");
        bool val = ExtractJsonBool(json, L"value");
        for (const auto& id : ids) ApplyRuleChange(id, L"", field, val);
    } else if (cmd == L"clearItems") {
        ClearIdentities(ExtractJsonStringArray(json, L"identities"));
    } else if (cmd == L"setTheme") {
        WriteSmallFile(profileDir_ + L"\\theme.dat", ExtractJsonString(json, L"value"));
    } else if (cmd == L"setAutoNew") {
        std::wstring v = ExtractJsonString(json, L"value");
        WriteSmallFile(profileDir_ + L"\\auto-new.dat", (v == L"icon_stack" || v == L"1") ? L"1" : L"0");
    } else if (cmd == L"setStartup") {
        SetStartupEnabled(ExtractJsonBool(json, L"value"));
    } else if (cmd == L"openReleases") {
        ShellExecuteW(nullptr, L"open", L"https://github.com/Cormor/TaskbarLabelPicker/releases", nullptr, nullptr, SW_SHOWNORMAL);
    } else if (cmd == L"cleanupAndExit") {
        CleanupRuntimeAndStartup();
        PostMessageW(mainWindow, WM_USER + 99, 0, 0);
    }
}
