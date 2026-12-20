# VM Soundpad

[Русский](README.md) · **English**

**431 KiB in a single executable**. VM Soundpad is a native soundboard for Voicemeeter on Windows 10/11 x64. Trigger clips with global hotkeys, send them to one or more buses, and control the overall soundboard level with the mixer fader. All clips live in a library folder you choose.

[Download the latest Windows x64 release](https://github.com/Nek1s/Soundpad-for-Voicemeeter/releases/latest)

![VM Soundpad library with search, preview, and Voicemeeter routing](docs/screenshots/library.jpg)

## Quick access from Voicemeeter

In **Voicemeeter Potato 3.1.2.9 or later**, use **Add the Soundpad button to Voicemeeter** in Settings (`Добавить кнопку Soundpad в Voicemeeter`). The **Soundpad** button appears in the second custom slot above Special FX.

![The Soundpad button above Special FX in Voicemeeter Potato](docs/screenshots/voicemeeter-shortcut.png)

The button brings the running Soundpad window to the front, even from the tray. **Exit** closes the single process and frees the slot. Soundpad restores the button on its next launch if the option is enabled. If you restart Potato while Soundpad is in the tray, open the panel to reconnect.

## Size and resource use

| Measurement | Result |
| --- | ---: |
| x64 executable, built with Zig 0.15.2 | **431 KiB** |
| Soundpad processes with the Potato button enabled | **1** |
| Panel in the tray with the Potato button enabled | **about 4.6 MiB** of private memory |
| Panel CPU time during 5 seconds of tray idle | **No measurable change** |

Measurements were taken on Windows 11 with Voicemeeter Potato. The size of your library depends on your audio files.

- Native Win32 controls, Windows global hotkeys, and event-driven WASAPI playback.
- Audio sessions close after playback. The engine caches the two most recently loaded clips.
- Compressed audio is decoded in chunks during import. Hotkeys play the resulting WAV files.
- Mixer polling pauses in the tray, including when the Potato button is enabled. Global hotkeys remain active.

## Getting started

1. Launch `VM Soundpad.exe` and choose a library folder. **Open folder** (`Открыть папку`) opens it in File Explorer. Use **Refresh** (`Обновить`) after adding files by hand. To rename a clip and keep its settings, use **F2** or the clip's context menu.
2. Start Voicemeeter and choose an available virtual input under **Voicemeeter routing** (`Маршрут Voicemeeter`). **AUX Input** is available in Banana and Potato. Potato also offers **VAIO3 Input**.
3. Select the buses you want to use. For example, select **A1** for monitoring and **B2** for a virtual microphone. Adjust the overall soundboard level with the fader on the selected input strip.
4. Double-click a clip, click **Play** (`Воспроизвести`), or press its hotkey. Status lines show what is playing in the mixer and on the local preview output. Closing the window sends Soundpad to the tray.

## Library and hotkeys

- **Add sounds** (`Добавить звуки…`) accepts WAV, MP3, M4A, AAC, FLAC, and WMA. WAV files are copied into the library. Windows Media Foundation converts the other formats to 16-bit PCM WAV during import. The library reads the top-level folder and supports mono or stereo PCM WAV at 8–96 kHz, up to 30 seconds. Existing filenames are skipped.
- **Search and favorites** make clips easier to find. **Ctrl+F** focuses search. The table shows clip names, hotkeys, and volume. Soundpad remembers the window size, and global hotkeys work for clips hidden by a filter.
- **Clip volume** can be adjusted during playback. **Reset** (`Сброс`) returns it to 100%. **Normalize** (`Выровнять`) measures the average level of the selected clip and adjusts its gain within a peak limit.
- **Hotkey profiles** store separate bindings for clips and the stop-all action. The selector at the top applies the chosen profile immediately. Pressing a clip's hotkey again can stop it or layer another copy.
- **Only me** (`Только мне`) plays the selected clip through the configured Windows output. **Stop local preview** (`Стоп локально`) ends preview playback, and **Stop all** (`Стоп всё`) ends playback on both routes. If Voicemeeter has taken exclusive control of the headphones, use a separate mixer input routed only to A1.
- **Start in the tray on sign-in** is available in Settings. Use `VM Soundpad.exe --tray` to launch directly into the tray.

![Library, preview, hotkey, and Voicemeeter shortcut settings shown in the Russian interface](docs/screenshots/settings.jpg)

## Build from source

Use [Zig 0.15.2](https://ziglang.org/download/) or [LLVM-MinGW x64](https://github.com/mstorsjo/llvm-mingw/releases). Add the compiler to `PATH` or pass its path to the build script.

```powershell
.\build.ps1
.\build.ps1 -Compiler 'C:\path\to\zig.exe'
```

The build writes `VM Soundpad.exe` to the project root. To replace a running build, choose **Exit** from its tray menu first.
