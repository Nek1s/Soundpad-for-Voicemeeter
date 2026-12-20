#include "audio.h"
#include "import.h"
#include "remote.h"
#include "settings.h"
#include "shortcut.h"

#include <commctrl.h>
#include <shellapi.h>
#include <windowsx.h>

#include <algorithm>
#include <array>
#include <cstdio>
#include <cwchar>
#include <utility>

namespace {
constexpr UINT trayMessage = WM_APP + 2;
constexpr UINT normalizationMessage = WM_APP + 3;
constexpr UINT firstRunMessage = WM_APP + 4;
constexpr UINT importMessage = WM_APP + 5;
constexpr UINT_PTR mixerTimer = 1;
constexpr int firstHotkey = 100;
constexpr int stopHotkey = 98;
constexpr size_t lastHotkeyRow = (0xbfff - firstHotkey - 1) / 2;
constexpr int windowWidth = 840;
constexpr int windowHeight = 516;

enum Control : int {
    outputPicker = 10, refresh, clipList, play, stop, showMixer, routeA1, routeB1, mute,
    trayOpen, trayExit, mixerShortcut, addSounds, volumeSlider, settingsButton,
    autoStart, hotkeyTarget, hotkeyEditor, saveHotkey, clearHotkey,
    searchClips, filterFavorites, favoriteClip, normalizeClip, repeatAction, chooseFolder,
    profilePicker = 37, newProfile, previewClip, previewPicker, editSelectedHotkey, profileNameInput,
    routeA2, routeA3, routeA4, routeA5, routeB2, routeB3, openFolder
};

struct Bus {
    const char* parameter;
    const wchar_t* label;
    int control;
    long edition;
};

constexpr Bus buses[]{
    {"A1", L"A1", routeA1, 1}, {"A2", L"A2", routeA2, 2}, {"A3", L"A3", routeA3, 2},
    {"A4", L"A4", routeA4, 3}, {"A5", L"A5", routeA5, 3},
    {"B1", L"B1", routeB1, 1}, {"B2", L"B2", routeB2, 2}, {"B3", L"B3", routeB3, 3}
};

struct Binding {
    WORD chord = 0;
    int id = 0;
};

struct Sound {
    std::filesystem::path path;
    std::wstring name;
    ClipVolume volume;
    Binding binding;
    bool extra = false;
    bool favorite = false;
};

UINT HotkeyModifiers(WORD chord) {
    UINT modifiers = 0;
    if (HIBYTE(chord) & HOTKEYF_CONTROL) modifiers |= MOD_CONTROL;
    if (HIBYTE(chord) & HOTKEYF_ALT) modifiers |= MOD_ALT;
    if (HIBYTE(chord) & HOTKEYF_SHIFT) modifiers |= MOD_SHIFT;
    return modifiers;
}

std::wstring HotkeyText(WORD chord) {
    std::wstring result;
    const auto modifiers = HotkeyModifiers(chord);
    if (modifiers & MOD_CONTROL) result += L"Ctrl+";
    if (modifiers & MOD_ALT) result += L"Alt+";
    if (modifiers & MOD_SHIFT) result += L"Shift+";
    const UINT scan = MapVirtualKeyW(LOBYTE(chord), MAPVK_VK_TO_VSC_EX);
    const LONG code = (scan & 0xff) << 16 |
        ((scan & 0xff00 || HIBYTE(chord) & HOTKEYF_EXT) ? 1L << 24 : 0);
    wchar_t key[64]{};
    if (GetKeyNameTextW(code, key, static_cast<int>(std::size(key)))) return result + key;
    return result + L"VK " + std::to_wstring(LOBYTE(chord));
}

std::wstring SavedDevice() {
    wchar_t id[512]{};
    DWORD bytes = sizeof(id);
    if (RegGetValueW(HKEY_CURRENT_USER, settingsKey, L"Output", RRF_RT_REG_SZ,
                     nullptr, id, &bytes) == ERROR_SUCCESS) return id;
    return {};
}

int Strip(long edition, unsigned input) {
    switch (edition) {
        case 1: return input == 0 ? 2 : -1;
        case 2: return input < 2 ? 3 + static_cast<int>(input) : -1;
        case 3: return input < 3 ? 5 + static_cast<int>(input) : -1;
        default: return -1;
    }
}

std::string Parameter(int strip, const char* suffix) {
    return "Strip[" + std::to_string(strip) + "]." + suffix;
}

const wchar_t* EditionName(long edition) {
    switch (edition) {
        case 1: return L"Voicemeeter Standard";
        case 2: return L"Voicemeeter Banana";
        case 3: return L"Voicemeeter Potato";
        default: return L"Voicemeeter";
    }
}

class App {
public:
    explicit App(HWND window)
        : window_(window), player_(window), executableFolder_(ExecutablePath().parent_path()), folder_(LibraryFolder()),
          trayRestart_(RegisterWindowMessageW(L"TaskbarCreated")) {}

    void Create() {
        uiFont_ = CreateFontW(-15, 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE, DEFAULT_CHARSET,
                              0, 0, CLEARTYPE_QUALITY, 0, L"Segoe UI");
        titleFont_ = CreateFontW(-25, 0, 0, 0, FW_SEMIBOLD, FALSE, FALSE, FALSE, DEFAULT_CHARSET,
                                 0, 0, CLEARTYPE_QUALITY, 0, L"Segoe UI");
        const auto title = Label(L"VM Soundpad", 20, 13, 260, 34);
        if (titleFont_) SendMessageW(title, WM_SETFONT, reinterpret_cast<WPARAM>(titleFont_), TRUE);
        Label(L"Профиль хоткеев", 396, 21, 122, 23);
        profilesPicker_ = Add(L"COMBOBOX", L"", CBS_DROPDOWNLIST | WS_VSCROLL | WS_TABSTOP,
                              526, 17, 166, 180, profilePicker);
        Button(L"Настройки", 708, 16, 112, settingsButton);
        status_ = Label(L"", 20, 477, 795, 33);

        pageControls_ = &libraryControls_;
        Add(L"BUTTON", L"Библиотека", BS_GROUPBOX, 16, 57, 463, 397);
        Add(L"BUTTON", L"Выбранный звук", BS_GROUPBOX, 491, 57, 331, 230);
        search_ = Add(L"EDIT", L"", WS_BORDER | ES_AUTOHSCROLL | WS_TABSTOP,
                      28, 85, 298, 25, searchClips);
        SendMessageW(search_, EM_SETCUEBANNER, FALSE, reinterpret_cast<LPARAM>(L"Поиск по названию"));
        SendMessageW(search_, EM_SETLIMITTEXT, 255, 0);
        addButton_ = Button(L"Добавить звуки…", 334, 83, 133, addSounds);
        favoritesOnly_ = Button(L"Только избранное", 28, 117, 185, filterFavorites, BS_AUTOCHECKBOX);
        Button(L"Открыть папку", 215, 116, 132, openFolder);
        Button(L"Обновить", 355, 116, 112, refresh);
        list_ = Add(L"LISTBOX", L"", WS_BORDER | WS_VSCROLL | LBS_NOTIFY | LBS_NOINTEGRALHEIGHT |
                    WS_TABSTOP, 28, 149, 439, 292, clipList);
        selectionLabel_ = Add(L"STATIC", L"", SS_LEFT | SS_ENDELLIPSIS, 505, 84, 302, 21);
        playButton_ = Button(L"В Voicemeeter", 505, 113, 144, play);
        previewButton_ = Button(L"Прослушать", 663, 113, 143, previewClip);
        stopButton_ = Button(L"Стоп", 505, 151, 144, stop);
        editHotkey_ = Button(L"Настроить хоткей", 663, 151, 143, editSelectedHotkey);
        volumeLabel_ = Label(L"Громкость звука", 505, 191, 145, 22);
        volume_ = Add(TRACKBAR_CLASSW, L"", TBS_AUTOTICKS | WS_TABSTOP,
                      649, 182, 157, 41, volumeSlider);
        SendMessageW(volume_, TBM_SETRANGE, FALSE, MAKELPARAM(0, maxClipVolume));
        SendMessageW(volume_, TBM_SETTICFREQ, 100, 0);
        SendMessageW(volume_, TBM_SETPAGESIZE, 0, 10);
        favorite_ = Button(L"В избранном", 505, 235, 144, favoriteClip, BS_AUTOCHECKBOX);
        normalize_ = Button(L"Выровнять", 663, 235, 143, normalizeClip);
        Add(L"BUTTON", L"Маршрут Voicemeeter", BS_GROUPBOX, 491, 296, 331, 172);
        output_ = Add(L"COMBOBOX", L"", CBS_DROPDOWNLIST | WS_VSCROLL | WS_TABSTOP,
                      505, 318, 302, 170, outputPicker);
        mixerStatus_ = Label(L"", 505, 347, 302, 30);
        for (size_t i = 0; i < std::size(buses); ++i) {
            const auto& bus = buses[i];
            const bool outputA = i < 5;
            const auto column = static_cast<int>(outputA ? i : i - 5);
            busControls_[i] = Button(bus.label, 505 + column * 43, outputA ? 375 : 400,
                                     43, bus.control, BS_AUTOCHECKBOX);
        }
        muted_ = Button(L"Без звука", 638, 400, 88, mute, BS_AUTOCHECKBOX);
        mixerButton_ = Button(L"Микшер", 729, 400, 77, showMixer);
        mixerShortcut_ = Button(L"Добавить кнопку Soundpad в Voicemeeter", 505, 432, 301, mixerShortcut);
        pageControls_ = nullptr;

        tray_.cbSize = sizeof(tray_);
        tray_.hWnd = window_;
        tray_.uID = 1;
        tray_.uFlags = NIF_MESSAGE | NIF_ICON | NIF_TIP;
        tray_.uCallbackMessage = trayMessage;
        tray_.hIcon = LoadIconW(nullptr, IDI_APPLICATION);
        std::wcscpy(tray_.szTip, L"VM Soundpad");
        AddTray();
        mixerShortcutEnabled_ = ReadSetting(settingsKey, L"MixerShortcutEnabled").value_or(0) != 0;
        if (mixerShortcutEnabled_) {
            SetShortcutAutoStart(true);
            StartShortcutHost();
        }
        repeat_ = ReadSetting(settingsKey, L"StopOnRepeat").value_or(0) ? RepeatMode::Stop : RepeatMode::Layer;
        activeProfile_ = ReadTextSetting(L"HotkeyProfile");
        PopulateProfiles();
        Reload();
        if (NeedsFolder()) ToggleSettings();
    }

    ~App() {
        if (normalizer_.joinable()) normalizer_.join();
        if (importer_.joinable()) importer_.join();
        Shell_NotifyIconW(NIM_DELETE, &tray_);
        if (uiFont_) DeleteObject(uiFont_);
        if (titleFont_) DeleteObject(titleFont_);
    }

    void Visible(bool visible) {
        if (visible && !settingsOpen_) {
            SyncMixer();
            SetTimer(window_, mixerTimer, 750, nullptr);
        } else {
            KillTimer(window_, mixerTimer);
        }
    }

    void Hide() {
        ShowWindow(window_, trayAdded_ ? SW_HIDE : SW_MINIMIZE);
    }

    void Show() {
        ShowWindow(window_, SW_RESTORE);
        SetForegroundWindow(window_);
    }

    void AddTray() { trayAdded_ = Shell_NotifyIconW(NIM_ADD, &tray_) != FALSE; }
    bool HasTray() const { return trayAdded_; }
    bool NeedsFolder() const { return folder_.empty(); }
    void FirstRun() { if (NeedsFolder()) ChangeFolder(); }
    UINT TrayRestart() const { return trayRestart_; }

    void TrayAction(LPARAM action) {
        if (action == WM_LBUTTONUP) Show();
        if (action != WM_RBUTTONUP) return;

        const auto menu = CreatePopupMenu();
        AppendMenuW(menu, MF_STRING, trayOpen, L"Открыть");
        AppendMenuW(menu, MF_STRING, stop, L"Остановить всё");
        AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
        AppendMenuW(menu, MF_STRING, trayExit, L"Выход");
        POINT pointer{};
        GetCursorPos(&pointer);
        SetForegroundWindow(window_);
        TrackPopupMenu(menu, TPM_RIGHTBUTTON | TPM_BOTTOMALIGN, pointer.x, pointer.y, 0, window_, nullptr);
        PostMessageW(window_, WM_NULL, 0, 0);
        DestroyMenu(menu);
    }

    void Hotkey(int id, LPARAM keys) {
        const auto row = id >= firstHotkey ? static_cast<size_t>((id - firstHotkey) / 2) : clips_.size();
        const auto* binding = id == stopBinding_.id ? &stopBinding_
            : row < clips_.size() ? &clips_[row].binding : nullptr;
        constexpr UINT keyModifiers = MOD_CONTROL | MOD_ALT | MOD_SHIFT | MOD_WIN;
        if (!binding || !binding->id || binding->id != id ||
            HIWORD(keys) != LOBYTE(binding->chord) ||
            (LOWORD(keys) & keyModifiers) != HotkeyModifiers(binding->chord)) return;
        if (hotkeyEdit_ && GetFocus() == hotkeyEdit_) {
            SendMessageW(hotkeyEdit_, HKM_SETHOTKEY, binding->chord, 0);
        } else if (binding == &stopBinding_) {
            Stop();
        } else {
            Play(row);
        }
    }

    void Command(int id, int notification) {
        if (id == outputPicker && notification == CBN_SELCHANGE) {
            player_.Stop();
            if (const auto* output = SelectedOutput()) {
                const auto bytes = static_cast<DWORD>((output->id.size() + 1) * sizeof(wchar_t));
                RegSetKeyValueW(HKEY_CURRENT_USER, settingsKey, L"Output", REG_SZ, output->id.c_str(), bytes);
            }
            SyncMixer();
            SetDefaultStatus();
        }
        if (id == clipList && notification == LBN_SELCHANGE) SyncSelection();
        if (id == play || (id == clipList && notification == LBN_DBLCLK)) {
            Play(SelectedClip());
        }
        if (id == stop) Stop();
        if (id == refresh) Reload();
        if (id == openFolder) OpenFolder();
        if (id == trayOpen) Show();
        if (id == showMixer && remote_.Edition() != 0) remote_.Write("Command.Show", 1.0f);
        for (size_t i = 0; i < std::size(buses); ++i) {
            if (id == buses[i].control) SetMixerValue(busControls_[i], buses[i].parameter, buses[i].edition);
        }
        if (id == mute) SetMixerValue(muted_, "Mute");
        if (id == mixerShortcut) ToggleMixerShortcut();
        if (id == addSounds) AddSounds();
        if (id == settingsButton) ToggleSettings();
        if (id == autoStart) ChangeAutoStart();
        if (id == hotkeyTarget && notification == CBN_SELCHANGE) SyncHotkeyEditor();
        if (id == saveHotkey) ChangeHotkey(static_cast<WORD>(SendMessageW(hotkeyEdit_, HKM_GETHOTKEY, 0, 0)));
        if (id == clearHotkey) ChangeHotkey(0);
        if ((id == searchClips && notification == EN_CHANGE) || id == filterFavorites) {
            PopulateList(SelectedClip());
            SetDefaultStatus();
        }
        if (id == favoriteClip) ChangeFavorite();
        if (id == normalizeClip) NormalizeSelected();
        if (id == repeatAction && notification == CBN_SELCHANGE) ChangeRepeat();
        if (id == chooseFolder) ChangeFolder();
        if (id == profilePicker && notification == CBN_SELCHANGE) SelectProfile();
        if (id == newProfile) AddProfile();
        if (id == previewClip) Preview();
        if (id == previewPicker && notification == CBN_SELCHANGE) SelectPreviewOutput();
        if (id == editSelectedHotkey) {
            ToggleSettings();
            SendMessageW(hotkeyTarget_, CB_SETCURSEL, 0, 0);
            SyncHotkeyEditor();
            SetFocus(hotkeyEdit_);
        }
    }

    void VolumeScroll(HWND control, unsigned action) {
        if (control != volume_) return;
        const auto row = SelectedClip();
        if (row >= clips_.size()) return;
        auto& clip = clips_[row];
        const auto gain = static_cast<unsigned>(SendMessageW(volume_, TBM_GETPOS, 0, 0));
        clip.volume->store(gain, std::memory_order_relaxed);
        SyncVolumeLabel();
        UpdateClipLabel(row);
        if (action != TB_THUMBTRACK && !SaveClipSetting(clip.path, clip.extra, L"Volume", gain)) {
            SetWindowTextW(status_, L"Не удалось сохранить громкость звука.");
        }
    }

    void FinishNormalization(unsigned gain) {
        if (!normalizer_.joinable()) return;
        normalizer_.join();
        const auto target = std::exchange(normalizingVolume_, {});
        SyncSelection();
        const auto clip = std::ranges::find(clips_, target, &Sound::volume);
        if (clip == clips_.end()) {
            SetDefaultStatus();
            return;
        }
        if (gain > maxClipVolume) {
            SetWindowTextW(status_, L"Не удалось проанализировать WAV.");
            return;
        }
        if (gain == 0) {
            SetWindowTextW(status_, L"В клипе слишком тихий сигнал для выравнивания.");
            return;
        }
        if (clip->volume->load(std::memory_order_relaxed) != normalizingGain_) {
            SetWindowTextW(status_, L"Громкость клипа уже изменена вручную.");
            return;
        }
        if (!SaveClipSetting(clip->path, clip->extra, L"Volume", gain)) {
            SetWindowTextW(status_, L"Не удалось сохранить громкость звука.");
            return;
        }
        clip->volume->store(gain, std::memory_order_relaxed);
        UpdateClipLabel(static_cast<size_t>(clip - clips_.begin()));
        SyncSelection();
        SetWindowTextW(status_, (L"Громкость выровнена до " + std::to_wstring(gain) + L"%.").c_str());
    }

    void FinishImport() {
        if (!importer_.joinable()) return;
        importer_.join();
        EnableWindow(addButton_, TRUE);
        if (importResult_.added) ReloadClips();
        std::wstring text = L"Добавлено: " + std::to_wstring(importResult_.added);
        if (importResult_.duplicates) text += L" · Уже есть: " + std::to_wstring(importResult_.duplicates);
        if (importResult_.failed) text += L" · Не добавлено: " + std::to_wstring(importResult_.failed) +
            L" (декодер, формат или лимит 30 с)";
        SetWindowTextW(status_, text.c_str());
    }

    void SyncMixer() {
        RefreshEdition();
        const int strip = SelectedStrip();
        float gain = 0;
        const bool connected = strip >= 0 && remote_.Read(Parameter(strip, "Gain").c_str(), gain);
        wchar_t label[160]{};
        if (connected) {
            swprintf(label, std::size(label), L"%ls   ·   Канал %d   ·   %+.1f дБ",
                     EditionName(edition_), strip + 1, static_cast<double>(gain));
        } else if (!remote_.Available()) {
            std::wcscpy(label, L"Voicemeeter Remote API недоступен.");
        } else if (!edition_) {
            std::wcscpy(label, L"Запустите Voicemeeter, чтобы воспроизвести звук.");
        } else {
            std::wcscpy(label, L"Выберите доступный вход для этой редакции Voicemeeter.");
        }
        SetWindowTextW(mixerStatus_, label);
        for (size_t i = 0; i < std::size(buses); ++i) {
            const auto& bus = buses[i];
            SyncCheck(busControls_[i], edition_ >= bus.edition ? strip : -1, bus.parameter);
        }
        SyncCheck(muted_, strip, "Mute");
        EnableWindow(mixerButton_, edition_ != 0);
        SyncMixerShortcut();
        UpdatePlayButton();
    }

    void AudioError(unsigned error, bool preview) {
        if (preview && error == 0x8889000A) {
            SetWindowTextW(status_, L"Выход занят. Выберите другой выход Windows или отдельный вход с маршрутом только A1.");
            return;
        }
        if (error == 0) {
            SetWindowTextW(status_, L"Нужен WAV PCM 16 бит, моно или стерео, длительностью до 30 секунд.");
            return;
        }
        wchar_t message[110]{};
        swprintf(message, std::size(message), L"Не удалось воспроизвести звук (0x%08X). Проверьте вход.", error);
        SetWindowTextW(status_, message);
    }

private:
    HWND Add(const wchar_t* kind, const wchar_t* text, DWORD style, int x, int y,
             int width, int height, int id = 0) {
        const auto control = CreateWindowExW(0, kind, text, WS_CHILD | WS_VISIBLE | style,
                                             x, y, width, height, window_,
                                             reinterpret_cast<HMENU>(static_cast<INT_PTR>(id)), nullptr, nullptr);
        SendMessageW(control, WM_SETFONT,
                     reinterpret_cast<WPARAM>(uiFont_ ? uiFont_ : GetStockObject(DEFAULT_GUI_FONT)), TRUE);
        if (pageControls_) pageControls_->push_back(control);
        return control;
    }

    HWND Label(const wchar_t* text, int x, int y, int width, int height) {
        return Add(L"STATIC", text, SS_LEFT, x, y, width, height);
    }

    HWND Button(const wchar_t* text, int x, int y, int width, int id, DWORD style = BS_PUSHBUTTON) {
        return Add(L"BUTTON", text, style | WS_TABSTOP, x, y, width, 25, id);
    }

    void Reload() {
        player_.Stop();
        std::wstring preference = SavedDevice();
        if (const auto* output = SelectedOutput()) preference = output->id;
        outputs_ = VoicemeeterOutputs(&localOutputs_);
        SyncPreviewOutputs();
        edition_ = remote_.Edition();
        SendMessageW(output_, CB_RESETCONTENT, 0, 0);
        int selected = -1;
        int preferred = -1;
        int aux = -1;
        int compatible = -1;
        for (size_t i = 0; i < outputs_.size(); ++i) {
            const auto& output = outputs_[i];
            SendMessageW(output_, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(output.name.c_str()));
            if (edition_ && Strip(edition_, output.input) < 0) continue;
            if (compatible < 0) compatible = static_cast<int>(i);
            if (output.id == preference) preferred = static_cast<int>(i);
            if (output.input == 1) aux = static_cast<int>(i);
        }
        if (preferred >= 0) selected = preferred;
        else if (aux >= 0) selected = aux;
        else selected = compatible;
        SendMessageW(output_, CB_SETCURSEL, selected, 0);

        ReloadClips();
        SyncMixer();
        SetDefaultStatus();
    }

    void ReloadClips() {
        const auto previous = SelectedClip();
        const auto selectedPath = previous < clips_.size() ? clips_[previous].path : std::filesystem::path{};
        for (auto& clip : clips_) {
            if (clip.binding.id) UnregisterHotKey(window_, clip.binding.id);
            clip.binding.id = 0;
        }
        auto oldClips = std::move(clips_);
        clips_.clear();

        std::vector<std::filesystem::path> paths;
        std::error_code error;
        const auto scan = [&](const auto& folder) {
            if (folder.empty()) return;
            std::error_code scanError;
            for (auto entry = std::filesystem::directory_iterator(folder, scanError);
                 !scanError && entry != std::filesystem::directory_iterator(); entry.increment(scanError)) {
                std::error_code status;
                const auto ext = entry->path().extension().wstring();
                if (_wcsicmp(ext.c_str(), L".wav") == 0 && entry->is_regular_file(status)) {
                    paths.push_back(entry->path());
                }
            }
            if (scanError) error = scanError;
        };
        scan(folder_);
        std::error_code sameFolder;
        const bool outsideExecutableFolder = !std::filesystem::equivalent(executableFolder_, folder_, sameFolder);
        folderScanFailed_ = bool(error);
        std::ranges::sort(paths);
        const bool migrate = !ReadSetting(settingsKey, L"HotkeysInitialized").value_or(0);
        bool migrated = true;
        size_t selected = paths.size();
        unsigned legacyNumber = 0;
        auto old = oldClips.begin();
        for (size_t i = 0; i < paths.size(); ++i) {
            auto& path = paths[i];
            if (path == selectedPath) selected = i;
            while (old != oldClips.end() && old->path < path) ++old;
            const bool extra = outsideExecutableFolder;
            auto saved = ReadClipSetting(path, extra, L"Hotkey");
            if (migrate && ++legacyNumber <= 9 && !saved) {
                saved = MAKEWORD('0' + legacyNumber, HOTKEYF_CONTROL | HOTKEYF_ALT);
                migrated &= SaveClipSetting(path, extra, L"Hotkey", *saved);
            }
            const auto gain = std::min<DWORD>(ReadClipSetting(path, extra, L"Volume").value_or(100), maxClipVolume);
            auto volume = old != oldClips.end() && old->path == path ? old->volume
                : std::make_shared<std::atomic<unsigned>>(gain);
            auto name = path.stem().wstring();
            const bool favorite = ReadClipSetting(path, extra, L"Favorite").value_or(0) != 0;
            Sound clip{std::move(path), std::move(name), std::move(volume),
                       {}, extra, favorite};
            clips_.push_back(std::move(clip));
        }
        if (migrate && migrated && !error && !folder_.empty()) SaveSetting(settingsKey, L"HotkeysInitialized", 1);
        BindHotkeys();
        PopulateList(selected);
    }

    void BindHotkeys() {
        if (stopBinding_.id) UnregisterHotKey(window_, stopBinding_.id);
        for (auto& clip : clips_) {
            if (clip.binding.id) UnregisterHotKey(window_, clip.binding.id);
        }
        const auto stopChord = activeProfile_.empty()
            ? ReadSetting(settingsKey, L"StopHotkey").value_or(MAKEWORD('0', HOTKEYF_CONTROL | HOTKEYF_ALT))
            : ReadProfileHotkey(activeProfile_).value_or(0);
        stopBinding_ = {static_cast<WORD>(stopChord), 0};
        if (!NeedsFolder()) RegisterBinding(stopBinding_, stopHotkey);
        SyncStopButton();
        for (size_t i = 0; i < clips_.size(); ++i) {
            auto& clip = clips_[i];
            const auto chord = activeProfile_.empty() ? ReadClipSetting(clip.path, clip.extra, L"Hotkey")
                : ReadProfileHotkey(activeProfile_, clip.path);
            clip.binding = {static_cast<WORD>(chord.value_or(0)), 0};
            if (i <= lastHotkeyRow) RegisterBinding(clip.binding, ClipHotkeyId(i));
        }
    }

    void PopulateProfiles() {
        profiles_ = HotkeyProfiles();
        std::ranges::sort(profiles_);
        SendMessageW(profilesPicker_, CB_RESETCONTENT, 0, 0);
        SendMessageW(profilesPicker_, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(L"По умолчанию"));
        size_t selected = 0;
        for (size_t i = 0; i < profiles_.size(); ++i) {
            SendMessageW(profilesPicker_, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(profiles_[i].c_str()));
            if (_wcsicmp(profiles_[i].c_str(), activeProfile_.c_str()) == 0) selected = i + 1;
        }
        activeProfile_ = selected ? profiles_[selected - 1] : std::wstring{};
        SendMessageW(profilesPicker_, CB_SETCURSEL, selected, 0);
    }

    void SelectProfile() {
        const auto index = SendMessageW(profilesPicker_, CB_GETCURSEL, 0, 0);
        if (index < 0 || static_cast<size_t>(index) > profiles_.size()) return;
        const auto profile = index == 0 ? std::wstring{} : profiles_[index - 1];
        if (!SaveTextSetting(L"HotkeyProfile", profile)) {
            PopulateProfiles();
            SetWindowTextW(status_, L"Не удалось переключить профиль.");
            return;
        }
        activeProfile_ = profile;
        BindHotkeys();
        PopulateList(SelectedClip());
        if (hotkeyEdit_) SyncHotkeyEditor();
        SetWindowTextW(status_, L"Профиль хоткеев переключён.");
    }

    void AddProfile() {
        wchar_t input[49]{};
        GetWindowTextW(profileName_, input, static_cast<int>(std::size(input)));
        std::wstring name(input);
        const auto first = name.find_first_not_of(L" \t");
        const auto last = name.find_last_not_of(L" \t");
        if (first != std::wstring::npos) name = name.substr(first, last - first + 1);
        else name.clear();
        if (!CreateHotkeyProfile(name)) {
            SetWindowTextW(status_, L"Укажите уникальное имя профиля без обратной косой черты.");
            return;
        }
        if (!SaveTextSetting(L"HotkeyProfile", name)) {
            PopulateProfiles();
            SetWindowTextW(status_, L"Профиль создан. Выберите его в списке.");
            return;
        }
        activeProfile_ = name;
        PopulateProfiles();
        BindHotkeys();
        PopulateList(SelectedClip());
        SyncHotkeyEditor();
        SetWindowTextW(profileName_, L"");
        SetWindowTextW(status_, L"Профиль создан. Назначьте хоткеи в настройках.");
    }

    void PopulateList(size_t preferredClip) {
        wchar_t query[256]{};
        GetWindowTextW(search_, query, static_cast<int>(std::size(query)));
        const bool favoritesOnly = Button_GetCheck(favoritesOnly_) == BST_CHECKED;
        visibleClips_.clear();
        SendMessageW(list_, WM_SETREDRAW, FALSE, 0);
        SendMessageW(list_, LB_RESETCONTENT, 0, 0);
        size_t selection = 0;
        for (size_t i = 0; i < clips_.size(); ++i) {
            const auto& clip = clips_[i];
            if (favoritesOnly && !clip.favorite) continue;
            if (*query && FindNLSStringEx(LOCALE_NAME_INVARIANT, FIND_FROMSTART | NORM_IGNORECASE,
                                          clip.name.c_str(), -1, query, -1, nullptr, nullptr, nullptr, 0) < 0) continue;
            const auto label = SoundLabel(clip);
            if (SendMessageW(list_, LB_ADDSTRING, 0, reinterpret_cast<LPARAM>(label.c_str())) < 0) break;
            if (i == preferredClip) selection = visibleClips_.size();
            visibleClips_.push_back(i);
        }
        if (!visibleClips_.empty()) SendMessageW(list_, LB_SETCURSEL, selection, 0);
        SendMessageW(list_, WM_SETREDRAW, TRUE, 0);
        InvalidateRect(list_, nullptr, TRUE);
        SyncSelection();
    }

    static int ClipHotkeyId(size_t row) { return firstHotkey + 2 * static_cast<int>(row); }

    bool RegisterBinding(Binding& binding, int id) {
        if (!binding.chord) return true;
        if (!LOBYTE(binding.chord) || !RegisterHotKey(window_, id,
            HotkeyModifiers(binding.chord) | MOD_NOREPEAT, LOBYTE(binding.chord))) return false;
        binding.id = id;
        return true;
    }

    std::wstring SoundLabel(const Sound& clip) const {
        auto label = std::to_wstring(clip.volume->load(std::memory_order_relaxed)) + L"%  ·  ";
        if (clip.favorite) label += L"★ ";
        label += clip.name;
        if (clip.binding.chord) {
            label += L"    ·    " + HotkeyText(clip.binding.chord);
            if (!clip.binding.id) label += L" (занят)";
        }
        return label;
    }

    size_t SelectedRow() const {
        return static_cast<size_t>(SendMessageW(list_, LB_GETCURSEL, 0, 0));
    }

    size_t SelectedClip() const {
        const auto row = SelectedRow();
        return row < visibleClips_.size() ? visibleClips_[row] : clips_.size();
    }

    void UpdateClipLabel(size_t clip) {
        const auto entry = std::ranges::lower_bound(visibleClips_, clip);
        if (entry == visibleClips_.end() || *entry != clip) return;
        const auto row = static_cast<size_t>(entry - visibleClips_.begin());
        const auto selected = SelectedRow();
        const auto top = SendMessageW(list_, LB_GETTOPINDEX, 0, 0);
        const auto label = SoundLabel(clips_[clip]);
        SendMessageW(list_, LB_DELETESTRING, row, 0);
        SendMessageW(list_, LB_INSERTSTRING, row, reinterpret_cast<LPARAM>(label.c_str()));
        SendMessageW(list_, LB_SETCURSEL, selected, 0);
        SendMessageW(list_, LB_SETTOPINDEX, top, 0);
    }

    bool StopIsTarget() const {
        return SendMessageW(hotkeyTarget_, CB_GETCURSEL, 0, 0) == 1;
    }

    void SyncStopButton() {
        auto text = std::wstring(L"Стоп");
        if (stopBinding_.id) text += L" · " + HotkeyText(stopBinding_.chord);
        SetWindowTextW(stopButton_, text.c_str());
    }

    void SyncVolumeLabel() {
        const auto row = SelectedClip();
        const auto text = row < clips_.size() ? L"Громкость звука " +
            std::to_wstring(clips_[row].volume->load(std::memory_order_relaxed)) + L"%" : L"Громкость звука";
        SetWindowTextW(volumeLabel_, text.c_str());
    }

    void SyncSelection() {
        UpdatePlayButton();
        const auto row = SelectedClip();
        const bool selected = row < clips_.size();
        SetWindowTextW(selectionLabel_, selected ? clips_[row].name.c_str() : L"Выберите звук в библиотеке");
        EnableWindow(volume_, selected);
        EnableWindow(previewButton_, selected);
        EnableWindow(editHotkey_, selected);
        EnableWindow(favorite_, selected);
        EnableWindow(normalize_, selected && !normalizer_.joinable());
        Button_SetCheck(favorite_, selected && clips_[row].favorite ? BST_CHECKED : BST_UNCHECKED);
        SendMessageW(volume_, TBM_SETPOS, TRUE,
                     selected ? clips_[row].volume->load(std::memory_order_relaxed) : 0);
        SyncVolumeLabel();
        if (hotkeyEdit_ && !StopIsTarget()) SyncHotkeyEditor();
    }

    void CreateSettings() {
        pageControls_ = &settingsControls_;
        Add(L"BUTTON", L"Папка библиотеки", BS_GROUPBOX, 16, 57, 458, 95);
        folderPath_ = Add(L"EDIT", L"", WS_BORDER | ES_READONLY | ES_AUTOHSCROLL | WS_TABSTOP,
                          29, 89, 316, 25);
        Button(L"Выбрать…", 355, 87, 105, chooseFolder);
        Label(L"Здесь хранятся все звуки панели.", 29, 121, 427, 21);
        Add(L"BUTTON", L"Предпрослушивание", BS_GROUPBOX, 16, 167, 458, 102);
        Label(L"Локальный выход Windows или отдельный вход A1", 29, 193, 427, 20);
        previewOutput_ = Add(L"COMBOBOX", L"", CBS_DROPDOWNLIST | WS_VSCROLL | WS_TABSTOP,
                             29, 217, 431, 166, previewPicker);
        Add(L"BUTTON", L"Поведение", BS_GROUPBOX, 16, 285, 458, 169);
        autoStart_ = Button(L"Запускать в трее при входе в Windows", 29, 313, 430, autoStart, BS_AUTOCHECKBOX);
        Label(L"Повторное нажатие", 29, 360, 420, 20);
        repeatPicker_ = Add(L"COMBOBOX", L"", CBS_DROPDOWNLIST | WS_TABSTOP,
                            29, 384, 431, 120, repeatAction);
        for (const auto mode : {L"Воспроизвести ещё одну копию", L"Остановить этот звук"}) {
            SendMessageW(repeatPicker_, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(mode));
        }
        SendMessageW(repeatPicker_, CB_SETCURSEL, repeat_ == RepeatMode::Stop ? 1 : 0, 0);

        Add(L"BUTTON", L"Новый профиль", BS_GROUPBOX, 491, 57, 331, 95);
        profileName_ = Add(L"EDIT", L"", WS_BORDER | ES_AUTOHSCROLL | WS_TABSTOP,
                           505, 89, 191, 25, profileNameInput);
        SendMessageW(profileName_, EM_SETCUEBANNER, FALSE, reinterpret_cast<LPARAM>(L"Название профиля"));
        SendMessageW(profileName_, EM_SETLIMITTEXT, 48, 0);
        Button(L"Создать", 705, 87, 102, newProfile);

        Add(L"BUTTON", L"Назначения активного профиля", BS_GROUPBOX, 491, 167, 331, 287);
        settingsClip_ = Add(L"STATIC", L"", SS_LEFT | SS_ENDELLIPSIS, 505, 192, 302, 22);
        Label(L"Назначить хоткей для", 505, 228, 302, 19);
        hotkeyTarget_ = Add(L"COMBOBOX", L"", CBS_DROPDOWNLIST | WS_TABSTOP,
                           505, 251, 302, 130, hotkeyTarget);
        for (const auto option : {L"Выбранного звука", L"Остановки всех звуков"}) {
            SendMessageW(hotkeyTarget_, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(option));
        }
        SendMessageW(hotkeyTarget_, CB_SETCURSEL, 0, 0);
        Label(L"Нажмите сочетание в поле", 505, 289, 301, 20);
        hotkeyEdit_ = Add(HOTKEY_CLASSW, L"", WS_BORDER | WS_TABSTOP, 505, 314, 301, 25, hotkeyEditor);
        saveHotkey_ = Button(L"Назначить", 505, 354, 144, saveHotkey);
        clearHotkey_ = Button(L"Снять", 663, 354, 144, clearHotkey);
        pageControls_ = nullptr;
        SyncFolderSetting();
    }

    void ToggleSettings() {
        if (!hotkeyEdit_) CreateSettings();
        settingsOpen_ = !settingsOpen_;
        for (const auto control : libraryControls_) ShowWindow(control, settingsOpen_ ? SW_HIDE : SW_SHOW);
        for (const auto control : settingsControls_) ShowWindow(control, settingsOpen_ ? SW_SHOW : SW_HIDE);
        if (settingsOpen_) {
            VoicemeeterOutputs(&localOutputs_);
            SyncPreviewOutputs();
            Button_SetCheck(autoStart_, AutoStartEnabled() ? BST_CHECKED : BST_UNCHECKED);
            SyncHotkeyEditor();
        } else if (GetFocus() && !IsWindowVisible(GetFocus())) {
            SetFocus(GetDlgItem(window_, settingsButton));
        }
        SetWindowTextW(GetDlgItem(window_, settingsButton), settingsOpen_ ? L"К библиотеке" : L"Настройки");
        Visible(IsWindowVisible(window_) != FALSE);
        InvalidateRect(window_, nullptr, TRUE);
    }

    void ChangeAutoStart() {
        const bool enabled = Button_GetCheck(autoStart_) == BST_CHECKED;
        if (SetAutoStart(enabled)) {
            SetWindowTextW(status_, enabled ? L"Автозапуск в трее включён." : L"Автозапуск выключен.");
        } else {
            Button_SetCheck(autoStart_, AutoStartEnabled() ? BST_CHECKED : BST_UNCHECKED);
            SetWindowTextW(status_, L"Windows не сохранила настройку автозапуска.");
        }
    }

    void SyncHotkeyEditor() {
        const auto row = SelectedClip();
        const bool stopTarget = StopIsTarget();
        SetWindowTextW(settingsClip_, row < clips_.size() ? clips_[row].name.c_str() : L"Выберите клип в библиотеке");
        const bool enabled = !NeedsFolder() && (stopTarget || (row < clips_.size() && row <= lastHotkeyRow));
        const WORD chord = stopTarget ? stopBinding_.chord : enabled ? clips_[row].binding.chord : 0;
        SendMessageW(hotkeyEdit_, HKM_SETHOTKEY, chord, 0);
        EnableWindow(hotkeyEdit_, enabled);
        EnableWindow(saveHotkey_, enabled);
        EnableWindow(clearHotkey_, enabled);
    }

    void ChangeHotkey(WORD chord) {
        if (NeedsFolder()) return;
        const auto row = SelectedClip();
        const bool stopTarget = StopIsTarget();
        if (!stopTarget && (row >= clips_.size() || row > lastHotkeyRow)) return;
        auto& current = stopTarget ? stopBinding_ : clips_[row].binding;
        if (!LOBYTE(chord)) chord = 0;
        const bool same = LOBYTE(current.chord) == LOBYTE(chord) &&
                          HotkeyModifiers(current.chord) == HotkeyModifiers(chord);
        if (same && (current.id || !chord)) return;

        const int first = stopTarget ? stopHotkey : ClipHotkeyId(row);
        Binding replacement{chord, 0};
        if (!RegisterBinding(replacement, current.id == first ? first + 1 : first)) {
            SetWindowTextW(status_, L"Этот хоткей занят или зарезервирован Windows.");
            return;
        }
        bool saved;
        if (activeProfile_.empty()) {
            saved = stopTarget ? SaveSetting(settingsKey, L"StopHotkey", chord)
                : SaveClipSetting(clips_[row].path, clips_[row].extra, L"Hotkey", chord);
        } else {
            saved = SaveProfileHotkey(activeProfile_, chord, stopTarget ? std::filesystem::path{} : clips_[row].path);
        }
        if (!saved) {
            if (replacement.id) UnregisterHotKey(window_, replacement.id);
            SetWindowTextW(status_, L"Не удалось сохранить хоткей.");
            return;
        }
        if (current.id) UnregisterHotKey(window_, current.id);
        current = replacement;
        if (stopTarget) {
            SyncStopButton();
        } else {
            UpdateClipLabel(row);
        }
        SyncHotkeyEditor();
        SetWindowTextW(status_, chord ? L"Хоткей сохранён." : L"Хоткей снят.");
    }

    void AddSounds() {
        if (importer_.joinable()) return;
        if (NeedsFolder()) ChangeFolder();
        if (NeedsFolder()) return;
        auto files = PickSoundFiles(window_);
        if (!files) return;
        if (files->empty()) {
            SetWindowTextW(status_, L"Не удалось получить выбранные аудиофайлы.");
            return;
        }
        try {
            importer_ = std::thread([this, files = std::move(*files), folder = folder_] {
                try {
                    importResult_ = ImportSounds(files, folder);
                } catch (...) {
                    importResult_ = {0, 0, static_cast<unsigned>(files.size())};
                }
                PostMessageW(window_, importMessage, 0, 0);
            });
        } catch (const std::system_error&) {
            SetWindowTextW(status_, L"Не удалось запустить импорт звуков.");
            return;
        }
        EnableWindow(addButton_, FALSE);
        SetWindowTextW(status_, L"Импорт звуков…");
    }

    void ChangeFavorite() {
        const auto row = SelectedClip();
        if (row >= clips_.size()) return;
        auto& clip = clips_[row];
        const bool favorite = Button_GetCheck(favorite_) == BST_CHECKED;
        if (!SaveClipSetting(clip.path, clip.extra, L"Favorite", favorite)) {
            Button_SetCheck(favorite_, clip.favorite ? BST_CHECKED : BST_UNCHECKED);
            SetWindowTextW(status_, L"Не удалось сохранить избранное.");
            return;
        }
        clip.favorite = favorite;
        if (Button_GetCheck(favoritesOnly_) == BST_CHECKED) PopulateList(row);
        else UpdateClipLabel(row);
        SetDefaultStatus();
    }

    void NormalizeSelected() {
        const auto row = SelectedClip();
        if (row >= clips_.size() || normalizer_.joinable()) return;
        auto& clip = clips_[row];
        normalizingVolume_ = clip.volume;
        normalizingGain_ = clip.volume->load(std::memory_order_relaxed);
        try {
            normalizer_ = std::thread([window = window_, path = clip.path] {
                unsigned gain = UINT_MAX;
                try {
                    gain = NormalizedVolume(path).value_or(UINT_MAX);
                } catch (...) {
                    // A decoding or allocation failure must not stop the soundboard.
                }
                PostMessageW(window, normalizationMessage, gain, 0);
            });
        } catch (const std::system_error&) {
            normalizingVolume_.reset();
            SetWindowTextW(status_, L"Не удалось запустить анализ WAV.");
            return;
        }
        EnableWindow(normalize_, FALSE);
        SetWindowTextW(status_, L"Анализ громкости выбранного WAV…");
    }

    void ChangeRepeat() {
        const bool stops = SendMessageW(repeatPicker_, CB_GETCURSEL, 0, 0) == 1;
        if (SaveSetting(settingsKey, L"StopOnRepeat", stops)) {
            repeat_ = stops ? RepeatMode::Stop : RepeatMode::Layer;
        } else {
            SendMessageW(repeatPicker_, CB_SETCURSEL, repeat_ == RepeatMode::Stop ? 1 : 0, 0);
            SetWindowTextW(status_, L"Не удалось сохранить режим повторного нажатия.");
        }
    }

    void SyncFolderSetting() {
        if (folderPath_) SetWindowTextW(folderPath_, NeedsFolder() ? L"Выберите папку" : folder_.c_str());
    }

    void ChangeFolder() {
        if (importer_.joinable()) {
            SetWindowTextW(status_, L"Смена папки доступна после завершения импорта.");
            return;
        }
        const bool first = NeedsFolder();
        const auto chosen = ChooseClipFolder(window_, first ? executableFolder_ : folder_);
        if (!chosen) return;
        std::error_code error;
        if (!chosen->is_absolute() || !std::filesystem::is_directory(*chosen, error)) {
            SetWindowTextW(status_, L"Не удалось открыть выбранную папку.");
            return;
        }
        if (!SaveTextSetting(L"LibraryFolder", chosen->native())) {
            SetWindowTextW(status_, L"Не удалось сохранить папку.");
            return;
        }
        player_.Stop();
        folder_ = *chosen;
        SyncFolderSetting();
        ReloadClips();
        if (hotkeyEdit_) SyncHotkeyEditor();
        if (first && settingsOpen_) ToggleSettings();
        SetDefaultStatus();
    }

    void OpenFolder() {
        if (NeedsFolder()) ChangeFolder();
        if (NeedsFolder()) return;
        const auto result = ShellExecuteW(window_, L"open", folder_.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
        if (reinterpret_cast<INT_PTR>(result) <= 32) {
            SetWindowTextW(status_, L"Не удалось открыть папку. Проверьте путь библиотеки в настройках.");
        }
    }

    void SyncPreviewOutputs() {
        if (!previewOutput_) return;
        const auto saved = ReadTextSetting(L"PreviewOutput");
        SendMessageW(previewOutput_, CB_RESETCONTENT, 0, 0);
        SendMessageW(previewOutput_, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(L"Выберите выход"));
        size_t selected = 0;
        for (size_t i = 0; i < localOutputs_.size(); ++i) {
            const auto& output = localOutputs_[i];
            SendMessageW(previewOutput_, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(output.name.c_str()));
            if (output.id == saved) selected = i + 1;
        }
        for (size_t i = 0; i < outputs_.size(); ++i) {
            const auto& output = outputs_[i];
            const auto label = L"Только A1 · " + output.name;
            SendMessageW(previewOutput_, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(label.c_str()));
            if (output.id == saved) selected = localOutputs_.size() + i + 1;
        }
        SendMessageW(previewOutput_, CB_SETCURSEL, selected, 0);
    }

    void SelectPreviewOutput() {
        const auto index = SendMessageW(previewOutput_, CB_GETCURSEL, 0, 0);
        if (index < 0 || static_cast<size_t>(index) > localOutputs_.size() + outputs_.size()) return;
        std::wstring id;
        if (index > 0) {
            const size_t row = static_cast<size_t>(index - 1);
            id = row < localOutputs_.size() ? localOutputs_[row].id : outputs_[row - localOutputs_.size()].id;
        }
        if (!SaveTextSetting(L"PreviewOutput", id)) {
            SyncPreviewOutputs();
            SetWindowTextW(status_, L"Не удалось сохранить выход предпрослушивания.");
        }
    }

    bool HasPrivateA1Route(const Output& output) const {
        const auto* main = SelectedOutput();
        const int strip = Strip(edition_, output.input);
        if (strip < 0 || (main && main->id == output.id)) return false;
        const auto matches = [&](const char* name, bool expected) {
            float value = 0;
            return remote_.Read(Parameter(strip, name).c_str(), value) && (value != 0.0f) == expected;
        };
        if (!matches("Mute", false)) return false;
        for (const auto& bus : buses) {
            if (edition_ >= bus.edition && !matches(bus.parameter, bus.control == routeA1)) return false;
        }
        return true;
    }

    void Preview() {
        const auto row = SelectedClip();
        if (row >= clips_.size()) return;
        const auto id = ReadTextSetting(L"PreviewOutput");
        const auto output = std::ranges::find(localOutputs_, id, &Output::id);
        if (output == localOutputs_.end()) {
            const auto viaMixer = std::ranges::find(outputs_, id, &Output::id);
            if (viaMixer == outputs_.end()) {
                if (!settingsOpen_) ToggleSettings();
                SetFocus(previewOutput_);
                SetWindowTextW(status_, L"Выберите выход предпрослушивания в настройках.");
                return;
            }
            RefreshEdition();
            if (!HasPrivateA1Route(*viaMixer)) {
                SetWindowTextW(status_, L"Для предпрослушивания выберите отдельный вход. Включите на нём только A1 и снимите Mute.");
                return;
            }
        }
        const auto& clip = clips_[row];
        if (player_.Play(id, clip.path, clip.volume, RepeatMode::Layer, true)) {
            SetWindowTextW(status_, (L"Предпрослушивание · " + clip.name).c_str());
        } else {
            SetWindowTextW(status_, L"Не удалось запустить предпрослушивание.");
        }
    }

    const Output* SelectedOutput() const {
        const auto index = SendMessageW(output_, CB_GETCURSEL, 0, 0);
        if (index < 0 || static_cast<size_t>(index) >= outputs_.size()) return nullptr;
        return &outputs_[index];
    }

    int SelectedStrip() const {
        const auto* output = SelectedOutput();
        return output ? Strip(edition_, output->input) : -1;
    }

    void SyncCheck(HWND control, int strip, const char* suffix) {
        float value = 0;
        const bool ok = strip >= 0 && remote_.Read(Parameter(strip, suffix).c_str(), value);
        Button_SetCheck(control, ok && value != 0 ? BST_CHECKED : BST_UNCHECKED);
        EnableWindow(control, ok);
    }

    void SetMixerValue(HWND control, const char* suffix, long requiredEdition = 1) {
        const auto* before = SelectedOutput();
        const auto value = Button_GetCheck(control) == BST_CHECKED ? 1.0f : 0.0f;
        RefreshEdition();
        const auto strip = SelectedStrip();
        if (before != SelectedOutput() || strip < 0 || edition_ < requiredEdition ||
            !remote_.Write(Parameter(strip, suffix).c_str(), value)) {
            SyncMixer();
            SetWindowTextW(status_, L"Voicemeeter не принял команду.");
        }
    }

    void UpdatePlayButton() {
        EnableWindow(playButton_, SelectedStrip() >= 0 && SelectedClip() < clips_.size());
    }

    void SyncMixerShortcut() {
        const bool available = edition_ == 3 && remote_.SupportsMixerButton();
        EnableWindow(mixerShortcut_, available || mixerShortcutEnabled_);
        SetWindowTextW(mixerShortcut_, !mixerShortcutEnabled_ ? L"Добавить кнопку Soundpad в Voicemeeter"
            : ShortcutRegistered() ? L"Убрать кнопку Soundpad из Voicemeeter" : L"Отменить добавление кнопки");
    }

    void ToggleMixerShortcut() {
        RefreshEdition();
        const bool enabled = !mixerShortcutEnabled_;
        if (enabled && (edition_ != 3 || !remote_.SupportsMixerButton())) return;
        if (enabled &&
            MessageBoxW(window_, L"Занять второй слот над FX в Voicemeeter Potato? "
                        L"Лёгкий помощник будет запускаться при входе в Windows и открывать Soundpad кнопкой микшера.",
                        L"VM Soundpad", MB_YESNO | MB_ICONQUESTION) != IDYES) return;
        if (!SaveSetting(settingsKey, L"MixerShortcutEnabled", enabled)) {
            SetWindowTextW(status_, L"Не удалось сохранить настройку кнопки Voicemeeter.");
            return;
        }
        mixerShortcutEnabled_ = enabled;
        const bool startupSaved = SetShortcutAutoStart(enabled);
        if (enabled) {
            const bool started = StartShortcutHost();
            SetWindowTextW(status_, !started ? L"Не удалось запустить помощник. Повторите запуск Soundpad."
                : startupSaved ? L"Кнопка Voicemeeter сможет запускать Soundpad после выхода."
                               : L"Кнопка включена на эту сессию. Windows не сохранила автозапуск помощника.");
        } else {
            StopShortcutHost();
            SetWindowTextW(status_, startupSaved ? L"Кнопка Voicemeeter и её автозапуск отключены."
                                                : L"Кнопка Voicemeeter отключена. Не удалось удалить запись автозагрузки.");
        }
        SyncMixerShortcut();
    }

    void SetDefaultStatus() {
        const auto* output = SelectedOutput();
        if (NeedsFolder()) SetWindowTextW(status_, L"Для начала выберите папку библиотеки в настройках.");
        else if (folderScanFailed_) SetWindowTextW(status_, L"Не удалось прочитать папку звуков. Проверьте путь в настройках.");
        else if (clips_.empty()) SetWindowTextW(status_, L"Нажмите «Добавить звуки…», чтобы заполнить список.");
        else if (visibleClips_.empty()) SetWindowTextW(status_, L"Нет звуков по этому фильтру.");
        else if (!output) SetWindowTextW(status_, L"В Windows нет доступного входа Voicemeeter.");
        else if (output->input == 0) SetWindowTextW(status_, L"Основной вход может быть общим с системным звуком.");
        else if (stopBinding_.chord && !stopBinding_.id)
            SetWindowTextW(status_, L"Хоткей остановки занят. Остановка доступна кнопкой «Стоп».");
        else {
            const auto count = std::to_wstring(visibleClips_.size()) + L" из " + std::to_wstring(clips_.size());
            SetWindowTextW(status_, (L"Звуков в списке: " + count + L"   ·   Общий уровень — фейдер Voicemeeter").c_str());
        }
    }

    void Play(size_t index) {
        if (index >= clips_.size()) return;
        RefreshEdition();
        const auto* output = SelectedOutput();
        if (!output || SelectedStrip() < 0) {
            SyncMixer();
            SetWindowTextW(status_, L"Для воспроизведения нужен запущенный Voicemeeter и доступный вход.");
            if (!IsWindowVisible(window_)) Show();
            return;
        }
        if (!player_.Play(output->id, clips_[index].path, clips_[index].volume, repeat_)) {
            SetWindowTextW(status_, L"Запрос воспроизведения не удалось добавить.");
            return;
        }
        SetDefaultStatus();
    }

    void RefreshEdition() {
        const long latest = remote_.Edition();
        const bool connected = latest != 0 && latest != edition_;
        edition_ = latest;
        if (!connected || SelectedStrip() >= 0) return;

        // An app launched at logon can enumerate the virtual inputs before the mixer starts.
        const auto compatible = std::ranges::find_if(outputs_, [&](const auto& output) {
            return Strip(edition_, output.input) >= 0;
        });
        if (compatible != outputs_.end()) SendMessageW(output_, CB_SETCURSEL, compatible - outputs_.begin(), 0);
    }

    void Stop() {
        player_.Stop();
        SetDefaultStatus();
    }

    HWND window_;
    Remote remote_;
    Player player_;
    std::filesystem::path executableFolder_;
    std::filesystem::path folder_;
    UINT trayRestart_;
    NOTIFYICONDATAW tray_{};
    bool trayAdded_ = false;
    long edition_ = 0;
    Binding stopBinding_;
    bool mixerShortcutEnabled_ = false;
    bool settingsOpen_ = false;
    bool folderScanFailed_ = false;
    RepeatMode repeat_ = RepeatMode::Layer;
    std::thread normalizer_;
    std::thread importer_;
    ImportResult importResult_{};
    ClipVolume normalizingVolume_;
    unsigned normalizingGain_ = 100;
    std::vector<Output> outputs_;
    std::vector<Output> localOutputs_;
    std::vector<Sound> clips_;
    std::vector<size_t> visibleClips_;
    std::vector<HWND> settingsControls_;
    std::vector<HWND> libraryControls_;
    std::vector<HWND>* pageControls_ = nullptr;
    std::vector<std::wstring> profiles_;
    std::wstring activeProfile_;
    HFONT uiFont_ = nullptr;
    HFONT titleFont_ = nullptr;
    HWND output_ = nullptr;
    HWND list_ = nullptr;
    HWND search_ = nullptr;
    HWND favoritesOnly_ = nullptr;
    HWND favorite_ = nullptr;
    HWND normalize_ = nullptr;
    HWND addButton_ = nullptr;
    std::array<HWND, std::size(buses)> busControls_{};
    HWND muted_ = nullptr;
    HWND mixerButton_ = nullptr;
    HWND mixerShortcut_ = nullptr;
    HWND playButton_ = nullptr;
    HWND stopButton_ = nullptr;
    HWND volume_ = nullptr;
    HWND volumeLabel_ = nullptr;
    HWND autoStart_ = nullptr;
    HWND hotkeyTarget_ = nullptr;
    HWND hotkeyEdit_ = nullptr;
    HWND saveHotkey_ = nullptr;
    HWND clearHotkey_ = nullptr;
    HWND repeatPicker_ = nullptr;
    HWND folderPath_ = nullptr;
    HWND previewOutput_ = nullptr;
    HWND previewButton_ = nullptr;
    HWND editHotkey_ = nullptr;
    HWND selectionLabel_ = nullptr;
    HWND settingsClip_ = nullptr;
    HWND profilesPicker_ = nullptr;
    HWND profileName_ = nullptr;
    HWND mixerStatus_ = nullptr;
    HWND status_ = nullptr;
};

LRESULT CALLBACK WindowProc(HWND window, UINT message, WPARAM wparam, LPARAM lparam) {
    if (message == WM_CREATE) {
        auto* app = new App(window);
        SetWindowLongPtrW(window, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(app));
        app->Create();
        return 0;
    }

    auto* app = reinterpret_cast<App*>(GetWindowLongPtrW(window, GWLP_USERDATA));
    if (app) {
        if (app->TrayRestart() && message == app->TrayRestart()) app->AddTray();
        switch (message) {
            case WM_COMMAND:
                if (LOWORD(wparam) == trayExit) DestroyWindow(window);
                else app->Command(LOWORD(wparam), HIWORD(wparam));
                return 0;
            case WM_HOTKEY: app->Hotkey(static_cast<int>(wparam), lparam); return 0;
            case WM_HSCROLL: app->VolumeScroll(reinterpret_cast<HWND>(lparam), LOWORD(wparam)); return 0;
            case WM_TIMER: app->SyncMixer(); return 0;
            case WM_SHOWWINDOW: app->Visible(wparam != 0); break;
            case WM_SIZE:
                app->Visible(wparam != SIZE_MINIMIZED && IsWindowVisible(window));
                break;
            case WM_CLOSE: app->Hide(); return 0;
            case WM_SYSCOMMAND:
                if ((wparam & 0xfff0) == SC_MINIMIZE) {
                    app->Hide();
                    return 0;
                }
                break;
            case trayMessage: app->TrayAction(lparam); return 0;
            case audioErrorMessage: app->AudioError(static_cast<unsigned>(wparam), lparam != 0); return 0;
            case normalizationMessage: app->FinishNormalization(static_cast<unsigned>(wparam)); return 0;
            case firstRunMessage: app->FirstRun(); return 0;
            case importMessage: app->FinishImport(); return 0;
            case shortcutChangedMessage: app->SyncMixer(); return 0;
            case shortcutOpenMessage: app->Show(); return 0;
            case WM_DESTROY:
                SetWindowLongPtrW(window, GWLP_USERDATA, 0);
                delete app;
                PostQuitMessage(0);
                return 0;
        }
    }
    return DefWindowProcW(window, message, wparam, lparam);
}
}

int WINAPI wWinMain(HINSTANCE instance, HINSTANCE, PWSTR commandLine, int showCommand) {
    if (std::wcscmp(commandLine, shortcutArgument) == 0) return RunShortcutHost(instance);
    const bool startHidden = std::wcscmp(commandLine, L"--tray") == 0;
    if (const auto running = FindWindowW(soundpadWindowClass, nullptr)) {
        if (!startHidden) PostMessageW(running, shortcutOpenMessage, 0, 0);
        return 0;
    }
    if (FAILED(CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED))) return 1;
    const INITCOMMONCONTROLSEX controls{sizeof(controls), ICC_BAR_CLASSES | ICC_HOTKEY_CLASS};
    InitCommonControlsEx(&controls);
    WNDCLASSW wc{};
    wc.lpfnWndProc = WindowProc;
    wc.hInstance = instance;
    wc.hIcon = LoadIconW(nullptr, IDI_APPLICATION);
    wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    wc.hbrBackground = GetSysColorBrush(COLOR_BTNFACE);
    wc.lpszClassName = soundpadWindowClass;
    RegisterClassW(&wc);
    constexpr DWORD style = WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU | WS_MINIMIZEBOX;
    constexpr DWORD extendedStyle = WS_EX_CONTROLPARENT;
    RECT rect{0, 0, windowWidth, windowHeight};
    AdjustWindowRectEx(&rect, style, FALSE, extendedStyle);
    const auto window = CreateWindowExW(extendedStyle, soundpadWindowClass, L"VM Soundpad", style,
                                        CW_USEDEFAULT, CW_USEDEFAULT, rect.right - rect.left,
                                        rect.bottom - rect.top, nullptr, nullptr, instance, nullptr);
    if (window) {
        const auto* app = reinterpret_cast<App*>(GetWindowLongPtrW(window, GWLP_USERDATA));
        if (app->NeedsFolder()) {
            ShowWindow(window, SW_SHOWNORMAL);
            PostMessageW(window, firstRunMessage, 0, 0);
        } else if (!startHidden || !app->HasTray()) {
            ShowWindow(window, showCommand);
        }
        MSG message{};
        while (GetMessageW(&message, nullptr, 0, 0) > 0) {
            if (!IsDialogMessageW(window, &message)) {
                TranslateMessage(&message);
                DispatchMessageW(&message);
            }
        }
    }
    CoUninitialize();
    return window ? 0 : 1;
}
