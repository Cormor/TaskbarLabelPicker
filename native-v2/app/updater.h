#pragma once
#include <windows.h>

#include <string>
#include <vector>

// Message posted back to main HWND with heap-allocated std::wstring* JSON payload
constexpr UINT WM_UPDATE_STATUS = WM_USER + 5;

namespace Updater {

void CheckForUpdatesAsync(HMODULE selfModule, HWND notifyHwnd);
void ApplyVerifiedUpdateAsync(HMODULE selfModule, HWND notifyHwnd);

// Exposed for unit testing
bool VerifyManifestSignature(const std::vector<BYTE>& certDer,
                             const std::vector<BYTE>& manifestBytes,
                             const std::vector<BYTE>& sigBytes,
                             std::wstring& outError);
int CompareSemver(const std::wstring& a, const std::wstring& b);

}  // namespace Updater
