#include "taskbar_backend.h"
#include "updater.h"

#include <appmodel.h>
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
#include <cwctype>
#include <map>
#include <mutex>
#include <unordered_map>

#pragma comment(lib, "shell32.lib")
#pragma comment(lib, "shlwapi.lib")
#pragma comment(lib, "setupapi.lib")
#pragma comment(lib, "ole32.lib")
#pragma comment(lib, "oleaut32.lib")
#pragma comment(lib, "crypt32.lib")
#pragma comment(lib, "windowscodecs.lib")
#pragma comment(lib, "version.lib")

namespace {

constexpr wchar_t kTrayProperty[] = L"Lixing.TaskbarLabelPicker.Active.1";
constexpr wchar_t kSettingsMutex[] = L"Local\\Lixing.TaskbarLabelPicker.Settings";
constexpr wchar_t kHistoryMutex[] = L"Local\\Lixing.TaskbarLabelPicker.History";
constexpr int kResHookDll = 101;
constexpr size_t kMaxApps = 500;

std::mutex g_iconCacheMutex;
std::unordered_map<std::wstring, std::wstring> g_iconCache;
std::mutex g_histWriteMutex;
std::unordered_map<std::wstring, long long> g_lastHistWriteMs;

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

std::wstring ToUpper(std::wstring s) {
    std::transform(s.begin(), s.end(), s.begin(), [](wchar_t c) { return towupper(c); });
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

std::string Base64EncodeUtf8(const std::wstring& s) {
    std::string u8 = WideToUtf8(s);
    if (u8.empty()) return {};
    return WideToUtf8(Base64Encode(reinterpret_cast<const BYTE*>(u8.data()), static_cast<DWORD>(u8.size())));
}

std::wstring Base64DecodeUtf8(const std::string& b64) {
    if (b64.empty()) return {};
    DWORD binLen = 0;
    if (!CryptStringToBinaryA(b64.c_str(), static_cast<DWORD>(b64.size()), CRYPT_STRING_BASE64, nullptr, &binLen, nullptr, nullptr)) return {};
    std::string bin(binLen, '\0');
    if (!CryptStringToBinaryA(b64.c_str(), static_cast<DWORD>(b64.size()), CRYPT_STRING_BASE64, reinterpret_cast<BYTE*>(bin.data()), &binLen, nullptr, nullptr)) return {};
    bin.resize(binLen);
    return Utf8ToWide(bin);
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

long long CurrentUnixMs() {
    FILETIME ft{};
    GetSystemTimeAsFileTime(&ft);
    ULARGE_INTEGER uli{};
    uli.LowPart = ft.dwLowDateTime;
    uli.HighPart = ft.dwHighDateTime;
    constexpr unsigned long long kEpochDiff = 116444736000000000ULL;
    return static_cast<long long>((uli.QuadPart - kEpochDiff) / 10000ULL);
}

std::wstring NormalizePathKey(const std::wstring& raw) {
    if (raw.empty()) return {};
    std::wstring low = ToLower(raw);
    if (low.rfind(L"path:", 0) == 0) return low;
    if (low.rfind(L"id:", 0) == 0) return low;
    if (low.find(L":\\") != std::wstring::npos) return L"path:" + low;
    return {};
}

std::wstring StripPathPrefix(const std::wstring& key) {
    if (key.size() > 5 && _wcsnicmp(key.c_str(), L"path:", 5) == 0) return key.substr(5);
    return key;
}

std::wstring StripIdPrefix(const std::wstring& key) {
    if (key.size() > 3 && _wcsnicmp(key.c_str(), L"id:", 3) == 0) return key.substr(3);
    return key;
}

// Parse a JSON string literal starting at `quotePos` (which points to opening '"').
// Advances `nextPos` to the character immediately after the closing '"'.
bool ParseJsonStringLiteral(const std::wstring& json, size_t quotePos, std::wstring& out, size_t& nextPos) {
    if (quotePos >= json.size() || json[quotePos] != L'"') return false;
    out.clear();
    size_t i = quotePos + 1;
    while (i < json.size()) {
        wchar_t c = json[i++];
        if (c == L'"') {
            nextPos = i;
            return true;
        }
        if (c == L'\\' && i < json.size()) {
            wchar_t e = json[i++];
            switch (e) {
                case L'"': out.push_back(L'"'); break;
                case L'\\': out.push_back(L'\\'); break;
                case L'/': out.push_back(L'/'); break;
                case L'b': out.push_back(L'\b'); break;
                case L'f': out.push_back(L'\f'); break;
                case L'n': out.push_back(L'\n'); break;
                case L'r': out.push_back(L'\r'); break;
                case L't': out.push_back(L'\t'); break;
                case L'u':
                    if (i + 4 <= json.size()) {
                        unsigned int code = 0;
                        bool valid = true;
                        for (int k = 0; k < 4; ++k) {
                            wchar_t h = json[i + k];
                            code <<= 4;
                            if (h >= L'0' && h <= L'9') code |= (h - L'0');
                            else if (h >= L'a' && h <= L'f') code |= (h - L'a' + 10);
                            else if (h >= L'A' && h <= L'F') code |= (h - L'A' + 10);
                            else { valid = false; break; }
                        }
                        if (valid) {
                            out.push_back(static_cast<wchar_t>(code));
                            i += 4;
                        }
                    }
                    break;
                default:
                    out.push_back(e);
                    break;
            }
        } else {
            out.push_back(c);
        }
    }
    return false;
}

// Find top-level JSON key value start position (skipping string contents accurately).
bool FindJsonValueStart(const std::wstring& json, const std::wstring& targetKey, size_t& valuePos) {
    size_t i = 0;
    int depth = 0;
    while (i < json.size()) {
        wchar_t c = json[i];
        if (c == L'{') {
            ++depth;
            ++i;
        } else if (c == L'}') {
            --depth;
            ++i;
        } else if (c == L'"') {
            std::wstring str;
            size_t after = i;
            if (!ParseJsonStringLiteral(json, i, str, after)) return false;
            size_t p = after;
            while (p < json.size() && iswspace(json[p])) ++p;
            if (depth == 1 && p < json.size() && json[p] == L':' && str == targetKey) {
                ++p;
                while (p < json.size() && iswspace(json[p])) ++p;
                valuePos = p;
                return true;
            }
            i = after;
        } else {
            ++i;
        }
    }
    return false;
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

std::wstring ExtractAppIconBase64(HWND hwnd, const std::wstring& exePath, const std::wstring& appId, const std::wstring& cacheKey) {
    {
        std::lock_guard<std::mutex> lk(g_iconCacheMutex);
        auto it = g_iconCache.find(cacheKey);
        if (it != g_iconCache.end()) return it->second;
    }

    HICON hIcon = nullptr;
    bool owned = false;
    if (hwnd) {
        DWORD_PTR res = 0;
        if (SendMessageTimeoutW(hwnd, WM_GETICON, ICON_BIG, 0, SMTO_ABORTIFHUNG, 60, &res) && res) {
            hIcon = reinterpret_cast<HICON>(res);
        }
        if (!hIcon && SendMessageTimeoutW(hwnd, WM_GETICON, ICON_SMALL2, 0, SMTO_ABORTIFHUNG, 60, &res) && res) {
            hIcon = reinterpret_cast<HICON>(res);
        }
        if (!hIcon) hIcon = reinterpret_cast<HICON>(GetClassLongPtrW(hwnd, GCLP_HICON));
        if (!hIcon) hIcon = reinterpret_cast<HICON>(GetClassLongPtrW(hwnd, GCLP_HICONSM));
    }
    // Layer 2: shell:AppsFolder\<appId> (works for UWP, MSIX, and pinned AppID buttons without needing an HWND or exe path)
    if (!hIcon && !appId.empty() && _wcsnicmp(appId.c_str(), L"*PID", 4) != 0) {
        std::wstring shellPath = L"shell:AppsFolder\\" + appId;
        PIDLIST_ABSOLUTE pidl = nullptr;
        if (SUCCEEDED(SHParseDisplayName(shellPath.c_str(), nullptr, &pidl, 0, nullptr)) && pidl) {
            SHFILEINFOW sfi{};
            if (SHGetFileInfoW(reinterpret_cast<LPCWSTR>(pidl), 0, &sfi, sizeof(sfi), SHGFI_PIDL | SHGFI_ICON | SHGFI_LARGEICON) && sfi.hIcon) {
                hIcon = sfi.hIcon;
                owned = true;
            }
            CoTaskMemFree(pidl);
        }
    }
    // Layer 3: direct executable file icon
    if (!hIcon && !exePath.empty()) {
        std::wstring cleanExe = StripPathPrefix(exePath);
        if (cleanExe.find(L":\\") != std::wstring::npos) {
            SHFILEINFOW sfi{};
            if (SHGetFileInfoW(cleanExe.c_str(), 0, &sfi, sizeof(sfi), SHGFI_ICON | SHGFI_LARGEICON) && sfi.hIcon) {
                hIcon = sfi.hIcon;
                owned = true;
            }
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

std::wstring GetProcessPathFromPid(DWORD pid) {
    if (!pid) return {};
    HANDLE h = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
    if (!h) return {};
    wchar_t buf[32768]{};
    DWORD len = ARRAYSIZE(buf);
    std::wstring res;
    if (QueryFullProcessImageNameW(h, 0, buf, &len)) res.assign(buf, len);
    CloseHandle(h);
    return res;
}

std::wstring GetProcessAumidFromPid(DWORD pid) {
    if (!pid) return {};
    HANDLE h = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
    if (!h) return {};
    std::wstring res;
    using FnGetAumid = LONG(WINAPI*)(HANDLE, UINT32*, PWSTR);
    static auto fn = reinterpret_cast<FnGetAumid>(GetProcAddress(GetModuleHandleW(L"kernel32.dll"), "GetApplicationUserModelId"));
    if (fn) {
        UINT32 len = 0;
        if (fn(h, &len, nullptr) == ERROR_INSUFFICIENT_BUFFER && len > 1 && len < 512) {
            std::wstring buf(len, L'\0');
            if (fn(h, &len, buf.data()) == ERROR_SUCCESS) {
                while (!buf.empty() && buf.back() == L'\0') buf.pop_back();
                res = std::move(buf);
            }
        }
    }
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

// Clean application display name for history entries (matches TaskbarBridge.cs AppDisplayName)
std::wstring AppDisplayName(const std::wstring& identity, const std::wstring& processKey, const std::wstring& fallbackTitle) {
    if (_wcsicmp(identity.c_str(), L"id:Microsoft.Windows.Explorer") == 0) return L"文件资源管理器";
    std::wstring exe = StripPathPrefix(processKey);
    if (exe.find(L":\\") != std::wstring::npos) {
        DWORD handle = 0;
        DWORD verSize = GetFileVersionInfoSizeW(exe.c_str(), &handle);
        if (verSize > 0) {
            std::vector<BYTE> buf(verSize);
            if (GetFileVersionInfoW(exe.c_str(), handle, verSize, buf.data())) {
                struct LangCodePage { WORD lang; WORD codePage; };
                LangCodePage* trans = nullptr;
                UINT transLen = 0;
                std::vector<std::wstring> locales;
                if (VerQueryValueW(buf.data(), L"\\VarFileInfo\\Translation", reinterpret_cast<LPVOID*>(&trans), &transLen) &&
                    trans && transLen >= sizeof(LangCodePage)) {
                    wchar_t loc[16]{};
                    swprintf_s(loc, L"%04x%04x", trans[0].lang, trans[0].codePage);
                    locales.push_back(loc);
                }
                locales.push_back(L"080404b0");
                locales.push_back(L"040904b0");
                for (const wchar_t* field : {L"FileDescription", L"ProductName"}) {
                    for (const auto& loc : locales) {
                        std::wstring query = L"\\StringFileInfo\\" + loc + L"\\" + field;
                        wchar_t* val = nullptr;
                        UINT valLen = 0;
                        if (VerQueryValueW(buf.data(), query.c_str(), reinterpret_cast<LPVOID*>(&val), &valLen) && val && valLen > 1) {
                            std::wstring s(val);
                            while (!s.empty() && iswspace(s.front())) s.erase(s.begin());
                            while (!s.empty() && iswspace(s.back())) s.pop_back();
                            if (!s.empty()) return s;
                        }
                    }
                }
            }
        }
        const wchar_t* fn = PathFindFileNameW(exe.c_str());
        if (fn && *fn) {
            std::wstring stem(fn);
            auto dot = stem.rfind(L'.');
            if (dot != std::wstring::npos && dot > 0) stem.resize(dot);
            if (!stem.empty()) return stem;
        }
    }
    if (!fallbackTitle.empty()) return fallbackTitle;
    auto colon = identity.find(L':');
    std::wstring tail = (colon != std::wstring::npos) ? identity.substr(colon + 1) : identity;
    auto slash = tail.rfind(L'\\');
    return (slash != std::wstring::npos) ? tail.substr(slash + 1) : tail;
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

struct MutexGuard {
    HANDLE h = nullptr;
    explicit MutexGuard(const wchar_t* name) {
        h = CreateMutexW(nullptr, FALSE, name);
        if (h) WaitForSingleObject(h, 2500);
    }
    ~MutexGuard() {
        if (h) {
            ReleaseMutex(h);
            CloseHandle(h);
        }
    }
};

struct HistoryRow {
    TaskbarItem item;
    long long lastSeen = 0;
    std::wstring filePath;
};

std::string ReadWholeFileBytes(const std::wstring& path) {
    HANDLE hf = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                            nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (hf == INVALID_HANDLE_VALUE) return {};
    LARGE_INTEGER sz{};
    std::string raw;
    if (GetFileSizeEx(hf, &sz) && sz.QuadPart > 0 && sz.QuadPart <= 16 * 1024 * 1024) {
        raw.resize(static_cast<size_t>(sz.QuadPart));
        DWORD rd = 0;
        if (!ReadFile(hf, raw.data(), static_cast<DWORD>(raw.size()), &rd, nullptr)) raw.clear();
        else raw.resize(rd);
    }
    CloseHandle(hf);
    return raw;
}

bool ReadHistoryFile(const std::wstring& path, HistoryRow& out) {
    std::string raw = ReadWholeFileBytes(path);
    if (raw.empty()) return false;
    auto nl = raw.find('\n');
    std::string line = (nl != std::string::npos) ? raw.substr(0, nl) : raw;
    if (!line.empty() && line.back() == '\r') line.pop_back();
    std::vector<std::string> parts;
    size_t start = 0;
    for (size_t i = 0; i <= line.size(); ++i) {
        if (i == line.size() || line[i] == '\t') {
            parts.push_back(line.substr(start, i - start));
            start = i + 1;
        }
    }
    if (parts.size() < 5) return false;
    std::wstring id = Base64DecodeUtf8(parts[1]);
    if (!TaskbarBackend::IsStableKey(id)) return false;
    out.item.section = L"history";
    out.item.title = Base64DecodeUtf8(parts[0]);
    out.item.identity = id;
    out.item.processKey = Base64DecodeUtf8(parts[2]);
    out.item.iconBase64 = Utf8ToWide(parts[3]);
    out.item.windows = 0;
    out.lastSeen = _atoi64(parts[4].c_str());
    out.filePath = path;
    return true;
}

void WriteHistoryFile(const std::wstring& histDir, const std::wstring& title, const std::wstring& identity,
                      const std::wstring& processKey, const std::wstring& iconBase64, long long lastSeenMs) {
    if (!TaskbarBackend::IsStableKey(identity)) return;
    std::wstring canonicalHash = TaskbarBackend::HistoryHashUpper(identity);
    if (canonicalHash.empty()) return;
    std::wstring entryPath = histDir + L"\\" + canonicalHash + L".entry";
    std::wstring tmpPath = entryPath + L".tmp";
    std::string line = Base64EncodeUtf8(title) + "\t" +
                       Base64EncodeUtf8(identity) + "\t" +
                       Base64EncodeUtf8(processKey) + "\t" +
                       WideToUtf8(iconBase64) + "\t" +
                       std::to_string(lastSeenMs) + "\n";
    HANDLE hf = CreateFileW(tmpPath.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (hf != INVALID_HANDLE_VALUE) {
        DWORD w = 0;
        WriteFile(hf, line.data(), static_cast<DWORD>(line.size()), &w, nullptr);
        CloseHandle(hf);
        MoveFileExW(tmpPath.c_str(), entryPath.c_str(), MOVEFILE_REPLACE_EXISTING);
    }
    // Auto-clean legacy lowercase-hash duplicate entry written by earlier v0.2.x builds.
    std::wstring legacyLowerHash = Sha256HexUpper(ToLower(identity));
    if (!legacyLowerHash.empty() && legacyLowerHash != canonicalHash) {
        DeleteFileW((histDir + L"\\" + legacyLowerHash + L".entry").c_str());
    }
}

bool HasExplicitRule(const RuleSet& rules, const std::wstring& key) {
    if (key.empty()) return false;
    std::wstring low = ToLower(key);
    return rules.iconOnly.count(low) > 0 || rules.showSet.count(low) > 0 ||
           rules.stackSet.count(low) > 0 || rules.separateSet.count(low) > 0;
}

}  // namespace

// ---- Static testable utilities ----

std::wstring TaskbarBackend::JsonEscape(const std::wstring& s) {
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

std::wstring TaskbarBackend::ExtractJsonString(const std::wstring& json, const std::wstring& key) {
    size_t pos = 0;
    if (!FindJsonValueStart(json, key, pos)) return {};
    std::wstring val;
    size_t after = pos;
    if (ParseJsonStringLiteral(json, pos, val, after)) return val;
    return {};
}

bool TaskbarBackend::ExtractJsonBool(const std::wstring& json, const std::wstring& key, bool fallback) {
    size_t pos = 0;
    if (!FindJsonValueStart(json, key, pos)) return fallback;
    if (json.compare(pos, 4, L"true") == 0) return true;
    if (json.compare(pos, 5, L"false") == 0) return false;
    return fallback;
}

std::vector<std::wstring> TaskbarBackend::ExtractJsonStringArray(const std::wstring& json, const std::wstring& key) {
    std::vector<std::wstring> out;
    size_t pos = 0;
    if (!FindJsonValueStart(json, key, pos) || pos >= json.size() || json[pos] != L'[') return out;
    size_t i = pos + 1;
    while (i < json.size()) {
        while (i < json.size() && (iswspace(json[i]) || json[i] == L',')) ++i;
        if (i >= json.size() || json[i] == L']') break;
        if (json[i] == L'"') {
            std::wstring s;
            size_t after = i;
            if (!ParseJsonStringLiteral(json, i, s, after)) break;
            if (!s.empty()) out.push_back(std::move(s));
            i = after;
        } else {
            ++i;
        }
    }
    return out;
}

bool TaskbarBackend::IsStableKey(const std::wstring& key) {
    if (key.empty() || key.find(L'\0') != std::wstring::npos) return false;
    bool isId = key.size() > 3 && _wcsnicmp(key.c_str(), L"id:", 3) == 0;
    bool isPath = key.size() > 5 && _wcsnicmp(key.c_str(), L"path:", 5) == 0;
    if (!isId && !isPath) return false;
    if (isId && key.size() >= 7 && _wcsnicmp(key.c_str(), L"id:*PID", 7) == 0) return false;
    return true;
}

std::wstring TaskbarBackend::HistoryHashUpper(const std::wstring& identity) {
    if (identity.empty()) return {};
    return Sha256HexUpper(ToUpper(identity));
}

bool TaskbarBackend::DecodeAutoStackRule(const std::wstring& raw, AutoStackEntry& out) {
    if (raw.rfind(L"auto-stack:", 0) != 0) return false;
    std::wstring body = raw.substr(11);
    auto c1 = body.find(L':');
    auto c2 = (c1 != std::wstring::npos) ? body.find(L':', c1 + 1) : std::wstring::npos;
    if (c1 != std::wstring::npos && c2 != std::wstring::npos) {
        std::wstring flag = body.substr(c2 + 1);
        if (flag == L"0" || flag == L"-") {
            std::wstring iconKey = Base64DecodeUtf8(WideToUtf8(body.substr(0, c1)));
            std::wstring stackKey = Base64DecodeUtf8(WideToUtf8(body.substr(c1 + 1, c2 - c1 - 1)));
            if (IsStableKey(iconKey) && IsStableKey(stackKey)) {
                out.iconKey = ToLower(iconKey);
                out.stackKey = ToLower(stackKey);
                out.restoreSeparate = (flag == L"0");
                return true;
            }
        }
    }
    // Backward compatibility with legacy v0.2.x simplified format ("auto-stack:<key>")
    if (IsStableKey(body)) {
        out.iconKey = ToLower(body);
        out.stackKey = ToLower(body);
        out.restoreSeparate = false;
        return true;
    }
    return false;
}

std::wstring TaskbarBackend::EncodeAutoStackRule(const AutoStackEntry& entry) {
    return L"auto-stack:" + Utf8ToWide(Base64EncodeUtf8(entry.iconKey)) + L":" +
           Utf8ToWide(Base64EncodeUtf8(entry.stackKey)) + L":" + (entry.restoreSeparate ? L"0" : L"-");
}

// ---- Lifecycle & Hook management ----

TaskbarBackend::TaskbarBackend() {
    wchar_t profile[MAX_PATH]{};
    if (SUCCEEDED(SHGetFolderPathW(nullptr, CSIDL_PROFILE, nullptr, SHGFP_TYPE_CURRENT, profile))) {
        profileDir_ = std::wstring(profile) + L"\\.lixing\\TaskbarLabelPicker";
        SHCreateDirectoryExW(nullptr, profileDir_.c_str(), nullptr);
        SHCreateDirectoryExW(nullptr, (profileDir_ + L"\\history").c_str(), nullptr);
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
    if (selfModule) selfModule_ = selfModule;
    std::wstring versionedDllName = L"taskbar-hook.dll";
    HRSRC res = FindResourceW(selfModule, MAKEINTRESOURCEW(kResHookDll), RT_RCDATA);
    if (res) {
        HGLOBAL loaded = LoadResource(selfModule, res);
        const void* data = loaded ? LockResource(loaded) : nullptr;
        DWORD size = SizeofResource(selfModule, res);
        if (data && size > 0) {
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
                UnloadHook();
                DWORD explorerPid = 0;
                if (HWND tray = FindWindowW(L"Shell_TrayWnd", nullptr)) {
                    GetWindowThreadProcessId(tray, &explorerPid);
                }
                wchar_t evName[128]{};
                if (explorerPid) swprintf_s(evName, L"Local\\Lixing.TaskbarLabelPicker.Unload.%lu", explorerPid);
                for (int waitMs = 0; waitMs < 2500; waitMs += 100) {
                    bool eventGone = true;
                    if (explorerPid) {
                        HANDLE hEv = OpenEventW(SYNCHRONIZE, FALSE, evName);
                        if (hEv) { CloseHandle(hEv); eventGone = false; }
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
    if (IsModuleLoadedInProcess(explorerPid, ToLower(versionedDllName))) return true;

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

// ---- Rules & Aliases I/O ----

void TaskbarBackend::LoadRules(RuleSet& rules) const {
    MutexGuard lk(kSettingsMutex);
    rules = RuleSet{};
    std::string raw = ReadWholeFileBytes(profileDir_ + L"\\rules.dat");
    if (raw.empty()) return;
    size_t wcount = raw.size() / sizeof(wchar_t);
    const auto* wp = reinterpret_cast<const wchar_t*>(raw.data());
    size_t start = 0;
    for (size_t i = 0; i <= wcount; ++i) {
        if (i == wcount || wp[i] == L'\0') {
            if (i > start) {
                std::wstring entry(wp + start, i - start);
                AutoStackEntry ase{};
                if (DecodeAutoStackRule(entry, ase)) {
                    rules.autoStacks.push_back(std::move(ase));
                } else if (entry.rfind(L"stack:", 0) == 0 && IsStableKey(entry.substr(6))) {
                    rules.stackSet.insert(ToLower(entry.substr(6)));
                } else if (entry.rfind(L"separate:", 0) == 0 && IsStableKey(entry.substr(9))) {
                    rules.separateSet.insert(ToLower(entry.substr(9)));
                } else if (entry.rfind(L"show:", 0) == 0 && IsStableKey(entry.substr(5))) {
                    rules.showSet.insert(ToLower(entry.substr(5)));
                } else if (IsStableKey(entry)) {
                    rules.iconOnly.insert(ToLower(entry));
                }
            }
            start = i + 1;
        }
    }
}

void TaskbarBackend::SaveRules(const RuleSet& rules) const {
    MutexGuard lk(kSettingsMutex);
    std::wstring path = profileDir_ + L"\\rules.dat";
    std::wstring tmp = path + L".tmp";
    std::vector<wchar_t> buf;
    auto push = [&](const std::wstring& s) {
        buf.insert(buf.end(), s.begin(), s.end());
        buf.push_back(L'\0');
    };
    for (const auto& s : rules.iconOnly) push(s);
    for (const auto& s : rules.showSet) push(L"show:" + s);
    for (const auto& s : rules.stackSet) push(L"stack:" + s);
    for (const auto& s : rules.separateSet) push(L"separate:" + s);
    for (const auto& ase : rules.autoStacks) push(EncodeAutoStackRule(ase));

    HANDLE hf = CreateFileW(tmp.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (hf != INVALID_HANDLE_VALUE) {
        DWORD written = 0;
        if (!buf.empty()) {
            WriteFile(hf, buf.data(), static_cast<DWORD>(buf.size() * sizeof(wchar_t)), &written, nullptr);
        }
        CloseHandle(hf);
        MoveFileExW(tmp.c_str(), path.c_str(), MOVEFILE_REPLACE_EXISTING);
    }
}

std::unordered_map<std::wstring, AliasRecord> TaskbarBackend::ReadAliases() const {
    std::unordered_map<std::wstring, AliasRecord> aliases;
    std::string raw = ReadWholeFileBytes(profileDir_ + L"\\aliases.dat");
    if (raw.empty()) return aliases;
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
        if (!k.empty()) {
            aliases[k] = AliasRecord{toks[i + 1], _wtoi(toks[i + 2].c_str())};
        }
    }
    return aliases;
}

std::wstring TaskbarBackend::ReadSmallFile(const std::wstring& path, const std::wstring& fallback) const {
    std::string content = ReadWholeFileBytes(path);
    if (content.empty()) return fallback;
    while (!content.empty() && (content.back() == '\r' || content.back() == '\n' || content.back() == ' ')) {
        content.pop_back();
    }
    return content.empty() ? fallback : Utf8ToWide(content);
}

void TaskbarBackend::WriteSmallFile(const std::wstring& path, const std::wstring& content) const {
    std::wstring tmp = path + L".tmp";
    std::string u8 = WideToUtf8(content);
    HANDLE hf = CreateFileW(tmp.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (hf == INVALID_HANDLE_VALUE) return;
    DWORD w = 0;
    if (!u8.empty()) WriteFile(hf, u8.data(), static_cast<DWORD>(u8.size()), &w, nullptr);
    CloseHandle(hf);
    MoveFileExW(tmp.c_str(), path.c_str(), MOVEFILE_REPLACE_EXISTING);
}

bool TaskbarBackend::IsStartupEnabled() const {
    HKEY hKey = nullptr;
    if (RegOpenKeyExW(HKEY_CURRENT_USER, L"Software\\Microsoft\\Windows\\CurrentVersion\\Run", 0, KEY_READ, &hKey) != ERROR_SUCCESS) {
        return false;
    }
    wchar_t val[MAX_PATH * 2]{};
    DWORD bytes = sizeof(val);
    DWORD type = 0;
    bool match = false;
    if (RegQueryValueExW(hKey, L"TaskbarLabelPicker", nullptr, &type, reinterpret_cast<BYTE*>(val), &bytes) == ERROR_SUCCESS &&
        (type == REG_SZ || type == REG_EXPAND_SZ)) {
        match = (wcslen(val) > 0);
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
    CleanupOldHookDlls(runtimeDir_, L"");
}

// ---- Live Taskbar Enumeration (CUIAutomation8 + CacheRequest + aliases window:<hwnd> + EnumWindows fallback) ----

std::vector<TaskbarItem> TaskbarBackend::EnumLiveItems(const std::unordered_map<std::wstring, AliasRecord>& aliases) const {
    std::vector<TaskbarItem> out;

    auto resolveHwndIdentity = [&](HWND hwnd, std::wstring& outIdentity, std::wstring& outProcPath, std::wstring& outAppId) {
        DWORD pid = 0;
        if (!hwnd || !IsWindow(hwnd) || !GetWindowThreadProcessId(hwnd, &pid) || !pid) return;
        outProcPath = GetProcessPathFromPid(pid);
        // Priority 1: Hook's exact shell group mapping window:<hwnd_dec> -> id:<appId>
        std::wstring winKey = L"window:" + std::to_wstring(reinterpret_cast<uintptr_t>(hwnd));
        auto wit = aliases.find(winKey);
        if (wit != aliases.end() && static_cast<DWORD>(wit->second.windowCount) == pid &&
            _wcsnicmp(wit->second.processKey.c_str(), L"id:", 3) == 0) {
            outAppId = wit->second.processKey.substr(3);
        }
        // Priority 2: Window PKEY_AppUserModel_ID
        if (outAppId.empty()) outAppId = GetWindowAppUserModelId(hwnd);
        // Priority 3: Process GetApplicationUserModelId (UWP / MSIX)
        if (outAppId.empty()) outAppId = GetProcessAumidFromPid(pid);
        // Filter unstable temporary *PID AppIDs
        if (!outAppId.empty() && _wcsnicmp(outAppId.c_str(), L"*PID", 4) == 0) {
            auto ait = aliases.find(ToLower(L"id:" + outAppId));
            if (outProcPath.empty() && ait != aliases.end() && _wcsnicmp(ait->second.processKey.c_str(), L"path:", 5) == 0) {
                outProcPath = ait->second.processKey.substr(5);
            }
            outAppId.clear();
        }
        if (!outAppId.empty()) outIdentity = L"id:" + outAppId;
        else if (!outProcPath.empty()) outIdentity = L"path:" + outProcPath;
    };

    IUIAutomation* uia = nullptr;
    HRESULT hrUia = CoCreateInstance(CLSID_CUIAutomation8, nullptr, CLSCTX_INPROC_SERVER, IID_IUIAutomation, reinterpret_cast<void**>(&uia));
    if (FAILED(hrUia) || !uia) {
        CoCreateInstance(CLSID_CUIAutomation, nullptr, CLSCTX_INPROC_SERVER, IID_IUIAutomation, reinterpret_cast<void**>(&uia));
    }

    if (uia) {
        IUIAutomationCacheRequest* cache = nullptr;
        if (SUCCEEDED(uia->CreateCacheRequest(&cache)) && cache) {
            cache->AddProperty(UIA_AutomationIdPropertyId);
            cache->AddProperty(UIA_NamePropertyId);
            cache->AddProperty(UIA_IsOffscreenPropertyId);
            cache->put_AutomationElementMode(AutomationElementMode_None);
        }

        auto collectButtons = [&](IUIAutomationElement* root, IUIAutomationCondition* cond) -> int {
            int foundCount = 0;
            IUIAutomationElementArray* arr = nullptr;
            HRESULT hr = cache ? root->FindAllBuildCache(TreeScope_Descendants, cond, cache, &arr)
                               : root->FindAll(TreeScope_Descendants, cond, &arr);
            if (SUCCEEDED(hr) && arr) {
                int len = 0;
                arr->get_Length(&len);
                for (int i = 0; i < len; ++i) {
                    IUIAutomationElement* el = nullptr;
                    if (SUCCEEDED(arr->GetElement(i, &el)) && el) {
                        BOOL isOffscreen = FALSE;
                        if (cache) el->get_CachedIsOffscreen(&isOffscreen);
                        else el->get_CurrentIsOffscreen(&isOffscreen);
                        if (!isOffscreen) {
                            BSTR name = nullptr;
                            BSTR autoId = nullptr;
                            if (cache) {
                                el->get_CachedName(&name);
                                el->get_CachedAutomationId(&autoId);
                            } else {
                                el->get_CurrentName(&name);
                                el->get_CurrentAutomationId(&autoId);
                            }
                            if (autoId && SysStringLen(autoId) > 0) {
                                std::wstring aid(autoId);
                                std::wstring identity, procPath, appId;
                                HWND hwnd = nullptr;
                                bool pinnedOnly = false;
                                int winCount = 1;

                                if (aid.rfind(L"Window: 0x", 0) == 0) {
                                    hwnd = reinterpret_cast<HWND>(wcstoull(aid.c_str() + 10, nullptr, 16));
                                    resolveHwndIdentity(hwnd, identity, procPath, appId);
                                } else if (aid.rfind(L"Appid: ", 0) == 0) {
                                    appId = aid.substr(7);
                                    if (_wcsnicmp(appId.c_str(), L"*PID", 4) == 0) {
                                        auto ait = aliases.find(ToLower(L"id:" + appId));
                                        if (ait != aliases.end() && _wcsnicmp(ait->second.processKey.c_str(), L"path:", 5) == 0) {
                                            procPath = ait->second.processKey.substr(5);
                                        }
                                        appId.clear();
                                    }
                                    if (!appId.empty()) {
                                        identity = L"id:" + appId;
                                        auto ait = aliases.find(ToLower(identity));
                                        if (ait != aliases.end()) {
                                            if (procPath.empty() && _wcsnicmp(ait->second.processKey.c_str(), L"path:", 5) == 0) {
                                                procPath = ait->second.processKey.substr(5);
                                            }
                                            winCount = ait->second.windowCount;
                                            pinnedOnly = (ait->second.windowCount == 0);
                                        }
                                    } else if (!procPath.empty()) {
                                        identity = L"path:" + procPath;
                                    }
                                }

                                if (IsStableKey(identity)) {
                                    ++foundCount;
                                    std::wstring lowId = ToLower(identity);
                                    bool merged = false;
                                    for (auto& existing : out) {
                                        if (ToLower(existing.identity) == lowId) {
                                            existing.windows = std::max(existing.windows + 1, winCount);
                                            if (!pinnedOnly) existing.knownPinnedOnly = false;
                                            merged = true;
                                            break;
                                        }
                                    }
                                    if (!merged) {
                                        std::wstring title;
                                        if (hwnd && IsWindow(hwnd)) {
                                            int tlen = GetWindowTextLengthW(hwnd);
                                            if (tlen > 0) {
                                                title.resize(tlen);
                                                GetWindowTextW(hwnd, title.data(), tlen + 1);
                                            }
                                        }
                                        if (title.empty() && name && SysStringLen(name) > 0) title.assign(name);
                                        if (title.empty()) title = AppDisplayName(identity, procPath.empty() ? L"" : (L"path:" + procPath), L"");

                                        TaskbarItem item{};
                                        item.section = L"live";
                                        item.identity = identity;
                                        item.title = title;
                                        item.processKey = procPath.empty() ? L"" : (L"path:" + procPath);
                                        item.iconBase64 = ExtractAppIconBase64(hwnd, procPath, appId, lowId);
                                        item.windows = winCount;
                                        item.knownPinnedOnly = pinnedOnly;
                                        out.push_back(std::move(item));
                                    }
                                }
                            }
                            if (name) SysFreeString(name);
                            if (autoId) SysFreeString(autoId);
                        }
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
        if (cache) cache->Release();
        uia->Release();
    }

    // Reliable Win32 EnumWindows fallback when UIA yields 0 items
    if (out.empty()) {
        struct EnumCtx {
            std::vector<TaskbarItem>* out;
            decltype(resolveHwndIdentity)* resolver;
        } ctx{&out, &resolveHwndIdentity};

        EnumWindows([](HWND hwnd, LPARAM lp) -> BOOL {
            if (!IsWindowVisible(hwnd)) return TRUE;
            LONG_PTR exStyle = GetWindowLongPtrW(hwnd, GWL_EXSTYLE);
            if ((exStyle & WS_EX_TOOLWINDOW) && !(exStyle & WS_EX_APPWINDOW)) return TRUE;
            if (GetWindow(hwnd, GW_OWNER) != nullptr && !(exStyle & WS_EX_APPWINDOW)) return TRUE;
            int tlen = GetWindowTextLengthW(hwnd);
            if (tlen <= 0) return TRUE;
            std::wstring title(tlen, L'\0');
            GetWindowTextW(hwnd, title.data(), tlen + 1);

            auto* c = reinterpret_cast<EnumCtx*>(lp);
            std::wstring identity, procPath, appId;
            (*c->resolver)(hwnd, identity, procPath, appId);
            if (!IsStableKey(identity)) return TRUE;
            std::wstring lowId = ToLower(identity);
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
            item.processKey = procPath.empty() ? L"" : (L"path:" + procPath);
            item.iconBase64 = ExtractAppIconBase64(hwnd, procPath, appId, lowId);
            item.windows = 1;
            item.knownPinnedOnly = false;
            c->out->push_back(std::move(item));
            return TRUE;
        }, reinterpret_cast<LPARAM>(&ctx));
    }

    return out;
}

// ---- First-appearance Auto-New & 500-App Cap ----

void TaskbarBackend::ApplyAutoNewIfNeeded(const TaskbarItem& item,
                                          const std::unordered_set<std::wstring>& existingHistKeys,
                                          const std::unordered_set<std::wstring>& existingHistProcs,
                                          RuleSet& rules,
                                          bool& rulesDirty) const {
    if (item.knownPinnedOnly || !IsStableKey(item.identity)) return;
    std::wstring autoRaw = ReadSmallFile(profileDir_ + L"\\auto-new.dat", L"0");
    if (autoRaw != L"1" && autoRaw != L"icon_stack") return;

    std::wstring lowId = ToLower(item.identity);
    std::wstring lowProc = NormalizePathKey(item.processKey);
    if (existingHistKeys.count(lowId) > 0) return;
    if (!lowProc.empty() && (existingHistKeys.count(lowProc) > 0 || existingHistProcs.count(lowProc) > 0)) return;
    if (HasExplicitRule(rules, lowId) || (!lowProc.empty() && HasExplicitRule(rules, lowProc))) return;

    rules.iconOnly.insert(lowId);
    rules.stackSet.insert(lowId);
    rules.separateSet.erase(lowId);
    rules.autoStacks.push_back(AutoStackEntry{lowId, lowId, false});
    rulesDirty = true;
}

void TaskbarBackend::EnforceMaxApps(RuleSet& rules) const {
    MutexGuard hlk(kHistoryMutex);
    std::wstring histDir = profileDir_ + L"\\history";
    std::vector<HistoryRow> rows;
    WIN32_FIND_DATAW fd{};
    HANDLE hFind = FindFirstFileW((histDir + L"\\*.entry").c_str(), &fd);
    if (hFind != INVALID_HANDLE_VALUE) {
        do {
            if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) continue;
            HistoryRow row{};
            if (ReadHistoryFile(histDir + L"\\" + fd.cFileName, row)) {
                rows.push_back(std::move(row));
            }
        } while (FindNextFileW(hFind, &fd));
        FindClose(hFind);
    }
    if (rows.size() <= kMaxApps) return;
    // Keep the kMaxApps most recently seen entries; purge oldest overflow
    std::sort(rows.begin(), rows.end(), [](const HistoryRow& a, const HistoryRow& b) {
        return a.lastSeen > b.lastSeen;
    });
    bool rulesChanged = false;
    for (size_t i = kMaxApps; i < rows.size(); ++i) {
        DeleteFileW(rows[i].filePath.c_str());
        std::wstring low = ToLower(rows[i].item.identity);
        if (rules.iconOnly.erase(low) || rules.showSet.erase(low) ||
            rules.stackSet.erase(low) || rules.separateSet.erase(low)) {
            rulesChanged = true;
        }
        rules.autoStacks.erase(
            std::remove_if(rules.autoStacks.begin(), rules.autoStacks.end(),
                           [&](const AutoStackEntry& a) { return a.iconKey == low || a.stackKey == low; }),
            rules.autoStacks.end());
    }
    if (rulesChanged) SaveRules(rules);
}

// ---- Build Unified State JSON ----

std::wstring TaskbarBackend::BuildStateJson() {
    RuleSet rules;
    LoadRules(rules);
    auto aliases = ReadAliases();

    // Reverse map path:... -> id:... from aliases.dat
    std::unordered_map<std::wstring, std::wstring> procToId;
    for (const auto& [k, rec] : aliases) {
        std::wstring p = NormalizePathKey(rec.processKey);
        if (k.rfind(L"id:", 0) == 0 && IsStableKey(k) && !p.empty()) {
            if (!procToId.count(p) || HasExplicitRule(rules, k)) {
                procToId[p] = k;
            }
        }
    }

    // Load history/*.entry (and deduplicate legacy lowercase-hash files automatically)
    std::wstring histDir = profileDir_ + L"\\history";
    SHCreateDirectoryExW(nullptr, histDir.c_str(), nullptr);
    std::unordered_map<std::wstring, HistoryRow> histById;
    std::unordered_set<std::wstring> existingHistKeys;
    std::unordered_set<std::wstring> existingHistProcs;
    std::unordered_map<std::wstring, std::wstring> iconFallback;

    {
        MutexGuard hlk(kHistoryMutex);
        WIN32_FIND_DATAW fd{};
        HANDLE hFind = FindFirstFileW((histDir + L"\\*.entry").c_str(), &fd);
        if (hFind != INVALID_HANDLE_VALUE) {
            do {
                if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) continue;
                std::wstring fullPath = histDir + L"\\" + fd.cFileName;
                HistoryRow row{};
                if (!ReadHistoryFile(fullPath, row)) continue;
                std::wstring lowId = ToLower(row.item.identity);
                std::wstring lowProc = NormalizePathKey(row.item.processKey);
                existingHistKeys.insert(lowId);
                if (!lowProc.empty()) existingHistProcs.insert(lowProc);

                if (lowId.rfind(L"id:", 0) == 0 && !lowProc.empty()) {
                    if (!procToId.count(lowProc) || HasExplicitRule(rules, lowId)) {
                        procToId[lowProc] = row.item.identity;
                    }
                }
                if (!row.item.iconBase64.empty()) {
                    iconFallback[lowId] = row.item.iconBase64;
                    if (!lowProc.empty()) iconFallback[lowProc] = row.item.iconBase64;
                }

                // Merge duplicates (e.g. old lowercase-hash file vs canonical uppercase-hash file)
                auto it = histById.find(lowId);
                if (it == histById.end()) {
                    histById.emplace(lowId, std::move(row));
                } else {
                    if (row.lastSeen > it->second.lastSeen) {
                        if (row.item.iconBase64.empty()) row.item.iconBase64 = it->second.item.iconBase64;
                        if (row.item.processKey.empty()) row.item.processKey = it->second.item.processKey;
                        // Delete superseded non-canonical duplicate file
                        std::wstring canonName = HistoryHashUpper(row.item.identity) + L".entry";
                        if (_wcsicmp(PathFindFileNameW(it->second.filePath.c_str()), canonName.c_str()) != 0) {
                            DeleteFileW(it->second.filePath.c_str());
                        }
                        it->second = std::move(row);
                    } else {
                        if (it->second.item.iconBase64.empty()) it->second.item.iconBase64 = row.item.iconBase64;
                        std::wstring canonName = HistoryHashUpper(row.item.identity) + L".entry";
                        if (_wcsicmp(PathFindFileNameW(row.filePath.c_str()), canonName.c_str()) != 0) {
                            DeleteFileW(row.filePath.c_str());
                        }
                    }
                }
            } while (FindNextFileW(hFind, &fd));
            FindClose(hFind);
        }
    }

    auto resolveRuleState = [&](TaskbarItem& it) {
        std::wstring lowId = ToLower(it.identity);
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
            if (NormalizePathKey(it.processKey).empty() && !NormalizePathKey(ait->second.processKey).empty()) {
                it.processKey = ait->second.processKey;
            }
            if (it.section == L"live" && ait->second.windowCount > it.windows) {
                it.windows = ait->second.windowCount;
            }
        }
        std::wstring lowProc = NormalizePathKey(it.processKey);
        it.iconOnly = (rules.iconOnly.count(lowId) > 0) || (!lowProc.empty() && rules.iconOnly.count(lowProc) > 0);
        if (rules.stackSet.count(lowId) > 0 || (!lowProc.empty() && rules.stackSet.count(lowProc) > 0)) {
            it.stack = L"stack";
        } else if (rules.separateSet.count(lowId) > 0 || (!lowProc.empty() && rules.separateSet.count(lowProc) > 0)) {
            it.stack = L"separate";
        } else {
            it.stack.clear();
        }
    };

    auto items = EnumLiveItems(aliases);
    std::unordered_set<std::wstring> seen;
    const long long nowMs = CurrentUnixMs();
    bool rulesDirty = false;
    bool addedNewHistory = false;

    for (auto& it : items) {
        resolveRuleState(it);
        std::wstring lowId = ToLower(it.identity);
        std::wstring lowProc = NormalizePathKey(it.processKey);
        if (it.iconBase64.empty()) {
            std::wstring appId = (lowId.rfind(L"id:", 0) == 0) ? StripIdPrefix(it.identity) : L"";
            it.iconBase64 = ExtractAppIconBase64(nullptr, it.processKey, appId, lowId);
            if (it.iconBase64.empty()) {
                auto fit = iconFallback.find(lowId);
                if (fit == iconFallback.end() && !lowProc.empty()) fit = iconFallback.find(lowProc);
                if (fit != iconFallback.end()) it.iconBase64 = fit->second;
            }
        }
        seen.insert(lowId);
        if (!lowProc.empty()) seen.insert(lowProc);

        // Apply auto-new first-appearance strategy before committing history entry
        ApplyAutoNewIfNeeded(it, existingHistKeys, existingHistProcs, rules, rulesDirty);
        if (rulesDirty) resolveRuleState(it);

        // Persist active (non-pinned-only) live items to canonical uppercase-hash history/*.entry
        if (!it.knownPinnedOnly && IsStableKey(it.identity)) {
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
                std::wstring cleanName = AppDisplayName(it.identity, it.processKey, it.title);
                MutexGuard hlk(kHistoryMutex);
                WriteHistoryFile(histDir, cleanName, it.identity, it.processKey, it.iconBase64, nowMs);
                if (existingHistKeys.insert(lowId).second) addedNewHistory = true;
                if (!lowProc.empty()) existingHistProcs.insert(lowProc);
            }
        }
    }

    if (rulesDirty) SaveRules(rules);
    if (addedNewHistory) EnforceMaxApps(rules);

    std::vector<HistoryRow> histSorted;
    histSorted.reserve(histById.size());
    for (auto& [k, row] : histById) {
        resolveRuleState(row.item);
        histSorted.push_back(std::move(row));
    }
    std::sort(histSorted.begin(), histSorted.end(), [](const HistoryRow& a, const HistoryRow& b) {
        if (a.lastSeen != b.lastSeen) return a.lastSeen > b.lastSeen;
        return a.item.title < b.item.title;
    });
    for (auto& hr : histSorted) {
        std::wstring low = ToLower(hr.item.identity);
        std::wstring lowProc = NormalizePathKey(hr.item.processKey);
        if (seen.count(low) || (!lowProc.empty() && seen.count(lowProc))) continue;
        seen.insert(low);
        if (!lowProc.empty()) seen.insert(lowProc);
        items.push_back(std::move(hr.item));
    }

    // Remaining saved rules not present in live or history
    std::unordered_set<std::wstring> allSaved;
    allSaved.insert(rules.iconOnly.begin(), rules.iconOnly.end());
    allSaved.insert(rules.stackSet.begin(), rules.stackSet.end());
    allSaved.insert(rules.separateSet.begin(), rules.separateSet.end());
    for (const auto& low : allSaved) {
        if (seen.count(low)) continue;
        seen.insert(low);
        TaskbarItem it{};
        it.section = L"saved";
        it.identity = low;
        it.title = AppDisplayName(low, low, L"");
        it.processKey = low;
        it.windows = 0;
        it.iconOnly = rules.iconOnly.count(low) > 0;
        if (rules.stackSet.count(low) > 0) it.stack = L"stack";
        else if (rules.separateSet.count(low) > 0) it.stack = L"separate";
        items.push_back(std::move(it));
    }

    std::wstring theme = ReadSmallFile(profileDir_ + L"\\theme.dat", L"system");
    std::wstring rawAutoNew = ReadSmallFile(profileDir_ + L"\\auto-new.dat", L"0");
    std::wstring autoNew = (rawAutoNew == L"1" || rawAutoNew == L"icon_stack") ? L"icon_stack" : L"keep";

    std::wstring out;
    out.reserve(4096 + items.size() * 256);
    out += L"{\"type\":\"state\",\"version\":\"";
    out += kAppVersion;
    out += L"\",\"applied\":";
    out += IsHookActive() ? L"true" : L"false";
    out += L",\"theme\":\"";
    out += JsonEscape(theme);
    out += L"\",\"autoNew\":\"";
    out += JsonEscape(autoNew);
    out += L"\",\"startup\":";
    out += IsStartupEnabled() ? L"true" : L"false";
    out += L",\"items\":[";
    for (size_t i = 0; i < items.size(); ++i) {
        if (i > 0) out += L",";
        const auto& it = items[i];
        out += L"{\"section\":\"";
        out += JsonEscape(it.section);
        out += L"\",\"identity\":\"";
        out += JsonEscape(it.identity);
        out += L"\",\"title\":\"";
        out += JsonEscape(it.title);
        out += L"\",\"processKey\":\"";
        out += JsonEscape(it.processKey);
        out += L"\",\"icon\":\"";
        out += JsonEscape(it.iconBase64);
        out += L"\",\"windows\":";
        out += std::to_wstring(it.windows);
        out += L",\"iconOnly\":";
        out += it.iconOnly ? L"true" : L"false";
        out += L",\"stack\":\"";
        out += JsonEscape(it.stack);
        out += L"\"}";
    }
    out += L"]}";
    return out;
}

// ---- Rule Editing & Real History Cleanup ----

void TaskbarBackend::ApplyRuleChange(const std::wstring& identity, const std::wstring& processKey, const std::wstring& field, bool value) {
    if (!IsStableKey(identity)) return;
    RuleSet rules;
    LoadRules(rules);
    auto aliases = ReadAliases();

    std::wstring lowId = ToLower(identity);
    std::wstring lowProc = NormalizePathKey(processKey);

    std::vector<std::wstring> relatedKeys;
    auto addRel = [&](const std::wstring& k) {
        if (!k.empty() && std::find(relatedKeys.begin(), relatedKeys.end(), k) == relatedKeys.end()) {
            relatedKeys.push_back(k);
        }
    };
    addRel(lowId);
    addRel(lowProc);

    // Find canonical process path via aliases.dat
    std::wstring canonPath = (lowProc.rfind(L"path:", 0) == 0) ? lowProc : (lowId.rfind(L"path:", 0) == 0 ? lowId : L"");
    if (canonPath.empty()) {
        auto ait = aliases.find(lowId);
        if (ait != aliases.end()) {
            std::wstring p = NormalizePathKey(ait->second.processKey);
            if (!p.empty()) { canonPath = p; addRel(canonPath); }
        }
    }
    if (!canonPath.empty()) {
        for (const auto& [k, rec] : aliases) {
            if (k.rfind(L"id:", 0) == 0 && NormalizePathKey(rec.processKey) == canonPath) {
                addRel(k);
            }
        }
    }

    // Also link sibling keys via history/*.entry
    {
        MutexGuard hlk(kHistoryMutex);
        std::wstring histDir = profileDir_ + L"\\history";
        std::vector<std::pair<std::wstring, std::wstring>> histPairs;
        WIN32_FIND_DATAW fd{};
        HANDLE hFind = FindFirstFileW((histDir + L"\\*.entry").c_str(), &fd);
        if (hFind != INVALID_HANDLE_VALUE) {
            do {
                if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) continue;
                HistoryRow row{};
                if (!ReadHistoryFile(histDir + L"\\" + fd.cFileName, row)) continue;
                std::wstring hid = ToLower(row.item.identity);
                std::wstring hproc = NormalizePathKey(row.item.processKey);
                if (canonPath.empty() && hid == lowId && !hproc.empty()) {
                    canonPath = hproc;
                    addRel(canonPath);
                }
                if (!hproc.empty()) histPairs.emplace_back(std::move(hid), std::move(hproc));
            } while (FindNextFileW(hFind, &fd));
            FindClose(hFind);
        }
        if (!canonPath.empty()) {
            for (const auto& [hid, hproc] : histPairs) {
                if (hproc == canonPath) addRel(hid);
            }
        }
    }

    if (field == L"icon") {
        if (value) {
            for (const auto& k : relatedKeys) rules.showSet.erase(k);
            rules.iconOnly.insert(lowId);
            bool alreadyStacked = false;
            bool wasSeparate = false;
            for (const auto& k : relatedKeys) {
                if (rules.stackSet.count(k)) alreadyStacked = true;
                if (rules.separateSet.count(k)) wasSeparate = true;
            }
            if (!alreadyStacked) {
                rules.stackSet.insert(lowId);
                for (const auto& k : relatedKeys) rules.separateSet.erase(k);
                rules.autoStacks.push_back(AutoStackEntry{lowId, lowId, wasSeparate});
            }
        } else {
            for (const auto& k : relatedKeys) rules.iconOnly.erase(k);
            rules.showSet.insert(lowId);
            // Restore original stacking state if it was auto-enabled when turning on icon-only
            for (auto it = rules.autoStacks.begin(); it != rules.autoStacks.end(); ) {
                bool match = std::find(relatedKeys.begin(), relatedKeys.end(), it->iconKey) != relatedKeys.end();
                if (match) {
                    if (rules.stackSet.count(it->stackKey) > 0) {
                        rules.stackSet.erase(it->stackKey);
                        if (it->restoreSeparate) rules.separateSet.insert(it->stackKey);
                    }
                    it = rules.autoStacks.erase(it);
                } else {
                    ++it;
                }
            }
        }
    } else if (field == L"stack") {
        rules.autoStacks.erase(
            std::remove_if(rules.autoStacks.begin(), rules.autoStacks.end(), [&](const AutoStackEntry& a) {
                return std::find(relatedKeys.begin(), relatedKeys.end(), a.stackKey) != relatedKeys.end();
            }),
            rules.autoStacks.end());
        if (value) {
            rules.stackSet.insert(lowId);
            for (const auto& k : relatedKeys) rules.separateSet.erase(k);
        } else {
            for (const auto& k : relatedKeys) rules.stackSet.erase(k);
            rules.separateSet.insert(lowId);
        }
    }

    SaveRules(rules);
}

void TaskbarBackend::ClearIdentities(const std::vector<std::wstring>& identities) {
    if (identities.empty()) return;
    RuleSet rules;
    LoadRules(rules);
    auto aliases = ReadAliases();
    std::wstring histDir = profileDir_ + L"\\history";

    std::unordered_set<std::wstring> keysToPurge;
    std::unordered_set<std::wstring> pathsToPurge;
    for (const auto& id : identities) {
        std::wstring low = ToLower(id);
        keysToPurge.insert(low);
        auto p = NormalizePathKey(low);
        if (!p.empty()) pathsToPurge.insert(p);
        auto ait = aliases.find(low);
        if (ait != aliases.end()) {
            auto ap = NormalizePathKey(ait->second.processKey);
            if (!ap.empty()) {
                keysToPurge.insert(ap);
                pathsToPurge.insert(ap);
            }
        }
    }

    // Delete matching history/*.entry files (and collect sibling keys sharing purged paths)
    {
        MutexGuard hlk(kHistoryMutex);
        std::vector<HistoryRow> allRows;
        WIN32_FIND_DATAW fd{};
        HANDLE hFind = FindFirstFileW((histDir + L"\\*.entry").c_str(), &fd);
        if (hFind != INVALID_HANDLE_VALUE) {
            do {
                if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) continue;
                HistoryRow row{};
                if (ReadHistoryFile(histDir + L"\\" + fd.cFileName, row)) {
                    std::wstring low = ToLower(row.item.identity);
                    std::wstring hp = NormalizePathKey(row.item.processKey);
                    if (keysToPurge.count(low) && !hp.empty()) pathsToPurge.insert(hp);
                    allRows.push_back(std::move(row));
                }
            } while (FindNextFileW(hFind, &fd));
            FindClose(hFind);
        }
        for (const auto& row : allRows) {
            std::wstring low = ToLower(row.item.identity);
            std::wstring hp = NormalizePathKey(row.item.processKey);
            if (keysToPurge.count(low) || (!hp.empty() && pathsToPurge.count(hp))) {
                keysToPurge.insert(low);
                if (!hp.empty()) keysToPurge.insert(hp);
                DeleteFileW(row.filePath.c_str());
            }
        }
    }

    // Also remove both canonical uppercase-hash and legacy lowercase-hash entry filenames directly
    for (const auto& k : keysToPurge) {
        DeleteFileW((histDir + L"\\" + HistoryHashUpper(k) + L".entry").c_str());
        DeleteFileW((histDir + L"\\" + Sha256HexUpper(ToLower(k)) + L".entry").c_str());
        rules.iconOnly.erase(k);
        rules.showSet.erase(k);
        rules.stackSet.erase(k);
        rules.separateSet.erase(k);
    }
    rules.autoStacks.erase(
        std::remove_if(rules.autoStacks.begin(), rules.autoStacks.end(), [&](const AutoStackEntry& a) {
            return keysToPurge.count(a.iconKey) > 0 || keysToPurge.count(a.stackKey) > 0;
        }),
        rules.autoStacks.end());

    {
        std::lock_guard<std::mutex> lk(g_histWriteMutex);
        for (const auto& k : keysToPurge) g_lastHistWriteMs.erase(k);
    }
    SaveRules(rules);
}

bool TaskbarBackend::HandleWebMessage(const std::wstring& json, HWND mainWindow) {
    std::wstring cmd = ExtractJsonString(json, L"cmd");
    if (cmd == L"setRule") {
        ApplyRuleChange(ExtractJsonString(json, L"identity"),
                        ExtractJsonString(json, L"processKey"),
                        ExtractJsonString(json, L"field"),
                        ExtractJsonBool(json, L"value"));
        return true;
    } else if (cmd == L"batchSet") {
        auto ids = ExtractJsonStringArray(json, L"identities");
        std::wstring field = ExtractJsonString(json, L"field");
        bool val = ExtractJsonBool(json, L"value");
        for (const auto& id : ids) ApplyRuleChange(id, L"", field, val);
        return true;
    } else if (cmd == L"clearItems") {
        ClearIdentities(ExtractJsonStringArray(json, L"identities"));
        return true;
    } else if (cmd == L"setTheme") {
        WriteSmallFile(profileDir_ + L"\\theme.dat", ExtractJsonString(json, L"value"));
        return false;
    } else if (cmd == L"setAutoNew") {
        std::wstring v = ExtractJsonString(json, L"value");
        WriteSmallFile(profileDir_ + L"\\auto-new.dat", (v == L"icon_stack" || v == L"1") ? L"1" : L"0");
        return false;
    } else if (cmd == L"setStartup") {
        SetStartupEnabled(ExtractJsonBool(json, L"value"));
        return false;
    } else if (cmd == L"checkUpdate") {
        Updater::CheckForUpdatesAsync(selfModule_, mainWindow);
        return false;
    } else if (cmd == L"applyUpdate") {
        Updater::ApplyVerifiedUpdateAsync(selfModule_, mainWindow);
        return false;
    } else if (cmd == L"openReleases") {
        ShellExecuteW(nullptr, L"open", L"https://github.com/Cormor/TaskbarLabelPicker/releases", nullptr, nullptr, SW_SHOWNORMAL);
        return false;
    } else if (cmd == L"cleanupAndExit") {
        CleanupRuntimeAndStartup();
        PostMessageW(mainWindow, WM_USER + 99, 0, 0);
        return false;
    }
    return (cmd == L"ready");
}
