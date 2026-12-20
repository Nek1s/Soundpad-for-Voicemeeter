#pragma once

#include <windows.h>

inline constexpr auto soundpadWindowClass = L"VMSoundpad";
inline constexpr auto shortcutArgument = L"--voicemeeter-shortcut";
inline constexpr UINT shortcutChangedMessage = WM_APP + 6;
inline constexpr UINT shortcutOpenMessage = WM_APP + 7;

bool StartShortcutHost();
void StopShortcutHost();
bool ShortcutRegistered();
int RunShortcutHost(HINSTANCE instance);
