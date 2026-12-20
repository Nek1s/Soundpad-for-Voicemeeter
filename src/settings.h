#pragma once

#include <windows.h>

#include <filesystem>
#include <optional>
#include <vector>

inline constexpr auto settingsKey = L"Software\\VM Soundpad";

std::filesystem::path ExecutablePath();
std::optional<DWORD> ReadClipSetting(const std::filesystem::path& path, bool extra, const wchar_t* name);
bool SaveClipSetting(const std::filesystem::path& path, bool extra, const wchar_t* name, DWORD value);
std::wstring ReadClipCategory(const std::filesystem::path& path, bool extra);
bool SaveClipCategory(const std::filesystem::path& path, bool extra, const std::wstring& category);
std::optional<DWORD> ReadSetting(const wchar_t* key, const wchar_t* name);
bool SaveSetting(const wchar_t* key, const wchar_t* name, DWORD value);
bool AutoStartEnabled();
bool SetAutoStart(bool enabled);
void RemoveLegacyShortcutStartup();
std::wstring ReadTextSetting(const wchar_t* name);
bool SaveTextSetting(const wchar_t* name, const std::wstring& value);
std::filesystem::path LibraryFolder();
std::optional<std::filesystem::path> ChooseClipFolder(HWND owner, const std::filesystem::path& current, bool english);
std::vector<std::wstring> HotkeyProfiles();
bool CreateHotkeyProfile(const std::wstring& name);
std::optional<DWORD> ReadProfileHotkey(const std::wstring& profile, const std::filesystem::path& clip = {});
bool SaveProfileHotkey(const std::wstring& profile, DWORD chord, const std::filesystem::path& clip = {});
bool RenameClipFile(const std::filesystem::path& from, const std::filesystem::path& to, bool extra);
