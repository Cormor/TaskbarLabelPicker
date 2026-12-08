#include "symbol_resolver.h"

#include <dbghelp.h>
#include <shlobj.h>
#include <winhttp.h>

#include <cstdio>
#include <cstring>
#include <fstream>
#include <sstream>
#include <unordered_set>

#pragma comment(lib, "dbghelp.lib")
#pragma comment(lib, "winhttp.lib")

namespace SymbolResolver {
namespace {

struct CV_INFO_PDB70 {
    DWORD CvSignature;  // 'SDSR' = 0x53445352
    GUID Signature;
    DWORD Age;
    char PdbFileName[1];
};

struct PdbIdentity {
    std::wstring pdbName;
    std::wstring guidAge;
};

bool ExtractPdbIdentity(HMODULE module, PdbIdentity& out) {
    auto* base = reinterpret_cast<const BYTE*>(module);
    auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(base);
    if (dos->e_magic != IMAGE_DOS_SIGNATURE) return false;
    auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS64*>(base + dos->e_lfanew);
    if (nt->Signature != IMAGE_NT_SIGNATURE) return false;

    const auto& dir = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_DEBUG];
    if (dir.VirtualAddress == 0 || dir.Size == 0) return false;

    const auto* entries = reinterpret_cast<const IMAGE_DEBUG_DIRECTORY*>(base + dir.VirtualAddress);
    size_t count = dir.Size / sizeof(IMAGE_DEBUG_DIRECTORY);
    for (size_t i = 0; i < count; ++i) {
        if (entries[i].Type == IMAGE_DEBUG_TYPE_CODEVIEW && entries[i].AddressOfRawData != 0) {
            const auto* cv = reinterpret_cast<const CV_INFO_PDB70*>(base + entries[i].AddressOfRawData);
            if (cv->CvSignature == 0x53445352) {
                wchar_t buf[64]{};
                swprintf_s(buf,
                           L"%08X%04X%04X%02X%02X%02X%02X%02X%02X%02X%02X%X",
                           cv->Signature.Data1, cv->Signature.Data2, cv->Signature.Data3,
                           cv->Signature.Data4[0], cv->Signature.Data4[1],
                           cv->Signature.Data4[2], cv->Signature.Data4[3],
                           cv->Signature.Data4[4], cv->Signature.Data4[5],
                           cv->Signature.Data4[6], cv->Signature.Data4[7],
                           cv->Age);
                out.guidAge = buf;

                const char* rawName = cv->PdbFileName;
                const char* slash = strrchr(rawName, '\\');
                if (slash) rawName = slash + 1;
                int wlen = MultiByteToWideChar(CP_UTF8, 0, rawName, -1, nullptr, 0);
                if (wlen <= 1) return false;
                out.pdbName.resize(wlen - 1);
                MultiByteToWideChar(CP_UTF8, 0, rawName, -1, out.pdbName.data(), wlen);
                return true;
            }
        }
    }
    return false;
}

std::wstring GetSymbolsCacheDir() {
    wchar_t profile[MAX_PATH]{};
    if (FAILED(SHGetFolderPathW(nullptr, CSIDL_PROFILE, nullptr, SHGFP_TYPE_CURRENT, profile))) {
        return {};
    }
    std::wstring dir = std::wstring(profile) + L"\\.lixing\\TaskbarLabelPicker\\symbols";
    SHCreateDirectoryExW(nullptr, dir.c_str(), nullptr);
    return dir;
}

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

bool LoadCache(const std::wstring& cachePath,
               std::unordered_map<std::wstring, DWORD64>& outRvas) {
    std::ifstream f(cachePath, std::ios::binary);
    if (!f.is_open()) return false;
    std::string line;
    while (std::getline(f, line)) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        auto tab = line.find('\t');
        if (tab == std::string::npos) continue;
        DWORD64 rva = strtoull(line.substr(0, tab).c_str(), nullptr, 16);
        std::wstring name = Utf8ToWide(line.substr(tab + 1));
        if (!name.empty() && rva != 0) {
            outRvas[name] = rva;
        }
    }
    return !outRvas.empty();
}

void SaveCache(const std::wstring& cachePath,
               const std::unordered_map<std::wstring, DWORD64>& rvas) {
    std::wstring tmp = cachePath + L".tmp";
    std::ofstream f(tmp, std::ios::binary | std::ios::trunc);
    if (!f.is_open()) return;
    for (const auto& [name, rva] : rvas) {
        char buf[32]{};
        snprintf(buf, sizeof(buf), "%llX\t", static_cast<unsigned long long>(rva));
        f << buf << WideToUtf8(name) << "\n";
    }
    f.close();
    MoveFileExW(tmp.c_str(), cachePath.c_str(), MOVEFILE_REPLACE_EXISTING);
}

bool DownloadPdb(const PdbIdentity& id, const std::wstring& destPath) {
    HINTERNET hSession = WinHttpOpen(L"Microsoft-Symbol-Server/10.0.0.0",
                                     WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY,
                                     WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0);
    if (!hSession) return false;
    WinHttpSetTimeouts(hSession, 8000, 8000, 10000, 15000);

    HINTERNET hConnect = WinHttpConnect(hSession, L"msdl.microsoft.com",
                                        INTERNET_DEFAULT_HTTPS_PORT, 0);
    if (!hConnect) {
        WinHttpCloseHandle(hSession);
        return false;
    }

    std::wstring path = L"/download/symbols/" + id.pdbName + L"/" + id.guidAge + L"/" + id.pdbName;
    HINTERNET hRequest = WinHttpOpenRequest(hConnect, L"GET", path.c_str(),
                                            nullptr, WINHTTP_NO_REFERER,
                                            WINHTTP_DEFAULT_ACCEPT_TYPES,
                                            WINHTTP_FLAG_SECURE);
    if (!hRequest) {
        WinHttpCloseHandle(hConnect);
        WinHttpCloseHandle(hSession);
        return false;
    }

    DWORD redirectPolicy = WINHTTP_OPTION_REDIRECT_POLICY_ALWAYS;
    WinHttpSetOption(hRequest, WINHTTP_OPTION_REDIRECT_POLICY, &redirectPolicy, sizeof(redirectPolicy));

    bool ok = false;
    if (WinHttpSendRequest(hRequest, WINHTTP_NO_ADDITIONAL_HEADERS, 0,
                           WINHTTP_NO_REQUEST_DATA, 0, 0, 0) &&
        WinHttpReceiveResponse(hRequest, nullptr)) {
        DWORD statusCode = 0;
        DWORD statusSize = sizeof(statusCode);
        WinHttpQueryHeaders(hRequest,
                            WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
                            WINHTTP_HEADER_NAME_BY_INDEX,
                            &statusCode, &statusSize, WINHTTP_NO_HEADER_INDEX);
        if (statusCode == 200) {
            HANDLE hFile = CreateFileW(destPath.c_str(), GENERIC_WRITE, 0, nullptr,
                                       CREATE_ALWAYS, FILE_ATTRIBUTE_TEMPORARY, nullptr);
            if (hFile != INVALID_HANDLE_VALUE) {
                BYTE buffer[65536];
                DWORD bytesRead = 0;
                ok = true;
                while (WinHttpReadData(hRequest, buffer, sizeof(buffer), &bytesRead) && bytesRead > 0) {
                    DWORD written = 0;
                    if (!WriteFile(hFile, buffer, bytesRead, &written, nullptr) || written != bytesRead) {
                        ok = false;
                        break;
                    }
                }
                CloseHandle(hFile);
                if (!ok) DeleteFileW(destPath.c_str());
            }
        }
    }

    WinHttpCloseHandle(hRequest);
    WinHttpCloseHandle(hConnect);
    WinHttpCloseHandle(hSession);
    return ok;
}

std::wstring NormalizeSym(std::wstring s) {
    auto eraseAll = [&](const wchar_t* sub) {
        size_t slen = wcslen(sub);
        size_t pos = 0;
        while ((pos = s.find(sub, pos)) != std::wstring::npos) {
            s.erase(pos, slen);
        }
    };
    eraseAll(L" __ptr64");
    eraseAll(L"__ptr64");
    while (!s.empty() && s.back() == L' ') s.pop_back();
    return s;
}

struct EnumCtx {
    DWORD64 baseAddr;
    const std::unordered_map<std::wstring, std::wstring>* normToOrig;
    std::unordered_map<std::wstring, DWORD64>* found;
};

BOOL CALLBACK EnumSymCallback(PSYMBOL_INFOW pSymInfo, ULONG /*SymbolSize*/, PVOID UserContext) {
    auto* ctx = static_cast<EnumCtx*>(UserContext);
    if (!pSymInfo || !pSymInfo->NameLen) return TRUE;

    std::wstring rawName(pSymInfo->Name, pSymInfo->NameLen);
    auto check = [&](const std::wstring& candidate) -> bool {
        auto it = ctx->normToOrig->find(NormalizeSym(candidate));
        if (it != ctx->normToOrig->end()) {
            (*ctx->found)[it->second] = pSymInfo->Address - ctx->baseAddr;
            return true;
        }
        return false;
    };

    if (!check(rawName)) {
        wchar_t undec[2048]{};
        DWORD ulen = UnDecorateSymbolNameW(rawName.c_str(), undec, ARRAYSIZE(undec), UNDNAME_COMPLETE);
        if (ulen > 0) {
            check(std::wstring(undec, ulen));
        }
    }
    return (ctx->found->size() < ctx->normToOrig->size()) ? TRUE : FALSE;
}

bool ParsePdbWithDbgHelp(const std::wstring& pdbDir,
                         HMODULE module,
                         const std::vector<std::wstring>& symbolNames,
                         std::unordered_map<std::wstring, DWORD64>& outRvas) {
    wchar_t modPath[MAX_PATH]{};
    if (!GetModuleFileNameW(module, modPath, MAX_PATH)) return false;

    HANDLE hProc = reinterpret_cast<HANDLE>(static_cast<uintptr_t>(GetCurrentThreadId()) | 0x40000000ULL);
    SymSetOptions(SYMOPT_EXACT_SYMBOLS);
    if (!SymInitializeW(hProc, pdbDir.c_str(), FALSE)) {
        return false;
    }

    const DWORD64 fakeBase = 0x10000000ULL;
    DWORD64 loaded = SymLoadModuleExW(hProc, nullptr, modPath, nullptr, fakeBase, 0, nullptr, 0);
    if (loaded != 0) {
        std::unordered_map<std::wstring, std::wstring> normToOrig;
        for (const auto& s : symbolNames) normToOrig[NormalizeSym(s)] = s;
        EnumCtx ctx{loaded, &normToOrig, &outRvas};
        SymEnumSymbolsW(hProc, loaded, L"*", EnumSymCallback, &ctx);
        SymUnloadModule64(hProc, loaded);
    }

    SymCleanup(hProc);
    return !outRvas.empty();
}

}  // namespace

bool ResolveModuleSymbols(HMODULE module,
                          const std::vector<std::wstring>& symbolNames,
                          std::unordered_map<std::wstring, void*>& outAddresses) {
    if (!module || symbolNames.empty()) return false;

    PdbIdentity id{};
    if (!ExtractPdbIdentity(module, id)) return false;

    std::wstring cacheDir = GetSymbolsCacheDir();
    std::wstring cachePath = cacheDir + L"\\" + id.pdbName + L"_" + id.guidAge + L".cache";

    std::unordered_map<std::wstring, DWORD64> rvas;
    LoadCache(cachePath, rvas);

    bool allCached = true;
    for (const auto& name : symbolNames) {
        if (rvas.find(name) == rvas.end()) {
            allCached = false;
            break;
        }
    }

    if (!allCached) {
        wchar_t tempDir[MAX_PATH]{};
        GetTempPathW(MAX_PATH, tempDir);
        std::wstring symTempDir = std::wstring(tempDir) + L"tlp_sym_" + id.guidAge;
        CreateDirectoryW(symTempDir.c_str(), nullptr);
        std::wstring pdbPath = symTempDir + L"\\" + id.pdbName;

        if (DownloadPdb(id, pdbPath)) {
            ParsePdbWithDbgHelp(symTempDir, module, symbolNames, rvas);
            DeleteFileW(pdbPath.c_str());
        }
        RemoveDirectoryW(symTempDir.c_str());

        if (!rvas.empty()) {
            SaveCache(cachePath, rvas);
        }
    }

    auto* base = reinterpret_cast<BYTE*>(module);
    for (const auto& name : symbolNames) {
        auto it = rvas.find(name);
        if (it != rvas.end() && it->second != 0) {
            outAddresses[name] = base + it->second;
        }
    }
    return !outAddresses.empty();
}

}  // namespace SymbolResolver
