#include <windows.h>
#include <cstdio>
#include <fstream>
#include <iostream>
#include <vector>

#include "../app/taskbar_backend.h"
#include "../app/updater.h"

#define CHECK(cond, msg) do { if (!(cond)) { std::wcerr << L"FAIL: " << msg << L"\n"; return 1; } } while (0)

static std::vector<BYTE> ReadAllBytes(const wchar_t* path) {
    std::ifstream f(path, std::ios::binary);
    return std::vector<BYTE>((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
}

int wmain() {
    // 1. Robust JSON parsing (\uXXXX, escaped quotes, brackets inside strings)
    std::wstring j1 = L"{\"cmd\":\"batchSet\",\"field\":\"icon\",\"value\":true,\"identities\":[\"path:C:\\\\Program Files\\\\App [1]\\\\test.exe\",\"id:\\u4efb\\u52a1\\u680f\"]}";
    CHECK(TaskbarBackend::ExtractJsonString(j1, L"cmd") == L"batchSet", L"JSON cmd");
    CHECK(TaskbarBackend::ExtractJsonBool(j1, L"value", false) == true, L"JSON bool");
    auto arr = TaskbarBackend::ExtractJsonStringArray(j1, L"identities");
    CHECK(arr.size() == 2, L"JSON array size with embedded bracket");
    CHECK(arr[0] == L"path:C:\\Program Files\\App [1]\\test.exe", L"JSON array[0] bracket & backslash");
    CHECK(arr[1] == L"id:任务栏", L"JSON array[1] \\uXXXX unicode decode");

    // 2. Stable key & *PID filtering
    CHECK(TaskbarBackend::IsStableKey(L"id:MSEdge"), L"id:MSEdge stable");
    CHECK(TaskbarBackend::IsStableKey(L"path:C:\\Windows\\notepad.exe"), L"path stable");
    CHECK(!TaskbarBackend::IsStableKey(L"id:*PID9912"), L"id:*PID rejected");
    CHECK(!TaskbarBackend::IsStableKey(L"window:12345"), L"window: rejected");

    // 3. Uppercase SHA-256 history hash matches TaskbarBridge.cs
    // SHA256("ID:MSEDGE") = 04689409886E984562182591FDBABC3301C6592457E0CB30A3406507C53F0365
    std::wstring edgeHash = TaskbarBackend::HistoryHashUpper(L"id:MSEdge");
    CHECK(edgeHash == L"04689409886E984562182591FDBABC3301C6592457E0CB30A3406507C53F0365",
          L"Uppercase history hash must match TaskbarBridge.cs");

    // 4. AutoStack encode/decode (original 3-field format + legacy fallback)
    AutoStackEntry aseIn{L"id:msedge", L"id:msedge", true};
    std::wstring encoded = TaskbarBackend::EncodeAutoStackRule(aseIn);
    AutoStackEntry aseOut{};
    CHECK(TaskbarBackend::DecodeAutoStackRule(encoded, aseOut), L"Decode 3-field auto-stack");
    CHECK(aseOut.iconKey == L"id:msedge" && aseOut.stackKey == L"id:msedge" && aseOut.restoreSeparate == true,
          L"Roundtrip auto-stack restoreSeparate=true");
    AutoStackEntry aseLegacy{};
    CHECK(TaskbarBackend::DecodeAutoStackRule(L"auto-stack:id:chrome", aseLegacy), L"Decode legacy auto-stack");
    CHECK(aseLegacy.iconKey == L"id:chrome" && !aseLegacy.restoreSeparate, L"Legacy auto-stack fields");

    // 5. Semver comparison
    CHECK(Updater::CompareSemver(L"0.3.0", L"0.2.13") > 0, L"0.3.0 > 0.2.13");
    CHECK(Updater::CompareSemver(L"0.3.0", L"0.3.0") == 0, L"0.3.0 == 0.3.0");
    CHECK(Updater::CompareSemver(L"0.2.9", L"0.3.0") < 0, L"0.2.9 < 0.3.0");

    // 6. Real CNG RSA-3072 PKCS#1 SHA-256 signature verification (valid + tampered)
    auto cert = ReadAllBytes(L"C:\\Users\\12984\\Documents\\AI\\TaskbarLabelPicker\\resources\\windows-x64\\update\\release-certificate.cer");
    auto manifest = ReadAllBytes(L"E:\\AI\\TaskbarLabelPickerRelease_v020\\v0.2.13\\lixing-update-manifest.json");
    auto sig = ReadAllBytes(L"E:\\AI\\TaskbarLabelPickerRelease_v020\\v0.2.13\\lixing-update-manifest.sig");
    CHECK(!cert.empty() && !manifest.empty() && sig.size() == 384, L"Load real signed release fixtures");
    std::wstring err;
    CHECK(Updater::VerifyManifestSignature(cert, manifest, sig, err), L"Valid signature must pass");
    manifest[manifest.size() / 2] ^= 0x01;
    CHECK(!Updater::VerifyManifestSignature(cert, manifest, sig, err), L"Tampered manifest must fail");

    std::wcout << L"ALL 6 BACKEND & UPDATER UNIT TESTS PASSED!\n";
    return 0;
}
