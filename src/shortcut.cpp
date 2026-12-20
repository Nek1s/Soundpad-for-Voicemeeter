#include "shortcut.h"
#include "remote.h"
#include "settings.h"

namespace {
constexpr auto hostClass = L"VMSoundpadShortcut";
constexpr auto registeredProperty = L"VMSoundpadShortcutRegistered";
constexpr auto mutexName = L"Local\\VMSoundpadShortcut";
constexpr UINT_PTR checkTimer = 1;
constexpr int shortcutCommand = 1;

bool LaunchSoundpad(const wchar_t* argument, bool background) {
    const auto executable = ExecutablePath();
    if (executable.empty()) return false;
    std::wstring command = L"\"" + executable.wstring() + L"\"";
    if (*argument) command += std::wstring(L" ") + argument;
    STARTUPINFOW startup{};
    startup.cb = sizeof(startup);
    startup.dwFlags = STARTF_USESHOWWINDOW;
    startup.wShowWindow = background ? SW_HIDE : SW_SHOWNORMAL;
    PROCESS_INFORMATION process{};
    if (!CreateProcessW(executable.c_str(), command.data(), nullptr, nullptr, FALSE,
                        background ? CREATE_NO_WINDOW : 0, nullptr, nullptr, &startup, &process)) return false;
    CloseHandle(process.hThread);
    CloseHandle(process.hProcess);
    return true;
}

struct ShortcutHost {
    Remote remote;
    bool registered = false;
    ULONGLONG nextLaunch = 0;

    void Check(HWND window) {
        if (!ReadSetting(settingsKey, L"MixerShortcutEnabled").value_or(0)) {
            DestroyWindow(window);
            return;
        }
        const bool previous = registered;
        if (remote.Edition() != 3 || !remote.SupportsMixerButton()) {
            registered = false;
        } else if (!registered) {
            registered = remote.SetMixerButton(true, window, shortcutCommand);
        }
        if (previous == registered) return;
        if (registered) SetPropW(window, registeredProperty, window);
        else RemovePropW(window, registeredProperty);
        if (const auto app = FindWindowW(soundpadWindowClass, nullptr)) PostMessageW(app, shortcutChangedMessage, 0, 0);
    }

    void OpenSoundpad() {
        if (const auto app = FindWindowW(soundpadWindowClass, nullptr)) {
            PostMessageW(app, shortcutOpenMessage, 0, 0);
        } else if (const auto now = GetTickCount64(); now >= nextLaunch && LaunchSoundpad(L"", false)) {
            nextLaunch = now + 1000;
        }
    }
};

LRESULT CALLBACK ShortcutWindowProc(HWND window, UINT message, WPARAM wparam, LPARAM lparam) {
    if (message == WM_NCCREATE) {
        const auto* create = reinterpret_cast<CREATESTRUCTW*>(lparam);
        SetWindowLongPtrW(window, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(create->lpCreateParams));
        return TRUE;
    }
    auto* host = reinterpret_cast<ShortcutHost*>(GetWindowLongPtrW(window, GWLP_USERDATA));
    switch (message) {
        case WM_TIMER:
            if (host && wparam == checkTimer) host->Check(window);
            return 0;
        case WM_COMMAND:
            if (host && host->registered && LOWORD(wparam) == shortcutCommand) host->OpenSoundpad();
            return 0;
        case WM_CLOSE:
            DestroyWindow(window);
            return 0;
        case WM_DESTROY:
            if (host && host->registered) host->remote.SetMixerButton(false, window, shortcutCommand);
            RemovePropW(window, registeredProperty);
            PostQuitMessage(0);
            return 0;
    }
    return DefWindowProcW(window, message, wparam, lparam);
}
}

bool StartShortcutHost() {
    return FindWindowW(hostClass, nullptr) || LaunchSoundpad(shortcutArgument, true);
}

void StopShortcutHost() {
    if (const auto window = FindWindowW(hostClass, nullptr)) PostMessageW(window, WM_CLOSE, 0, 0);
}

bool ShortcutRegistered() {
    const auto host = FindWindowW(hostClass, nullptr);
    return host && GetPropW(host, registeredProperty);
}

int RunShortcutHost(HINSTANCE instance) {
    if (!ReadSetting(settingsKey, L"MixerShortcutEnabled").value_or(0)) return 0;
    const auto mutex = CreateMutexW(nullptr, FALSE, mutexName);
    if (!mutex) return 1;
    if (GetLastError() == ERROR_ALREADY_EXISTS) {
        CloseHandle(mutex);
        return 0;
    }
    WNDCLASSW type{};
    type.hInstance = instance;
    type.lpfnWndProc = ShortcutWindowProc;
    type.lpszClassName = hostClass;
    int result = 1;
    if (RegisterClassW(&type)) {
        ShortcutHost host;
        const auto window = CreateWindowExW(WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE, hostClass, L"",
                                            WS_POPUP, 0, 0, 0, 0, nullptr, nullptr, instance, &host);
        if (window) {
            if (SetTimer(window, checkTimer, 2500, nullptr)) {
                host.Check(window);
                MSG message{};
                BOOL status;
                while ((status = GetMessageW(&message, nullptr, 0, 0)) > 0) {
                    TranslateMessage(&message);
                    DispatchMessageW(&message);
                }
                result = status == 0 ? 0 : 1;
            }
            if (IsWindow(window)) DestroyWindow(window);
        }
    }
    CloseHandle(mutex);
    return result;
}
