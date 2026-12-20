#include "remote.h"

#include <bit>
#include <filesystem>

namespace {
template <typename Function>
Function Resolve(HMODULE library, const char* name) {
    return std::bit_cast<Function>(GetProcAddress(library, name));
}

HMODULE LoadRemote() {
    constexpr auto key = L"SOFTWARE\\Microsoft\\Windows\\CurrentVersion\\Uninstall"
                         L"\\VB:Voicemeeter {17359A74-1236-5467}";
    wchar_t uninstall[1024]{};
    for (const DWORD view : {RRF_SUBKEY_WOW6432KEY, RRF_SUBKEY_WOW6464KEY}) {
        DWORD size = sizeof(uninstall);
        if (RegGetValueW(HKEY_LOCAL_MACHINE, key, L"UninstallString",
                         RRF_RT_REG_SZ | view, nullptr, uninstall, &size) != ERROR_SUCCESS) continue;
        std::wstring command(uninstall);
        if (command.starts_with(L'"')) {
            const auto closing = command.find(L'"', 1);
            if (closing == std::wstring::npos) continue;
            command = command.substr(1, closing - 1);
        }
        const std::filesystem::path installer(command);
        if (!installer.is_absolute()) continue;
        const auto dll = installer.parent_path() / L"VoicemeeterRemote64.dll";
        if (const auto module = LoadLibraryExW(dll.c_str(), nullptr,
                                               LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR |
                                               LOAD_LIBRARY_SEARCH_SYSTEM32)) return module;
    }
    return nullptr;
}
}

Remote::Remote() : library_(LoadRemote()) {
    if (!library_) return;
    const auto login = Resolve<Command>(library_, "VBVMR_Login");
    logout_ = Resolve<Command>(library_, "VBVMR_Logout");
    dirty_ = Resolve<Command>(library_, "VBVMR_IsParametersDirty");
    type_ = Resolve<GetType>(library_, "VBVMR_GetVoicemeeterType");
    version_ = Resolve<GetType>(library_, "VBVMR_GetVoicemeeterVersion");
    get_ = Resolve<GetFloat>(library_, "VBVMR_GetParameterFloat");
    set_ = Resolve<SetFloat>(library_, "VBVMR_SetParameterFloat");
    button_ = Resolve<CustomButton>(library_, "VBVMR_SetCustomButton");
    loggedIn_ = login && logout_ && dirty_ && type_ && get_ && set_ && login() >= 0;
}

Remote::~Remote() {
    if (loggedIn_) logout_();
    if (library_) FreeLibrary(library_);
}

long Remote::Edition() const {
    long edition = 0;
    if (!loggedIn_ || dirty_() < 0 || type_(&edition) != 0) return 0;
    return edition;
}

bool Remote::Read(const char* name, float& value) const {
    return loggedIn_ && get_(name, &value) == 0;
}

bool Remote::Write(const char* name, float value) const {
    return loggedIn_ && set_(name, value) == 0;
}

bool Remote::SupportsMixerButton() const {
    long version = 0;
    return loggedIn_ && button_ && version_ && version_(&version) == 0 && version >= 0x03010209;
}

bool Remote::SetMixerButton(bool enabled, HWND window, long command) const {
    if (!SupportsMixerButton()) return false;
    wchar_t label[] = L"Soundpad";
    // Potato has two custom slots. Slot 2 is assigned only by explicit user action.
    return button_(1, enabled ? 1 : -1, 0, label, window, command) == 0;
}
