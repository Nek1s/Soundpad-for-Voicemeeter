# VM Soundpad

[Русский](README.md) · **English**

**Under 500 KiB in a single executable**. VM Soundpad is a native soundboard for Voicemeeter on Windows 10/11 x64. Trigger clips with global hotkeys, send them to one or more buses, and control the overall soundboard level with the mixer fader. All clips live in a library folder you choose.

[Download the latest Windows x64 release](https://github.com/Nek1s/Soundpad-for-Voicemeeter/releases/latest)

![VM Soundpad library with search, clip duration, preview, and Voicemeeter routing](docs/screenshots/library.en.jpg)

## Quick access from Voicemeeter

In **Voicemeeter Potato 3.1.2.9 or later**, use **Add Soundpad button to Voicemeeter** in Settings. The **Soundpad** button appears in the second custom slot above Special FX.

![The Soundpad button above Special FX in Voicemeeter Potato](docs/screenshots/voicemeeter-shortcut.png)

The button brings the running Soundpad window to the front, even from the tray. **Exit** closes the single process and frees the slot. If Soundpad starts before Potato, it waits for the mixer and restores the button from the tray. If you restart Potato while Soundpad is already running, open the panel to reconnect.

## Size and resource use

| Measurement | Result |
| --- | ---: |
| x64 executable from current source, built with Zig 0.15.2 | **481 KiB** |
| Soundpad processes with the Potato button enabled | **1** |
| Panel in the tray | **about 3.8 MiB** of private memory |
| Panel CPU time during 5 seconds of tray idle | **No measurable change** |

Measurements were taken on Windows 11 with Voicemeeter Potato. The size of your library depends on your audio files.

- Native Win32 controls, Windows global hotkeys, and event-driven WASAPI playback.
- Audio sessions close after playback. The engine caches two short clips and streams long WAV files in blocks of up to 64 KiB per playing copy.
- Compressed audio is decoded in chunks during import. For MP4, Windows Media Foundation extracts the first audio track. Playback uses the resulting WAV.
- Russian and English are built into the executable. Text is updated at startup and when you change languages.
- Mixer readings stop updating in the tray. If the Potato button has yet to be restored at startup, Soundpad retries every three seconds and stops checking after confirming registration. Global hotkeys remain active.
- The counter shows elapsed time for mixer playback and local preview. It updates on each elapsed second while the library is visible.

## Getting started

1. Launch `VM Soundpad.exe` and choose a library folder. To switch from Russian, open **Настройки** and select **English** under **Язык интерфейса**. **Open folder** opens your library in File Explorer. Use **Refresh** after adding files by hand. To rename a clip and keep its settings, use **F2** or the clip's context menu.
2. Start Voicemeeter and choose an available virtual input under **Voicemeeter routing**. **AUX Input** is available in Banana and Potato. Potato also offers **VAIO3 Input**.
3. Select the buses you want to use. For example, select **A1** for monitoring and **B2** for a virtual microphone. Adjust the overall soundboard level with the fader on the selected input strip.
4. Double-click a clip, click **Play**, or press its hotkey. Status lines show what is playing in the mixer and on the local preview output. Closing the window sends Soundpad to the tray.

## Library and hotkeys

- **Add sounds** accepts WAV, MP3, M4A, AAC, FLAC, WMA, and MP4 with an audio track Windows can decode. WAV files are copied into the library. Other formats are saved as PCM WAV. The library reads the top-level folder and supports mono or stereo 16-bit PCM WAV at 8–96 kHz with no duration limit. WAV files above 4 GiB use RF64. Existing filenames are skipped.
- **Search and favorites** make clips easier to find. **Ctrl+F** focuses search. The table shows clip names, hotkeys, volume, and duration. Soundpad remembers the window size, and global hotkeys work for clips hidden by a filter.
- **Categories** appear by name with a color marker. Select one or more clips with **Ctrl**, **Shift**, or **Ctrl+A**, enter or choose a category, and click **Save**. Save an empty field to clear the category. The library filter works with search and favorites.
- **Clip volume** can be adjusted during playback. **Reset** returns it to 100%. **Normalize audio…** can analyze the selected sound, a category, or the entire library. It processes one clip at a time and saves each clip's gain within a peak limit. The WAV files stay intact. **Cancel analysis** stops the batch and keeps the results for clips already analyzed. **Undo last batch normalization** restores previous levels and preserves later manual edits. Undo is available until you exit the app or change the library folder.
- **Hotkey profiles** store separate bindings for clips and the stop-all action. The selector at the top applies the chosen profile immediately. Pressing a clip's hotkey again can stop it or layer another copy.
- **Preview** plays the selected clip through the configured Windows output. **Stop preview** ends preview playback, and **Stop all** ends playback on both routes. If Voicemeeter has taken exclusive control of the headphones, use a separate mixer input routed only to A1.
- **Start in the tray on sign-in** is available in Settings. Use `VM Soundpad.exe --tray` to launch directly into the tray.
- **Interface language** is under **Behavior**. The setting is saved and takes effect immediately, including during playback.

![Library, preview, hotkey, Voicemeeter shortcut, and language settings](docs/screenshots/settings.en.jpg)

## Build from source

Use [Zig 0.15.2](https://ziglang.org/download/) or [LLVM-MinGW x64](https://github.com/mstorsjo/llvm-mingw/releases). Add the compiler to `PATH` or pass its path to the build script.

```powershell
.\build.ps1
.\build.ps1 -Compiler 'C:\path\to\zig.exe'
```

The build writes `VM Soundpad.exe` to the project root. To replace a running build, choose **Exit** from its tray menu first.
