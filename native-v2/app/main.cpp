#include <windows.h>
#include <dwmapi.h>
#include <shellapi.h>
#include <shlwapi.h>

#include <atomic>
#include <string>

#include "taskbar_backend.h"
#include "updater.h"
#include "webview2_min.h"

#pragma comment(lib, "user32.lib")
#pragma comment(lib, "gdi32.lib")
#pragma comment(lib, "shell32.lib")

namespace {

constexpr wchar_t kWndClass[] = L"LixingTaskbarLabelPickerMainWnd";
constexpr wchar_t kMutexName[] = L"Local\\Lixing.TaskbarLabelPicker.SingleInstance";
constexpr UINT WM_TRAYICON = WM_USER + 1;
constexpr UINT WM_REFRESH_UI = WM_USER + 2;
constexpr UINT WM_SHOW_MAIN = WM_USER + 3;
constexpr UINT WM_STATE_READY = WM_USER + 4;
constexpr UINT WM_EXIT_APP = WM_USER + 99;
constexpr UINT_PTR IDT_LIVE_DEBOUNCE = 2001;
constexpr UINT ID_TRAY_OPEN = 1001;
constexpr UINT ID_TRAY_EXIT = 1002;
constexpr int kResUiHtml = 102;
constexpr int kResAppIcon = 1;

HINSTANCE g_hInst = nullptr;
HWND g_hwnd = nullptr;
UINT g_wmTaskbarCreated = 0;
NOTIFYICONDATAW g_nid{};
TaskbarBackend* g_backend = nullptr;
ICoreWebView2Controller* g_wvController = nullptr;
ICoreWebView2* g_wv = nullptr;
bool g_wvCreating = false;
std::atomic<bool> g_exiting{false};
std::atomic<bool> g_reinjectInFlight{false};
std::atomic<bool> g_crashCircuitTripped{false};
std::atomic<bool> g_liveTimerArmed{false};
HANDLE g_stopEvent = nullptr;
HWINEVENTHOOK g_winEventShowHide = nullptr;
HWINEVENTHOOK g_winEventName = nullptr;

void AddTrayIcon(HWND hwnd);

bool RecordExplorerExitAndCheckCircuit() {
    static ULONGLONG s_windowStart = 0;
    static int s_exitCount = 0;
    ULONGLONG now = GetTickCount64();
    if (now - s_windowStart > 60000) {
        s_windowStart = now;
        s_exitCount = 0;
    }
    if (++s_exitCount >= 2) {
        g_crashCircuitTripped = true;
        return false;
    }
    return true;
}

void CALLBACK LiveWindowEventProc(HWINEVENTHOOK, DWORD event, HWND hwnd, LONG idObject, LONG idChild, DWORD, DWORD) {
    if (g_exiting || !g_hwnd || idObject != OBJID_WINDOW || idChild != CHILDID_SELF || !hwnd) return;
    if (hwnd == g_hwnd) return;
    if (event != EVENT_OBJECT_DESTROY) {
        if (GetAncestor(hwnd, GA_ROOT) != hwnd) return;
        LONG_PTR exStyle = GetWindowLongPtrW(hwnd, GWL_EXSTYLE);
        if ((exStyle & WS_EX_TOOLWINDOW) && !(exStyle & WS_EX_APPWINDOW)) return;
        if (GetWindow(hwnd, GW_OWNER) != nullptr && !(exStyle & WS_EX_APPWINDOW)) return;
    }
    // Throttle (do not starve under rapid title updates): only arm timer when not already armed.
    if (IsWindowVisible(g_hwnd)) {
        if (!g_liveTimerArmed.exchange(true)) {
            SetTimer(g_hwnd, IDT_LIVE_DEBOUNCE, 500, nullptr);
        }
    } else if (event == EVENT_OBJECT_SHOW || event == EVENT_OBJECT_DESTROY) {
        if (!g_liveTimerArmed.exchange(true)) {
            SetTimer(g_hwnd, IDT_LIVE_DEBOUNCE, 3500, nullptr);
        }
    }
}

void TriggerAsyncReinject() {
    if (g_exiting || !g_backend || g_crashCircuitTripped) return;
    if (g_reinjectInFlight.exchange(true)) return;
    HANDLE th = CreateThread(nullptr, 0, [](LPVOID) -> DWORD {
        static DWORD s_lastPid = 0;
        static int s_pidAttempts = 0;
        const DWORD delays[] = {500, 1500, 3000};
        for (DWORD delay : delays) {
            if (g_exiting) break;
            if (g_backend->IsHookActive()) break;
            HWND tray = FindWindowW(L"Shell_TrayWnd", nullptr);
            DWORD pid = 0;
            if (tray) GetWindowThreadProcessId(tray, &pid);
            if (pid != 0) {
                if (pid != s_lastPid) {
                    s_lastPid = pid;
                    s_pidAttempts = 0;
                }
                if (s_pidAttempts < 2) {
                    ++s_pidAttempts;
                    g_backend->EnsureHookInjected(g_hInst);
                }
            }
            if (g_stopEvent) {
                if (WaitForSingleObject(g_stopEvent, delay) == WAIT_OBJECT_0) break;
            } else {
                Sleep(delay);
            }
            if (g_backend->IsHookActive()) {
                if (g_hwnd && IsWindowVisible(g_hwnd)) {
                    PostMessageW(g_hwnd, WM_REFRESH_UI, 0, 0);
                }
                break;
            }
        }
        g_reinjectInFlight = false;
        return 0;
    }, nullptr, 0, nullptr);
    if (th) CloseHandle(th);
}

// Event-driven watcher: blocks on the current explorer.exe process handle (0% CPU)
// so even if TaskbarCreated is missed, restarting explorer.exe automatically re-injects.
DWORD WINAPI ExplorerWatchThread(LPVOID) {
    while (!g_exiting) {
        HWND tray = FindWindowW(L"Shell_TrayWnd", nullptr);
        DWORD pid = 0;
        if (tray) GetWindowThreadProcessId(tray, &pid);
        if (!pid) {
            if (g_stopEvent && WaitForSingleObject(g_stopEvent, 1000) == WAIT_OBJECT_0) break;
            continue;
        }
        if (g_backend && !g_backend->IsHookActive()) {
            TriggerAsyncReinject();
        }
        HANDLE hExplorer = OpenProcess(SYNCHRONIZE, FALSE, pid);
        if (!hExplorer) {
            if (g_stopEvent && WaitForSingleObject(g_stopEvent, 2000) == WAIT_OBJECT_0) break;
            continue;
        }
        HANDLE waits[2] = {g_stopEvent, hExplorer};
        DWORD w = WaitForMultipleObjects(g_stopEvent ? 2 : 1, g_stopEvent ? waits : &hExplorer, FALSE, INFINITE);
        CloseHandle(hExplorer);
        if (g_exiting || (g_stopEvent && w == WAIT_OBJECT_0)) break;

        // Crash circuit breaker: if explorer.exe exits >= 2 times within 60s, stop auto-reinjecting
        // so the user's taskbar can never get stuck in a blank crash loop.
        if (!RecordExplorerExitAndCheckCircuit()) {
            break;
        }

        // Explorer exited; wait for the new Shell_TrayWnd to appear, then re-inject.
        for (int i = 0; i < 30 && !g_exiting; ++i) {
            if (g_stopEvent && WaitForSingleObject(g_stopEvent, 500) == WAIT_OBJECT_0) break;
            HWND newTray = FindWindowW(L"Shell_TrayWnd", nullptr);
            DWORD newPid = 0;
            if (newTray) GetWindowThreadProcessId(newTray, &newPid);
            if (newPid && newPid != pid) {
                if (g_hwnd) AddTrayIcon(g_hwnd);
                TriggerAsyncReinject();
                break;
            }
        }
    }
    return 0;
}

std::wstring LoadEmbeddedHtml(HMODULE mod) {
    HRSRC res = FindResourceW(mod, MAKEINTRESOURCEW(kResUiHtml), RT_RCDATA);
    if (!res) return L"<h1>UI Resource Missing</h1>";
    HGLOBAL loaded = LoadResource(mod, res);
    if (!loaded) return L"<h1>UI Resource Load Failed</h1>";
    const char* data = static_cast<const char*>(LockResource(loaded));
    DWORD size = SizeofResource(mod, res);
    if (!data || size == 0) return L"<h1>UI Empty</h1>";
    int wlen = MultiByteToWideChar(CP_UTF8, 0, data, static_cast<int>(size), nullptr, 0);
    std::wstring html(wlen, L'\0');
    MultiByteToWideChar(CP_UTF8, 0, data, static_cast<int>(size), html.data(), wlen);
    return html;
}

std::atomic<bool> g_refreshInFlight{false};

void RequestAsyncStatePush(bool allowHiddenHistorySync = false) {
    if (!g_backend || !g_hwnd) return;
    if (!allowHiddenHistorySync && !g_wv) return;
    if (g_refreshInFlight.exchange(true)) return;
    HANDLE th = CreateThread(nullptr, 0, [](LPVOID) -> DWORD {
        CoInitializeEx(nullptr, COINIT_MULTITHREADED);
        auto* json = new std::wstring(g_backend->BuildStateJson());
        CoUninitialize();
        g_refreshInFlight = false;
        if (g_hwnd && g_wv && IsWindowVisible(g_hwnd)) {
            PostMessageW(g_hwnd, WM_STATE_READY, 0, reinterpret_cast<LPARAM>(json));
        } else {
            delete json;
        }
        return 0;
    }, nullptr, 0, nullptr);
    if (th) CloseHandle(th);
}

void PushStateToWebView() {
    RequestAsyncStatePush();
}

void ResizeWebView() {
    if (!g_wvController || !g_hwnd) return;
    RECT rc{};
    GetClientRect(g_hwnd, &rc);
    g_wvController->put_Bounds(rc);
}

// Simple COM ref-counted callback helpers
class WebMessageHandler : public ICoreWebView2WebMessageReceivedEventHandler {
    std::atomic<ULONG> ref_{1};
public:
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** ppv) override {
        if (riid == IID_IUnknown || riid == __uuidof(ICoreWebView2WebMessageReceivedEventHandler)) {
            *ppv = this;
            AddRef();
            return S_OK;
        }
        *ppv = nullptr;
        return E_NOINTERFACE;
    }
    ULONG STDMETHODCALLTYPE AddRef() override { return ++ref_; }
    ULONG STDMETHODCALLTYPE Release() override {
        ULONG r = --ref_;
        if (r == 0) delete this;
        return r;
    }
    HRESULT STDMETHODCALLTYPE Invoke(ICoreWebView2*, ICoreWebView2WebMessageReceivedEventArgs* args) override {
        LPWSTR json = nullptr;
        if (SUCCEEDED(args->get_WebMessageAsJson(&json)) && json) {
            if (g_backend) {
                std::wstring msg(json);
                bool shouldPush = g_backend->HandleWebMessage(msg, g_hwnd);
                if (!g_backend->IsHookActive() &&
                    (msg.find(L"\"setRule\"") != std::wstring::npos ||
                     msg.find(L"\"batchSet\"") != std::wstring::npos ||
                     msg.find(L"\"clearItems\"") != std::wstring::npos)) {
                    TriggerAsyncReinject();
                }
                if (shouldPush) {
                    PushStateToWebView();
                }
            }
            CoTaskMemFree(json);
        }
        return S_OK;
    }
};

class ControllerCompletedHandler : public ICoreWebView2CreateCoreWebView2ControllerCompletedHandler {
    std::atomic<ULONG> ref_{1};
public:
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** ppv) override {
        if (riid == IID_IUnknown || riid == __uuidof(ICoreWebView2CreateCoreWebView2ControllerCompletedHandler)) {
            *ppv = this;
            AddRef();
            return S_OK;
        }
        *ppv = nullptr;
        return E_NOINTERFACE;
    }
    ULONG STDMETHODCALLTYPE AddRef() override { return ++ref_; }
    ULONG STDMETHODCALLTYPE Release() override {
        ULONG r = --ref_;
        if (r == 0) delete this;
        return r;
    }
    HRESULT STDMETHODCALLTYPE Invoke(HRESULT hr, ICoreWebView2Controller* controller) override {
        g_wvCreating = false;
        if (FAILED(hr) || !controller) return S_OK;
        g_wvController = controller;
        g_wvController->AddRef();
        g_wvController->get_CoreWebView2(&g_wv);
        if (g_wv) {
            ICoreWebView2Settings* settings = nullptr;
            if (SUCCEEDED(g_wv->get_Settings(&settings)) && settings) {
                settings->put_AreDefaultContextMenusEnabled(FALSE);
                settings->put_IsStatusBarEnabled(FALSE);
                settings->Release();
            }
            EventRegistrationToken tok{};
            auto* msgHandler = new WebMessageHandler();
            g_wv->add_WebMessageReceived(msgHandler, &tok);
            msgHandler->Release();

            ResizeWebView();
            g_wvController->put_IsVisible(TRUE);
            std::wstring uiUrl = L"file:///" + g_backend->GetRuntimeDir() + L"/ui.html";
            for (auto& ch : uiUrl) { if (ch == L'\\') ch = L'/'; }
            g_wv->Navigate(uiUrl.c_str());
        }
        return S_OK;
    }
};

class EnvCompletedHandler : public ICoreWebView2CreateCoreWebView2EnvironmentCompletedHandler {
    std::atomic<ULONG> ref_{1};
public:
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** ppv) override {
        if (riid == IID_IUnknown || riid == __uuidof(ICoreWebView2CreateCoreWebView2EnvironmentCompletedHandler)) {
            *ppv = this;
            AddRef();
            return S_OK;
        }
        *ppv = nullptr;
        return E_NOINTERFACE;
    }
    ULONG STDMETHODCALLTYPE AddRef() override { return ++ref_; }
    ULONG STDMETHODCALLTYPE Release() override {
        ULONG r = --ref_;
        if (r == 0) delete this;
        return r;
    }
    HRESULT STDMETHODCALLTYPE Invoke(HRESULT hr, ICoreWebView2Environment* env) override {
        if (FAILED(hr) || !env || !g_hwnd) {
            g_wvCreating = false;
            return S_OK;
        }
        auto* ctrlHandler = new ControllerCompletedHandler();
        env->CreateCoreWebView2Controller(g_hwnd, ctrlHandler);
        ctrlHandler->Release();
        return S_OK;
    }
};

void EnsureWebViewCreated() {
    if (g_wv || g_wvCreating || !g_hwnd || !g_backend) return;
    g_wvCreating = true;
    std::wstring userData = g_backend->GetRuntimeDir() + L"\\wv2";
    auto* envHandler = new EnvCompletedHandler();
    HRESULT hr = CreateSystemWebView2Environment(userData.c_str(), envHandler);
    envHandler->Release();
    if (FAILED(hr)) {
        g_wvCreating = false;
    }
}

void AddTrayIcon(HWND hwnd) {
    ZeroMemory(&g_nid, sizeof(g_nid));
    g_nid.cbSize = sizeof(g_nid);
    g_nid.hWnd = hwnd;
    g_nid.uID = 1;
    g_nid.uFlags = NIF_ICON | NIF_MESSAGE | NIF_TIP;
    g_nid.uCallbackMessage = WM_TRAYICON;
    g_nid.hIcon = LoadIconW(g_hInst, MAKEINTRESOURCEW(kResAppIcon));
    if (!g_nid.hIcon) g_nid.hIcon = LoadIconW(nullptr, IDI_APPLICATION);
    wcscpy_s(g_nid.szTip, L"任务栏标签");
    Shell_NotifyIconW(NIM_ADD, &g_nid);
}

void ShowTrayMenu(HWND hwnd) {
    HMENU menu = CreatePopupMenu();
    bool active = g_backend && g_backend->IsHookActive();
    AppendMenuW(menu, MF_STRING | MF_DISABLED | MF_GRAYED, 0,
                active ? L"状态：任务栏已生效" : L"状态：等待任务栏模块");
    AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(menu, MF_STRING, ID_TRAY_OPEN, L"打开配置器");
    AppendMenuW(menu, MF_STRING, ID_TRAY_EXIT, L"退出配置器");

    POINT pt{};
    GetCursorPos(&pt);
    SetForegroundWindow(hwnd);
    UINT cmd = TrackPopupMenu(menu, TPM_RETURNCMD | TPM_RIGHTBUTTON, pt.x, pt.y, 0, hwnd, nullptr);
    DestroyMenu(menu);

    if (cmd == ID_TRAY_OPEN) {
        PostMessageW(hwnd, WM_SHOW_MAIN, 1, 0);
    } else if (cmd == ID_TRAY_EXIT) {
        PostMessageW(hwnd, WM_EXIT_APP, 0, 0);
    }
}

void ShowMainWindow(bool activate) {
    if (!g_hwnd) return;
    EnsureWebViewCreated();
    ShowWindow(g_hwnd, activate ? SW_SHOWNORMAL : SW_SHOWNOACTIVATE);
    if (activate) {
        SetForegroundWindow(g_hwnd);
    }
    PushStateToWebView();
}

DWORD WINAPI ProfileWatchThread(LPVOID) {
    if (!g_backend) return 0;
    HANDLE hChange = FindFirstChangeNotificationW(
        g_backend->GetProfileDir().c_str(), FALSE,
        FILE_NOTIFY_CHANGE_LAST_WRITE | FILE_NOTIFY_CHANGE_FILE_NAME);
    if (hChange == INVALID_HANDLE_VALUE) return 0;
    while (!g_exiting) {
        DWORD w = WaitForSingleObject(hChange, 1000);
        if (w == WAIT_OBJECT_0) {
            if (g_hwnd && IsWindowVisible(g_hwnd)) {
                PostMessageW(g_hwnd, WM_REFRESH_UI, 0, 0);
            }
            if (!FindNextChangeNotification(hChange)) break;
        }
    }
    FindCloseChangeNotification(hChange);
    return 0;
}

LRESULT CALLBACK WndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    if (msg == g_wmTaskbarCreated && g_wmTaskbarCreated != 0) {
        AddTrayIcon(hwnd);
        TriggerAsyncReinject();
        return 0;
    }
    switch (msg) {
        case WM_GETMINMAXINFO: {
            auto* mmi = reinterpret_cast<MINMAXINFO*>(lp);
            UINT dpi = GetDpiForWindow(hwnd);
            if (!dpi) dpi = 96;
            mmi->ptMinTrackSize.x = MulDiv(560, static_cast<int>(dpi), 96);
            mmi->ptMinTrackSize.y = MulDiv(500, static_cast<int>(dpi), 96);
            return 0;
        }
        case WM_DPICHANGED: {
            const auto* suggested = reinterpret_cast<const RECT*>(lp);
            if (suggested) {
                SetWindowPos(hwnd, nullptr, suggested->left, suggested->top,
                             suggested->right - suggested->left,
                             suggested->bottom - suggested->top,
                             SWP_NOZORDER | SWP_NOACTIVATE);
                ResizeWebView();
            }
            return 0;
        }
        case WM_MOVE:
            if (g_wvController) g_wvController->NotifyParentWindowPositionChanged();
            return 0;
        case WM_SIZE:
            ResizeWebView();
            return 0;
        case WM_TRAYICON:
            if (lp == WM_LBUTTONDBLCLK) {
                ShowMainWindow(true);
            } else if (lp == WM_RBUTTONUP || lp == WM_CONTEXTMENU) {
                ShowTrayMenu(hwnd);
            }
            return 0;
        case WM_SHOW_MAIN:
            ShowMainWindow(wp != 0);
            return 0;
        case WM_REFRESH_UI:
            PushStateToWebView();
            return 0;
        case WM_TIMER:
            if (wp == IDT_LIVE_DEBOUNCE) {
                KillTimer(hwnd, IDT_LIVE_DEBOUNCE);
                g_liveTimerArmed = false;
                RequestAsyncStatePush(true);
                return 0;
            }
            return DefWindowProcW(hwnd, msg, wp, lp);
        case WM_STATE_READY:
        case WM_UPDATE_STATUS: {
            auto* json = reinterpret_cast<std::wstring*>(lp);
            if (json) {
                if (g_wv) g_wv->PostWebMessageAsJson(json->c_str());
                delete json;
            }
            return 0;
        }
        case WM_CLOSE:
            ShowWindow(hwnd, SW_HIDE);
            return 0;
        case WM_EXIT_APP:
            g_exiting = true;
            if (g_stopEvent) SetEvent(g_stopEvent);
            Shell_NotifyIconW(NIM_DELETE, &g_nid);
            if (g_wvController) {
                g_wvController->Close();
                g_wvController->Release();
                g_wvController = nullptr;
            }
            if (g_wv) {
                g_wv->Release();
                g_wv = nullptr;
            }
            DestroyWindow(hwnd);
            PostQuitMessage(0);
            return 0;
        default:
            return DefWindowProcW(hwnd, msg, wp, lp);
    }
}

}  // namespace

int WINAPI wWinMain(HINSTANCE hInst, HINSTANCE, LPWSTR cmdLine, int) {
    SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
    CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);

    bool trayOnly = (cmdLine && wcsstr(cmdLine, L"--tray") != nullptr);
    bool noActivate = (cmdLine && wcsstr(cmdLine, L"--open-without-activation") != nullptr);
    bool dumpState = (cmdLine && wcsstr(cmdLine, L"--dump-state") != nullptr);

    if (dumpState) {
        TaskbarBackend backend;
        std::wstring json = backend.BuildStateJson();
        std::wstring outPath = backend.GetRuntimeDir() + L"\\state-dump.json";
        int u8len = WideCharToMultiByte(CP_UTF8, 0, json.data(), static_cast<int>(json.size()), nullptr, 0, nullptr, nullptr);
        std::string u8(u8len, '\0');
        WideCharToMultiByte(CP_UTF8, 0, json.data(), static_cast<int>(json.size()), u8.data(), u8len, nullptr, nullptr);
        HANDLE hf = CreateFileW(outPath.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (hf != INVALID_HANDLE_VALUE) {
            DWORD w = 0;
            WriteFile(hf, u8.data(), static_cast<DWORD>(u8.size()), &w, nullptr);
            CloseHandle(hf);
        }
        CoUninitialize();
        return 0;
    }

    HANDLE hMutex = CreateMutexW(nullptr, TRUE, kMutexName);
    if (GetLastError() == ERROR_ALREADY_EXISTS) {
        HWND existing = FindWindowW(kWndClass, nullptr);
        if (existing && !trayOnly) {
            PostMessageW(existing, WM_SHOW_MAIN, noActivate ? 0 : 1, 0);
        }
        if (hMutex) CloseHandle(hMutex);
        CoUninitialize();
        return 0;
    }

    g_hInst = hInst;
    g_wmTaskbarCreated = RegisterWindowMessageW(L"TaskbarCreated");

    // Clean up any `.old` executable left over from a verified self-update.
    wchar_t selfExe[MAX_PATH]{};
    if (GetModuleFileNameW(nullptr, selfExe, MAX_PATH)) {
        DeleteFileW((std::wstring(selfExe) + L".old").c_str());
    }

    TaskbarBackend backend;
    g_backend = &backend;
    backend.EnsureHookInjected(hInst);

    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = WndProc;
    wc.hInstance = hInst;
    wc.hIcon = LoadIconW(hInst, MAKEINTRESOURCEW(kResAppIcon));
    wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    wc.hbrBackground = reinterpret_cast<HBRUSH>(COLOR_WINDOW + 1);
    wc.lpszClassName = kWndClass;
    RegisterClassExW(&wc);

    RECT wa{};
    SystemParametersInfoW(SPI_GETWORKAREA, 0, &wa, 0);
    UINT sysDpi = GetDpiForSystem();
    if (!sysDpi) sysDpi = 96;
    int initW = MulDiv(820, static_cast<int>(sysDpi), 96);
    int initH = MulDiv(700, static_cast<int>(sysDpi), 96);
    int waW = wa.right - wa.left;
    int waH = wa.bottom - wa.top;
    if (initW > waW) initW = waW;
    if (initH > waH) initH = waH;
    int initX = wa.left + (waW - initW) / 2;
    int initY = wa.top + (waH - initH) / 2;

    g_hwnd = CreateWindowExW(0, kWndClass, L"任务栏标签",
                             WS_OVERLAPPEDWINDOW,
                             initX, initY, initW, initH,
                             nullptr, nullptr, hInst, nullptr);

    // Recompute exact physical size using the window's actual monitor DPI (not just primary system DPI)
    UINT winDpi = GetDpiForWindow(g_hwnd);
    if (winDpi && winDpi != sysDpi) {
        int realW = MulDiv(820, static_cast<int>(winDpi), 96);
        int realH = MulDiv(700, static_cast<int>(winDpi), 96);
        HMONITOR mon = MonitorFromWindow(g_hwnd, MONITOR_DEFAULTTONEAREST);
        MONITORINFO mi{sizeof(mi)};
        if (GetMonitorInfoW(mon, &mi)) {
            int mw = mi.rcWork.right - mi.rcWork.left;
            int mh = mi.rcWork.bottom - mi.rcWork.top;
            if (realW > mw) realW = mw;
            if (realH > mh) realH = mh;
            SetWindowPos(g_hwnd, nullptr,
                         mi.rcWork.left + (mw - realW) / 2,
                         mi.rcWork.top + (mh - realH) / 2,
                         realW, realH, SWP_NOZORDER | SWP_NOACTIVATE);
        }
    }
    BOOL darkTitle = TRUE;
    DwmSetWindowAttribute(g_hwnd, 20 /*DWMWA_USE_IMMERSIVE_DARK_MODE*/, &darkTitle, sizeof(darkTitle));
    if (g_wmTaskbarCreated) {
        ChangeWindowMessageFilterEx(g_hwnd, g_wmTaskbarCreated, MSGFLT_ALLOW, nullptr);
    }

    g_stopEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    AddTrayIcon(g_hwnd);
    HANDLE hWatch = CreateThread(nullptr, 0, ProfileWatchThread, nullptr, 0, nullptr);
    HANDLE hExplorerWatch = CreateThread(nullptr, 0, ExplorerWatchThread, nullptr, 0, nullptr);
    g_winEventShowHide = SetWinEventHook(EVENT_OBJECT_DESTROY, EVENT_OBJECT_HIDE, nullptr,
                                         LiveWindowEventProc, 0, 0,
                                         WINEVENT_OUTOFCONTEXT | WINEVENT_SKIPOWNPROCESS);
    g_winEventName = SetWinEventHook(EVENT_OBJECT_NAMECHANGE, EVENT_OBJECT_NAMECHANGE, nullptr,
                                     LiveWindowEventProc, 0, 0,
                                     WINEVENT_OUTOFCONTEXT | WINEVENT_SKIPOWNPROCESS);

    if (!trayOnly) {
        ShowMainWindow(!noActivate);
    }

    MSG msg{};
    while (GetMessageW(&msg, nullptr, 0, 0) > 0) {
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }

    g_exiting = true;
    if (g_winEventShowHide) { UnhookWinEvent(g_winEventShowHide); g_winEventShowHide = nullptr; }
    if (g_winEventName) { UnhookWinEvent(g_winEventName); g_winEventName = nullptr; }
    if (g_stopEvent) SetEvent(g_stopEvent);
    if (hWatch) {
        WaitForSingleObject(hWatch, 1500);
        CloseHandle(hWatch);
    }
    if (hExplorerWatch) {
        WaitForSingleObject(hExplorerWatch, 1500);
        CloseHandle(hExplorerWatch);
    }
    if (g_stopEvent) {
        CloseHandle(g_stopEvent);
        g_stopEvent = nullptr;
    }
    if (hMutex) CloseHandle(hMutex);
    CoUninitialize();
    return 0;
}
