#include "updater.h"
#include "taskbar_backend.h"

#include <bcrypt.h>
#include <wincrypt.h>
#include <winhttp.h>

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <mutex>

#pragma comment(lib, "winhttp.lib")
#pragma comment(lib, "crypt32.lib")
#pragma comment(lib, "bcrypt.lib")

namespace Updater {
namespace {

constexpr int kResReleaseCert = 103;
constexpr wchar_t kExpectedCertSha256[] = L"18433D307B60C6962508C20E35E36206851BF69E2683A24FA43B2EC689AE69CA";
constexpr size_t kMaxManifestBytes = 256 * 1024;
constexpr size_t kMaxDownloadBytes = 32 * 1024 * 1024;

struct VerifiedRelease {
    bool valid = false;
    std::wstring version;
    std::wstring notes;
    std::wstring assetName;
    std::wstring assetUrl;
    std::wstring expectedSha256;
    size_t expectedSize = 0;
};

std::mutex g_updateMutex;
VerifiedRelease g_verified;
std::atomic<bool> g_busy{false};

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

bool ComputeSha256(const BYTE* data, size_t len, BYTE outHash[32], std::wstring* outHexUpper = nullptr) {
    BCRYPT_ALG_HANDLE hAlg = nullptr;
    BCRYPT_HASH_HANDLE hHash = nullptr;
    bool ok = false;
    if (BCryptOpenAlgorithmProvider(&hAlg, BCRYPT_SHA256_ALGORITHM, nullptr, 0) == 0) {
        if (BCryptCreateHash(hAlg, &hHash, nullptr, 0, nullptr, 0, 0) == 0) {
            if ((len == 0 || BCryptHashData(hHash, const_cast<PUCHAR>(data), static_cast<ULONG>(len), 0) == 0) &&
                BCryptFinishHash(hHash, outHash, 32, 0) == 0) {
                ok = true;
                if (outHexUpper) {
                    static constexpr wchar_t kHex[] = L"0123456789ABCDEF";
                    outHexUpper->clear();
                    outHexUpper->reserve(64);
                    for (int i = 0; i < 32; ++i) {
                        outHexUpper->push_back(kHex[(outHash[i] >> 4) & 0xF]);
                        outHexUpper->push_back(kHex[outHash[i] & 0xF]);
                    }
                }
            }
            BCryptDestroyHash(hHash);
        }
        BCryptCloseAlgorithmProvider(hAlg, 0);
    }
    return ok;
}

bool IsAllowedUpdateHost(const std::wstring& host) {
    std::wstring h = ToLower(host);
    return h == L"api.github.com" || h == L"github.com" ||
           h == L"objects.githubusercontent.com" ||
           h == L"release-assets.githubusercontent.com";
}

bool HttpGetBytes(const std::wstring& url, size_t maxBytes, std::vector<BYTE>& outBytes, std::wstring& outError, bool acceptGithubJson = false) {
    outBytes.clear();
    URL_COMPONENTSW uc{sizeof(uc)};
    wchar_t hostBuf[256]{};
    wchar_t pathBuf[2048]{};
    uc.lpszHostName = hostBuf;
    uc.dwHostNameLength = ARRAYSIZE(hostBuf);
    uc.lpszUrlPath = pathBuf;
    uc.dwUrlPathLength = ARRAYSIZE(pathBuf);
    if (!WinHttpCrackUrl(url.c_str(), static_cast<DWORD>(url.size()), 0, &uc) || uc.nScheme != INTERNET_SCHEME_HTTPS) {
        outError = L"更新地址无效（仅允许 HTTPS）";
        return false;
    }
    std::wstring host(hostBuf, uc.dwHostNameLength);
    if (!IsAllowedUpdateHost(host)) {
        outError = L"拒绝访问非受信任更新域名";
        return false;
    }

    HINTERNET hSession = WinHttpOpen(L"Lixing-TaskbarLabelPicker/0.3.0",
                                     WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY,
                                     WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0);
    if (!hSession) { outError = L"无法初始化网络会话"; return false; }
    WinHttpSetTimeouts(hSession, 10000, 10000, 15000, 25000);

    HINTERNET hConnect = WinHttpConnect(hSession, host.c_str(), uc.nPort ? uc.nPort : INTERNET_DEFAULT_HTTPS_PORT, 0);
    if (!hConnect) { WinHttpCloseHandle(hSession); outError = L"无法连接更新服务器"; return false; }

    std::wstring path(pathBuf, uc.dwUrlPathLength);
    HINTERNET hReq = WinHttpOpenRequest(hConnect, L"GET", path.c_str(), nullptr,
                                        WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES, WINHTTP_FLAG_SECURE);
    if (!hReq) { WinHttpCloseHandle(hConnect); WinHttpCloseHandle(hSession); outError = L"无法创建更新请求"; return false; }

    DWORD redir = WINHTTP_OPTION_REDIRECT_POLICY_ALWAYS;
    WinHttpSetOption(hReq, WINHTTP_OPTION_REDIRECT_POLICY, &redir, sizeof(redir));
    std::wstring headers = acceptGithubJson
        ? L"Accept: application/vnd.github+json\r\n"
        : L"Accept: application/octet-stream\r\n";

    bool ok = false;
    if (WinHttpSendRequest(hReq, headers.c_str(), static_cast<DWORD>(headers.size()), WINHTTP_NO_REQUEST_DATA, 0, 0, 0) &&
        WinHttpReceiveResponse(hReq, nullptr)) {
        DWORD status = 0, ssz = sizeof(status);
        WinHttpQueryHeaders(hReq, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
                            WINHTTP_HEADER_NAME_BY_INDEX, &status, &ssz, WINHTTP_NO_HEADER_INDEX);
        if (status == 200) {
            BYTE buf[32768];
            DWORD rd = 0;
            ok = true;
            while (WinHttpReadData(hReq, buf, sizeof(buf), &rd) && rd > 0) {
                if (outBytes.size() + rd > maxBytes) {
                    outError = L"更新内容体积超出安全限制";
                    ok = false;
                    break;
                }
                outBytes.insert(outBytes.end(), buf, buf + rd);
            }
        } else {
            outError = L"获取更新失败（HTTP " + std::to_wstring(status) + L"）";
        }
    } else {
        outError = L"网络连接失败或超时，请稍后重试";
    }

    WinHttpCloseHandle(hReq);
    WinHttpCloseHandle(hConnect);
    WinHttpCloseHandle(hSession);
    return ok;
}

bool LoadEmbeddedCertificate(HMODULE selfModule, std::vector<BYTE>& outDer) {
    HRSRC res = FindResourceW(selfModule, MAKEINTRESOURCEW(kResReleaseCert), RT_RCDATA);
    if (!res) return false;
    HGLOBAL loaded = LoadResource(selfModule, res);
    if (!loaded) return false;
    const BYTE* ptr = static_cast<const BYTE*>(LockResource(loaded));
    DWORD sz = SizeofResource(selfModule, res);
    if (!ptr || sz == 0 || sz > 16384) return false;
    outDer.assign(ptr, ptr + sz);
    return true;
}

// Find download URL of an asset by exact filename inside GitHub Releases JSON
std::wstring FindGithubAssetUrl(const std::wstring& releaseJson, const std::wstring& fileName) {
    std::wstring needle = L"\"name\":\"" + fileName + L"\"";
    std::wstring needleSp = L"\"name\": \"" + fileName + L"\"";
    auto pos = releaseJson.find(needle);
    if (pos == std::wstring::npos) pos = releaseJson.find(needleSp);
    if (pos == std::wstring::npos) return {};
    auto dl = releaseJson.find(L"\"browser_download_url\"", pos);
    if (dl == std::wstring::npos || dl - pos > 4096) return {};
    std::wstring sub = L"{" + releaseJson.substr(dl, std::min<size_t>(1024, releaseJson.size() - dl)) + L"}";
    return TaskbarBackend::ExtractJsonString(sub, L"browser_download_url");
}

// Find portable artifact metadata inside verified lixing-update-manifest.json
bool ExtractPortableArtifact(const std::wstring& manifestJson, std::wstring& outName, std::wstring& outSha256, size_t& outSize) {
    auto pos = manifestJson.find(L"\"kind\"");
    while (pos != std::wstring::npos) {
        auto objStart = manifestJson.rfind(L'{', pos);
        auto objEnd = manifestJson.find(L'}', pos);
        if (objStart != std::wstring::npos && objEnd != std::wstring::npos && objEnd > objStart) {
            std::wstring obj = manifestJson.substr(objStart, objEnd - objStart + 1);
            std::wstring kind = TaskbarBackend::ExtractJsonString(obj, L"kind");
            if (kind == L"portable") {
                outName = TaskbarBackend::ExtractJsonString(obj, L"name");
                outSha256 = ToLower(TaskbarBackend::ExtractJsonString(obj, L"sha256"));
                auto szPos = obj.find(L"\"size\"");
                if (szPos != std::wstring::npos) {
                    auto colon = obj.find(L':', szPos);
                    if (colon != std::wstring::npos) {
                        outSize = static_cast<size_t>(_wcstoui64(obj.c_str() + colon + 1, nullptr, 10));
                    }
                }
                return !outName.empty() && outSha256.size() == 64 && outSize > 0;
            }
        }
        pos = manifestJson.find(L"\"kind\"", pos + 6);
    }
    return false;
}

void PostUpdateJson(HWND hwnd, const std::wstring& state, const std::wstring& message,
                    const std::wstring& latestVersion = L"", const std::wstring& notes = L"") {
    if (!hwnd) return;
    std::wstring s;
    s.reserve(256 + message.size() + notes.size());
    s += L"{\"type\":\"updateStatus\",\"state\":\"";
    s += TaskbarBackend::JsonEscape(state);
    s += L"\",\"current\":\"";
    s += kAppVersion;
    s += L"\",\"latest\":\"";
    s += TaskbarBackend::JsonEscape(latestVersion);
    s += L"\",\"message\":\"";
    s += TaskbarBackend::JsonEscape(message);
    s += L"\",\"notes\":\"";
    s += TaskbarBackend::JsonEscape(notes);
    s += L"\"}";
    auto* payload = new std::wstring(std::move(s));
    PostMessageW(hwnd, WM_UPDATE_STATUS, 0, reinterpret_cast<LPARAM>(payload));
}

}  // namespace

int CompareSemver(const std::wstring& a, const std::wstring& b) {
    int av[3]{}, bv[3]{};
    swscanf_s(a.c_str(), L"%d.%d.%d", &av[0], &av[1], &av[2]);
    swscanf_s(b.c_str(), L"%d.%d.%d", &bv[0], &bv[1], &bv[2]);
    for (int i = 0; i < 3; ++i) {
        if (av[i] != bv[i]) return (av[i] > bv[i]) ? 1 : -1;
    }
    return 0;
}

bool VerifyManifestSignature(const std::vector<BYTE>& certDer,
                             const std::vector<BYTE>& manifestBytes,
                             const std::vector<BYTE>& sigBytes,
                             std::wstring& outError) {
    if (certDer.empty() || manifestBytes.empty() || sigBytes.empty()) {
        outError = L"证书、清单或签名数据为空";
        return false;
    }
    // 1. Pin embedded certificate SHA-256 to fixed Lixing release identity
    BYTE certHash[32]{};
    std::wstring certHex;
    if (!ComputeSha256(certDer.data(), certDer.size(), certHash, &certHex) || certHex != kExpectedCertSha256) {
        outError = L"内置发布证书指纹校验失败";
        return false;
    }
    // 2. Import X.509 RSA public key into CNG BCrypt
    PCCERT_CONTEXT pCert = CertCreateCertificateContext(X509_ASN_ENCODING | PKCS_7_ASN_ENCODING,
                                                        certDer.data(), static_cast<DWORD>(certDer.size()));
    if (!pCert) {
        outError = L"无法解析内置发布证书";
        return false;
    }
    BCRYPT_KEY_HANDLE hPubKey = nullptr;
    BOOL imported = CryptImportPublicKeyInfoEx2(X509_ASN_ENCODING, &pCert->pCertInfo->SubjectPublicKeyInfo,
                                                0, nullptr, &hPubKey);
    CertFreeCertificateContext(pCert);
    if (!imported || !hPubKey) {
        outError = L"无法导入发布证书公钥";
        return false;
    }
    // 3. Hash manifest bytes with SHA-256 and verify RSA PKCS#1 v1.5 signature
    BYTE digest[32]{};
    bool ok = false;
    if (ComputeSha256(manifestBytes.data(), manifestBytes.size(), digest)) {
        BCRYPT_PKCS1_PADDING_INFO pad{BCRYPT_SHA256_ALGORITHM};
        NTSTATUS st = BCryptVerifySignature(hPubKey, &pad, digest, sizeof(digest),
                                            const_cast<PUCHAR>(sigBytes.data()),
                                            static_cast<ULONG>(sigBytes.size()),
                                            BCRYPT_PAD_PKCS1);
        if (st == 0) {
            ok = true;
        } else {
            outError = L"版本清单签名校验失败（文件可能被篡改）";
        }
    } else {
        outError = L"计算清单摘要失败";
    }
    BCryptDestroyKey(hPubKey);
    return ok;
}

void CheckForUpdatesAsync(HMODULE selfModule, HWND notifyHwnd) {
    if (g_busy.exchange(true)) return;
    PostUpdateJson(notifyHwnd, L"checking", L"正在检查更新并验证数字签名…");

    struct Params { HMODULE mod; HWND hwnd; };
    auto* p = new Params{selfModule, notifyHwnd};
    HANDLE th = CreateThread(nullptr, 0, [](LPVOID arg) -> DWORD {
        auto* params = static_cast<Params*>(arg);
        HMODULE mod = params->mod;
        HWND hwnd = params->hwnd;
        delete params;

        std::vector<BYTE> certDer;
        if (!LoadEmbeddedCertificate(mod, certDer)) {
            PostUpdateJson(hwnd, L"error", L"内置发布证书缺失");
            g_busy = false;
            return 0;
        }

        std::vector<BYTE> relBytes;
        std::wstring err;
        if (!HttpGetBytes(L"https://api.github.com/repos/Cormor/TaskbarLabelPicker/releases/latest",
                          512 * 1024, relBytes, err, true)) {
            PostUpdateJson(hwnd, L"error", err);
            g_busy = false;
            return 0;
        }
        std::wstring relJson = Utf8ToWide(std::string(reinterpret_cast<const char*>(relBytes.data()), relBytes.size()));
        std::wstring manifestUrl = FindGithubAssetUrl(relJson, L"lixing-update-manifest.json");
        std::wstring sigUrl = FindGithubAssetUrl(relJson, L"lixing-update-manifest.sig");
        if (manifestUrl.empty() || sigUrl.empty()) {
            PostUpdateJson(hwnd, L"error", L"最新版本未包含签名清单，已拒绝继续");
            g_busy = false;
            return 0;
        }

        std::vector<BYTE> manifestBytes, sigBytes;
        if (!HttpGetBytes(manifestUrl, kMaxManifestBytes, manifestBytes, err) ||
            !HttpGetBytes(sigUrl, 4096, sigBytes, err)) {
            PostUpdateJson(hwnd, L"error", err);
            g_busy = false;
            return 0;
        }

        if (!VerifyManifestSignature(certDer, manifestBytes, sigBytes, err)) {
            PostUpdateJson(hwnd, L"error", err);
            g_busy = false;
            return 0;
        }

        std::wstring manifestJson = Utf8ToWide(std::string(reinterpret_cast<const char*>(manifestBytes.data()), manifestBytes.size()));
        std::wstring appId = TaskbarBackend::ExtractJsonString(manifestJson, L"appId");
        std::wstring platform = TaskbarBackend::ExtractJsonString(manifestJson, L"platform");
        std::wstring arch = TaskbarBackend::ExtractJsonString(manifestJson, L"arch");
        std::wstring channel = TaskbarBackend::ExtractJsonString(manifestJson, L"channel");
        std::wstring latestVer = TaskbarBackend::ExtractJsonString(manifestJson, L"version");

        if (appId != L"TaskbarLabelPicker" || platform != L"win32" || arch != L"x64" || channel != L"stable" || latestVer.empty()) {
            PostUpdateJson(hwnd, L"error", L"已验签清单目标平台或应用标识不匹配");
            g_busy = false;
            return 0;
        }

        std::wstring assetName, sha256;
        size_t assetSize = 0;
        if (!ExtractPortableArtifact(manifestJson, assetName, sha256, assetSize)) {
            PostUpdateJson(hwnd, L"error", L"清单中缺少有效的单文件交付条目");
            g_busy = false;
            return 0;
        }
        std::wstring assetUrl = FindGithubAssetUrl(relJson, assetName);
        if (assetUrl.empty()) {
            PostUpdateJson(hwnd, L"error", L"发布页中未找到清单声明的交付文件：" + assetName);
            g_busy = false;
            return 0;
        }

        // Extract release notes snippet for display
        std::wstring notes;
        auto notesPos = manifestJson.find(L"\"notes\"");
        if (notesPos != std::wstring::npos) {
            std::wstring sub = L"{" + manifestJson.substr(notesPos, std::min<size_t>(4096, manifestJson.size() - notesPos)) + L"}";
            notes = TaskbarBackend::ExtractJsonString(sub, L"notes");
        }

        if (CompareSemver(latestVer, kAppVersion) <= 0) {
            {
                std::lock_guard<std::mutex> lk(g_updateMutex);
                g_verified = VerifiedRelease{};
            }
            PostUpdateJson(hwnd, L"latest", L"已是最新版本（签名已验证）", latestVer, notes);
        } else {
            {
                std::lock_guard<std::mutex> lk(g_updateMutex);
                g_verified.valid = true;
                g_verified.version = latestVer;
                g_verified.notes = notes;
                g_verified.assetName = assetName;
                g_verified.assetUrl = assetUrl;
                g_verified.expectedSha256 = sha256;
                g_verified.expectedSize = assetSize;
            }
            PostUpdateJson(hwnd, L"available", L"发现已通过签名验证的新版本 v" + latestVer, latestVer, notes);
        }
        g_busy = false;
        return 0;
    }, p, 0, nullptr);
    if (th) CloseHandle(th);
    else { delete p; g_busy = false; }
}

void ApplyVerifiedUpdateAsync(HMODULE /*selfModule*/, HWND notifyHwnd) {
    VerifiedRelease target;
    {
        std::lock_guard<std::mutex> lk(g_updateMutex);
        if (!g_verified.valid) {
            PostUpdateJson(notifyHwnd, L"error", L"请先检查并验证更新清单");
            return;
        }
        target = g_verified;
    }
    if (g_busy.exchange(true)) return;
    PostUpdateJson(notifyHwnd, L"downloading", L"正在下载并校验 v" + target.version + L"…", target.version, target.notes);

    struct Params { VerifiedRelease rel; HWND hwnd; };
    auto* p = new Params{target, notifyHwnd};
    HANDLE th = CreateThread(nullptr, 0, [](LPVOID arg) -> DWORD {
        auto* params = static_cast<Params*>(arg);
        VerifiedRelease rel = params->rel;
        HWND hwnd = params->hwnd;
        delete params;

        std::vector<BYTE> bin;
        std::wstring err;
        if (!HttpGetBytes(rel.assetUrl, kMaxDownloadBytes, bin, err)) {
            PostUpdateJson(hwnd, L"error", err, rel.version, rel.notes);
            g_busy = false;
            return 0;
        }
        if (bin.size() != rel.expectedSize) {
            PostUpdateJson(hwnd, L"error", L"下载文件大小与已签名清单不一致，已中止替换", rel.version, rel.notes);
            g_busy = false;
            return 0;
        }
        BYTE hash[32]{};
        std::wstring hexUpper;
        if (!ComputeSha256(bin.data(), bin.size(), hash, &hexUpper) || ToLower(hexUpper) != rel.expectedSha256) {
            PostUpdateJson(hwnd, L"error", L"下载文件 SHA-256 校验失败，已中止替换", rel.version, rel.notes);
            g_busy = false;
            return 0;
        }

        wchar_t selfPath[MAX_PATH]{};
        if (!GetModuleFileNameW(nullptr, selfPath, MAX_PATH)) {
            PostUpdateJson(hwnd, L"error", L"无法定位当前程序路径", rel.version, rel.notes);
            g_busy = false;
            return 0;
        }
        std::wstring curExe(selfPath);
        std::wstring newExe = curExe + L".new";
        std::wstring oldExe = curExe + L".old";

        HANDLE hf = CreateFileW(newExe.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (hf == INVALID_HANDLE_VALUE) {
            PostUpdateJson(hwnd, L"error", L"无法写入更新临时文件（目录可能无写权限）", rel.version, rel.notes);
            g_busy = false;
            return 0;
        }
        DWORD written = 0;
        BOOL wok = WriteFile(hf, bin.data(), static_cast<DWORD>(bin.size()), &written, nullptr) && written == bin.size();
        CloseHandle(hf);
        if (!wok) {
            DeleteFileW(newExe.c_str());
            PostUpdateJson(hwnd, L"error", L"写入更新文件失败", rel.version, rel.notes);
            g_busy = false;
            return 0;
        }

        DeleteFileW(oldExe.c_str());
        if (!MoveFileExW(curExe.c_str(), oldExe.c_str(), MOVEFILE_REPLACE_EXISTING)) {
            DeleteFileW(newExe.c_str());
            PostUpdateJson(hwnd, L"error", L"无法替换当前可执行文件", rel.version, rel.notes);
            g_busy = false;
            return 0;
        }
        if (!MoveFileExW(newExe.c_str(), curExe.c_str(), MOVEFILE_REPLACE_EXISTING)) {
            MoveFileExW(oldExe.c_str(), curExe.c_str(), MOVEFILE_REPLACE_EXISTING);
            PostUpdateJson(hwnd, L"error", L"无法完成新版本原子切换，已回滚原版本", rel.version, rel.notes);
            g_busy = false;
            return 0;
        }

        // Launch the updated single-file EXE detached and exit this instance
        std::wstring cmd = L"\"" + curExe + L"\"";
        STARTUPINFOW si{sizeof(si)};
        PROCESS_INFORMATION pi{};
        if (CreateProcessW(curExe.c_str(), cmd.data(), nullptr, nullptr, FALSE,
                           CREATE_NEW_PROCESS_GROUP | DETACHED_PROCESS, nullptr, nullptr, &si, &pi)) {
            CloseHandle(pi.hThread);
            CloseHandle(pi.hProcess);
            PostMessageW(hwnd, WM_USER + 99, 0, 0);
        } else {
            PostUpdateJson(hwnd, L"error", L"新版本已就绪但自动拉起失败，请手动重新打开", rel.version, rel.notes);
        }
        g_busy = false;
        return 0;
    }, p, 0, nullptr);
    if (th) CloseHandle(th);
    else { delete p; g_busy = false; }
}

}  // namespace Updater
