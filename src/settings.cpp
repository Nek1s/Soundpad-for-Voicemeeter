#include "settings.h"

#include <shobjidl.h>
#include <shlobj.h>
#include <wrl/client.h>
#include <cwchar>
#include <variant>

using Microsoft::WRL::ComPtr;

namespace {
constexpr auto runKey = L"Software\\Microsoft\\Windows\\CurrentVersion\\Run";
constexpr auto runName = L"VM Soundpad";
constexpr auto profilesKey = L"Software\\VM Soundpad\\HotkeyProfiles";

std::wstring ProfileKey(const std::wstring& profile) {
    return std::wstring(profilesKey) + L"\\" + profile;
}

std::wstring ClipSettingsKey(const std::filesystem::path& path, bool extra, const wchar_t* name) {
    if (extra) return std::wstring(settingsKey) + L"\\ExternalClips\\" + name;
    return std::wstring(settingsKey) + L"\\Clips\\" + path.filename().wstring();
}

bool DeleteSetting(const wchar_t* key, const wchar_t* name) {
    const auto result = RegDeleteKeyValueW(HKEY_CURRENT_USER, key, name);
    return result == ERROR_SUCCESS || result == ERROR_FILE_NOT_FOUND;
}

std::wstring ReadString(const wchar_t* key, const wchar_t* name) {
    DWORD size = 0;
    if (RegGetValueW(HKEY_CURRENT_USER, key, name, RRF_RT_REG_SZ,
                     nullptr, nullptr, &size) != ERROR_SUCCESS || size < sizeof(wchar_t) ||
        size > 32768 * sizeof(wchar_t)) return {};
    std::wstring value(size / sizeof(wchar_t), L'\0');
    if (RegGetValueW(HKEY_CURRENT_USER, key, name, RRF_RT_REG_SZ,
                     nullptr, value.data(), &size) != ERROR_SUCCESS) return {};
    value.resize(std::wcslen(value.c_str()));
    return value;
}

bool SaveString(const wchar_t* key, const wchar_t* name, const std::wstring& value) {
    return RegSetKeyValueW(HKEY_CURRENT_USER, key, name, REG_SZ, value.c_str(),
                           static_cast<DWORD>((value.size() + 1) * sizeof(wchar_t))) == ERROR_SUCCESS;
}
}

std::filesystem::path ExecutablePath() {
    std::wstring path(32768, L'\0');
    const DWORD length = GetModuleFileNameW(nullptr, path.data(), static_cast<DWORD>(path.size()));
    if (!length || length == path.size()) return {};
    path.resize(length);
    return path;
}

std::optional<DWORD> ReadClipSetting(const std::filesystem::path& path, bool extra, const wchar_t* name) {
    const auto key = ClipSettingsKey(path, extra, name);
    return ReadSetting(key.c_str(), extra ? path.c_str() : name);
}

bool SaveClipSetting(const std::filesystem::path& path, bool extra, const wchar_t* name, DWORD value) {
    const auto key = ClipSettingsKey(path, extra, name);
    return SaveSetting(key.c_str(), extra ? path.c_str() : name, value);
}

std::wstring ReadClipCategory(const std::filesystem::path& path, bool extra) {
    const auto key = ClipSettingsKey(path, extra, L"Category");
    return ReadString(key.c_str(), extra ? path.c_str() : L"Category");
}

bool SaveClipCategory(const std::filesystem::path& path, bool extra, const std::wstring& category) {
    const auto key = ClipSettingsKey(path, extra, L"Category");
    const auto* name = extra ? path.c_str() : L"Category";
    return category.empty() ? DeleteSetting(key.c_str(), name) : SaveString(key.c_str(), name, category);
}

std::optional<DWORD> ReadSetting(const wchar_t* key, const wchar_t* name) {
    DWORD value = 0;
    DWORD size = sizeof(value);
    if (RegGetValueW(HKEY_CURRENT_USER, key, name, RRF_RT_REG_DWORD,
                     nullptr, &value, &size) == ERROR_SUCCESS) return value;
    return std::nullopt;
}

bool SaveSetting(const wchar_t* key, const wchar_t* name, DWORD value) {
    return RegSetKeyValueW(HKEY_CURRENT_USER, key, name, REG_DWORD, &value, sizeof(value)) == ERROR_SUCCESS;
}

bool AutoStartEnabled() {
    DWORD size = 0;
    return RegGetValueW(HKEY_CURRENT_USER, runKey, runName, RRF_RT_REG_SZ,
                        nullptr, nullptr, &size) == ERROR_SUCCESS;
}

bool SetAutoStart(bool enabled) {
    if (!enabled) return DeleteSetting(runKey, runName);
    const auto executable = ExecutablePath();
    if (executable.empty()) return false;
    const std::wstring command = L"\"" + executable.wstring() + L"\" --tray";
    if (command.size() > 260) return false;
    return RegSetKeyValueW(HKEY_CURRENT_USER, runKey, runName, REG_SZ, command.c_str(),
                           static_cast<DWORD>((command.size() + 1) * sizeof(wchar_t))) == ERROR_SUCCESS;
}

void RemoveLegacyShortcutStartup() {
    RegDeleteKeyValueW(HKEY_CURRENT_USER, runKey, L"VM Soundpad Shortcut");
}

std::wstring ReadTextSetting(const wchar_t* name) {
    return ReadString(settingsKey, name);
}

bool SaveTextSetting(const wchar_t* name, const std::wstring& value) {
    return SaveString(settingsKey, name, value);
}

std::filesystem::path LibraryFolder() {
    std::filesystem::path folder(ReadTextSetting(L"LibraryFolder"));
    if (folder.is_absolute()) return folder;
    folder = ReadTextSetting(L"ExtraFolder");
    if (!folder.is_absolute()) {
        if (!ReadSetting(settingsKey, L"HotkeysInitialized").value_or(0)) return {};
        folder = ExecutablePath().parent_path();
    }
    if (!folder.empty()) SaveTextSetting(L"LibraryFolder", folder.native());
    return folder;
}

std::vector<std::wstring> HotkeyProfiles() {
    std::vector<std::wstring> profiles;
    HKEY key = nullptr;
    if (RegOpenKeyExW(HKEY_CURRENT_USER, profilesKey, 0, KEY_ENUMERATE_SUB_KEYS, &key) != ERROR_SUCCESS) {
        return profiles;
    }
    for (DWORD index = 0;; ++index) {
        wchar_t name[256]{};
        DWORD size = static_cast<DWORD>(std::size(name));
        const auto result = RegEnumKeyExW(key, index, name, &size, nullptr, nullptr, nullptr, nullptr);
        if (result != ERROR_SUCCESS) break;
        profiles.emplace_back(name, size);
    }
    RegCloseKey(key);
    return profiles;
}

bool CreateHotkeyProfile(const std::wstring& name) {
    if (name.empty() || name.size() > 48 || name.find(L'\\') != std::wstring::npos ||
        _wcsicmp(name.c_str(), L"По умолчанию") == 0) return false;
    HKEY key = nullptr;
    DWORD disposition = 0;
    const auto result = RegCreateKeyExW(HKEY_CURRENT_USER, ProfileKey(name).c_str(), 0, nullptr, 0,
                                        KEY_SET_VALUE, nullptr, &key, &disposition);
    if (key) RegCloseKey(key);
    return result == ERROR_SUCCESS && disposition == REG_CREATED_NEW_KEY;
}

std::optional<DWORD> ReadProfileHotkey(const std::wstring& profile, const std::filesystem::path& clip) {
    const auto key = ProfileKey(profile);
    return clip.empty() ? ReadSetting(key.c_str(), L"StopHotkey")
        : ReadSetting((key + L"\\Clips").c_str(), clip.c_str());
}

bool SaveProfileHotkey(const std::wstring& profile, DWORD chord, const std::filesystem::path& clip) {
    const auto key = ProfileKey(profile);
    return clip.empty() ? SaveSetting(key.c_str(), L"StopHotkey", chord)
        : SaveSetting((key + L"\\Clips").c_str(), clip.c_str(), chord);
}

bool RenameClipFile(const std::filesystem::path& from, const std::filesystem::path& to, bool extra) {
    if (_wcsicmp(from.c_str(), to.c_str()) == 0) return MoveFileExW(from.c_str(), to.c_str(), 0) != FALSE;
    std::error_code error;
    if (std::filesystem::exists(to, error) || error) return false;

    using Value = std::variant<std::monostate, DWORD, std::wstring>;
    struct Location {
        std::wstring key;
        std::wstring name;

        Value Read(bool text) const {
            if (text) {
                auto value = ReadString(key.c_str(), name.c_str());
                if (!value.empty()) return value;
            } else if (auto value = ReadSetting(key.c_str(), name.c_str())) {
                return *value;
            }
            return {};
        }

        bool Store(const Value& value) const {
            if (const auto* number = std::get_if<DWORD>(&value)) return SaveSetting(key.c_str(), name.c_str(), *number);
            if (const auto* text = std::get_if<std::wstring>(&value)) return SaveString(key.c_str(), name.c_str(), *text);
            return DeleteSetting(key.c_str(), name.c_str());
        }
    };
    struct SettingMove {
        Location from;
        Location to;
        Value value;
        Value previous;
    };
    std::vector<SettingMove> settings;
    const auto remember = [&](Location old, Location replacement, bool text = false) {
        auto value = old.Read(text);
        auto previous = replacement.Read(text);
        if (value.index() || previous.index()) {
            settings.push_back({std::move(old), std::move(replacement), std::move(value), std::move(previous)});
        }
    };
    for (const auto name : {L"Volume", L"Favorite", L"Hotkey"}) {
        remember({ClipSettingsKey(from, extra, name), extra ? from.native() : name},
                 {ClipSettingsKey(to, extra, name), extra ? to.native() : name});
    }
    remember({ClipSettingsKey(from, extra, L"Category"), extra ? from.native() : L"Category"},
             {ClipSettingsKey(to, extra, L"Category"), extra ? to.native() : L"Category"}, true);
    for (const auto& profile : HotkeyProfiles()) {
        const auto key = ProfileKey(profile) + L"\\Clips";
        remember({key, from.native()}, {key, to.native()});
    }

    size_t saved = 0;
    for (; saved < settings.size(); ++saved) {
        auto& setting = settings[saved];
        if (setting.value != setting.previous && !setting.to.Store(setting.value)) break;
    }
    if (saved == settings.size() && MoveFileExW(from.c_str(), to.c_str(), 0)) {
        for (const auto& setting : settings) {
            if (setting.value.index()) setting.from.Store({});
        }
        return true;
    }
    while (saved) {
        const auto& setting = settings[--saved];
        if (setting.value != setting.previous) setting.to.Store(setting.previous);
    }
    return false;
}

std::optional<std::filesystem::path> ChooseClipFolder(HWND owner, const std::filesystem::path& current, bool english) {
    ComPtr<IFileOpenDialog> dialog;
    auto hr = CoCreateInstance(__uuidof(FileOpenDialog), nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&dialog));
    DWORD options = 0;
    if (SUCCEEDED(hr)) hr = dialog->GetOptions(&options);
    if (SUCCEEDED(hr)) hr = dialog->SetOptions(options | FOS_PICKFOLDERS | FOS_FORCEFILESYSTEM | FOS_PATHMUSTEXIST);
    if (SUCCEEDED(hr)) hr = dialog->SetTitle(english ? L"Choose a folder for all clips" : L"Выберите папку для всех клипов");
    ComPtr<IShellItem> initialFolder;
    if (SUCCEEDED(hr) && !current.empty() &&
        SUCCEEDED(SHCreateItemFromParsingName(current.c_str(), nullptr, IID_PPV_ARGS(&initialFolder)))) {
        dialog->SetFolder(initialFolder.Get());
    }
    if (SUCCEEDED(hr)) hr = dialog->Show(owner);
    if (hr == HRESULT_FROM_WIN32(ERROR_CANCELLED)) return std::nullopt;
    ComPtr<IShellItem> item;
    if (SUCCEEDED(hr)) hr = dialog->GetResult(&item);
    PWSTR name = nullptr;
    if (SUCCEEDED(hr)) hr = item->GetDisplayName(SIGDN_FILESYSPATH, &name);
    if (FAILED(hr)) return std::filesystem::path{};
    const std::filesystem::path result(name);
    CoTaskMemFree(name);
    return result.lexically_normal();
}
