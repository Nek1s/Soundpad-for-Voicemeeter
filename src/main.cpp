#include "audio.h"
#include "import.h"
#include "remote.h"
#include "settings.h"

#include <commctrl.h>
#include <shellapi.h>
#include <shlobj.h>
#include <windowsx.h>

#include <algorithm>
#include <array>
#include <cstdio>
#include <cwchar>
#include <initializer_list>
#include <span>
#include <utility>

namespace {
constexpr auto soundpadWindowClass = L"VMSoundpad";
constexpr auto legacyShortcutWindowClass = L"VMSoundpadShortcut";
constexpr auto retiredShortcutArgument = L"--voicemeeter-shortcut";
constexpr UINT trayMessage = WM_APP + 2;
constexpr UINT normalizationMessage = WM_APP + 3;
constexpr UINT firstRunMessage = WM_APP + 4;
constexpr UINT importMessage = WM_APP + 5;
constexpr UINT refreshRenamedMessage = WM_APP + 9;
constexpr UINT normalizationProgressMessage = WM_APP + 11;
constexpr UINT selectionChangedMessage = WM_APP + 12;
constexpr UINT_PTR mixerTimer = 1;
constexpr UINT_PTR shortcutTimer = 2;
constexpr int firstHotkey = 100;
constexpr int stopHotkey = 98;
constexpr size_t lastHotkeyRow = (0xbfff - firstHotkey - 1) / 2;
constexpr int windowWidth = 940;
constexpr int windowHeight = 568;
constexpr int minWindowWidth = 876;
constexpr int minWindowHeight = 565;

enum Anchor : unsigned { moveRight = 1, growWide = 2, growTall = 4, moveDown = 8 };
struct Caption {
    const wchar_t* ru;
    const wchar_t* en;

    constexpr Caption(const wchar_t* russian, const wchar_t* english = nullptr) : ru(russian), en(english) {}
};

constexpr Caption clipColumns[]{
    {L"Название", L"Name"}, {L"Хоткей", L"Hotkey"}, {L"Уровень", L"Volume"}, {L"Длина", L"Duration"},
    {L"Категория", L"Category"}
};
constexpr int categoryColumn = 4;
constexpr Caption addSoundsCaption{L"Добавить звуки…", L"Add sounds…"};
constexpr Caption settingsCaption{L"Настройки", L"Settings"};
constexpr Caption stopCaption{L"Стоп всё", L"Stop all"};
constexpr Caption previewCaption{L"Только мне", L"Preview"};
constexpr Caption searchCue{L"Введите название", L"Enter a clip name"};
constexpr Caption emptySelection{L"Выберите звук в библиотеке", L"Select a sound in the library"};
constexpr Caption emptyHotkeySelection{L"Выберите клип в библиотеке", L"Select a clip in the library"};
constexpr Caption addMixerShortcut{L"Добавить кнопку Soundpad в Voicemeeter", L"Add Soundpad button to Voicemeeter"};
constexpr Caption importProgress{L"Импорт звуков…", L"Importing sounds…"};
constexpr Caption normalizationProgress{L"Анализ громкости выбранного WAV…", L"Analyzing clip volume…"};
constexpr Caption normalizeSound{L"Выровнять звук…", L"Normalize audio…"};
constexpr Caption cancelNormalization{L"Отменить анализ", L"Cancel analysis"};
constexpr Caption allCategories{L"Все категории", L"All categories"};
constexpr Caption noCategory{L"Без категории", L"No category"};
constexpr auto languageSetting = L"InterfaceLanguage";

struct Placement {
    HWND window;
    int x, y, width, height;
    unsigned anchor;
    Caption caption;
};

enum Control : int {
    outputPicker = 10, refresh, clipList, play, stop, showMixer, routeA1, routeB1, mute,
    trayOpen, trayExit, mixerShortcut, addSounds, volumeSlider, settingsButton,
    autoStart, hotkeyTarget, hotkeyEditor, saveHotkey, clearHotkey,
    searchClips, filterFavorites, favoriteClip, normalizeClip, repeatAction, chooseFolder,
    profilePicker = 37, newProfile, previewClip, previewPicker, editSelectedHotkey, profileNameInput,
    routeA2, routeA3, routeA4, routeA5, routeB2, routeB3, openFolder,
    resetVolume, renameClip, revealClip, contextFavorite, languagePicker,
    categoryFilterPicker, categoryInput, saveCategory, editCategory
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
    uint64_t duration;
    std::wstring category;
    Binding binding;
    bool extra = false;
    bool favorite = false;
    uint64_t volumeRevision = 0;
    unsigned categoryTint = 0;
};

struct NormalizationTarget {
    std::filesystem::path path;
    ClipVolume volume;
    uint64_t revision;
    unsigned gain = UINT_MAX;
};

struct NormalizationUndo {
    ClipVolume volume;
    uint64_t revision;
    unsigned gain;
};

constexpr COLORREF categoryColors[][6]{
    {RGB(16, 93, 156), RGB(139, 57, 15), RGB(18, 105, 67), RGB(106, 57, 145), RGB(157, 44, 87), RGB(113, 84, 10)},
    {RGB(132, 198, 250), RGB(249, 166, 106), RGB(119, 219, 174), RGB(207, 172, 246), RGB(247, 150, 188), RGB(226, 198, 107)}
};

int CompareCategories(const std::wstring& first, const std::wstring& second) {
    return CompareStringOrdinal(first.c_str(), -1, second.c_str(), -1, TRUE);
}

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

std::wstring DisplayOutputName(const Output& output) {
    return output.name.substr(0, output.name.rfind(L" (VB-Audio"));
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
        english_ = ReadSetting(settingsKey, languageSetting).value_or(0) == 1;
        uiFont_ = CreateFontW(-15, 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE, DEFAULT_CHARSET,
                              0, 0, CLEARTYPE_QUALITY, 0, L"Segoe UI");
        titleFont_ = CreateFontW(-25, 0, 0, 0, FW_SEMIBOLD, FALSE, FALSE, FALSE, DEFAULT_CHARSET,
                                 0, 0, CLEARTYPE_QUALITY, 0, L"Segoe UI");
        const auto title = Label(L"VM Soundpad", 20, 13, 260, 34);
        if (titleFont_) SendMessageW(title, WM_SETFONT, reinterpret_cast<WPARAM>(titleFont_), TRUE);
        Label({L"Профиль хоткеев", L"Hotkey profile"}, 496, 21, 122, 23, moveRight);
        profilesPicker_ = Add(L"COMBOBOX", L"", CBS_DROPDOWNLIST | WS_VSCROLL | WS_TABSTOP,
                              626, 17, 166, 180, profilePicker, moveRight);
        Button(settingsCaption, 808, 16, 112, settingsButton, BS_PUSHBUTTON, moveRight);
        status_ = Label(L"", 20, 528, 513, 39, growWide | moveDown);

        pageControls_ = &libraryControls_;
        Add(L"BUTTON", {L"Библиотека", L"Library"}, BS_GROUPBOX, 16, 57, 518, 464, 0, growWide | growTall);
        Add(L"BUTTON", {L"Выбранный звук", L"Selected sound"}, BS_GROUPBOX, 548, 57, 374, 241, 0, moveRight);
        Label({L"Поиск · Ctrl+F", L"Search · Ctrl+F"}, 28, 78, 204, 19);
        search_ = Add(L"EDIT", L"", WS_BORDER | ES_AUTOHSCROLL | WS_TABSTOP,
                      28, 99, 346, 25, searchClips, growWide);
        SetCue(search_, searchCue);
        SendMessageW(search_, EM_SETLIMITTEXT, 255, 0);
        addButton_ = Button(addSoundsCaption, 386, 98, 136, addSounds, BS_PUSHBUTTON, moveRight);
        favoritesOnly_ = Button({L"Избранные", L"Favorites"}, 28, 130, 128, filterFavorites, BS_AUTOCHECKBOX);
        Button({L"Открыть папку", L"Open folder"}, 272, 130, 132, openFolder, BS_PUSHBUTTON, moveRight);
        Button({L"Обновить", L"Refresh"}, 412, 130, 110, refresh, BS_PUSHBUTTON, moveRight);
        Label({L"Категория", L"Category"}, 28, 165, 84, 21);
        categoryFilterPicker_ = Add(L"COMBOBOX", L"", CBS_DROPDOWNLIST | WS_TABSTOP | WS_VSCROLL,
                                    116, 162, 406, 215, categoryFilterPicker, growWide);
        list_ = Add(WC_LISTVIEWW, L"", WS_BORDER | WS_TABSTOP | LVS_REPORT | LVS_NOSORTHEADER |
                    LVS_SHOWSELALWAYS | LVS_EDITLABELS, 28, 199, 494, 309,
                    clipList, growWide | growTall);
        ListView_SetExtendedListViewStyle(list_, LVS_EX_FULLROWSELECT | LVS_EX_DOUBLEBUFFER |
                                                LVS_EX_LABELTIP | LVS_EX_SUBITEMIMAGES);
        for (int i = 0; i < int(std::size(clipColumns)); ++i) {
            LVCOLUMNW column{};
            column.mask = LVCF_TEXT | LVCF_FMT;
            column.pszText = const_cast<wchar_t*>(Text(clipColumns[i]));
            column.fmt = i == 2 || i == 3 ? LVCFMT_RIGHT : LVCFMT_LEFT;
            ListView_InsertColumn(list_, i, &column);
        }
        int columnOrder[]{0, categoryColumn, 1, 2, 3};
        ListView_SetColumnOrderArray(list_, static_cast<int>(std::size(columnOrder)), columnOrder);
        RefreshCategoryColors();
        selectionLabel_ = Add(L"STATIC", L"", SS_LEFT | SS_ENDELLIPSIS, 562, 82, 346, 22, 0, moveRight);
        playButton_ = Button({L"Воспроизвести", L"Play"}, 562, 110, 168, play, BS_OWNERDRAW, moveRight);
        previewButton_ = Button(previewCaption, 740, 110, 168, previewClip, BS_PUSHBUTTON, moveRight);
        stopButton_ = Button(stopCaption, 562, 145, 168, stop, BS_PUSHBUTTON, moveRight);
        editHotkey_ = Button({L"Настроить хоткей", L"Set hotkey"}, 740, 145, 168, editSelectedHotkey, BS_PUSHBUTTON, moveRight);
        nowPlaying_ = Add(L"STATIC", L"", SS_LEFT | SS_ENDELLIPSIS, 562, 526, 268, 19, 0, moveRight | moveDown);
        nowPreview_ = Add(L"STATIC", L"", SS_LEFT | SS_ENDELLIPSIS, 562, 546, 268, 19, 0, moveRight | moveDown);
        positionLabels_[0] = Add(L"STATIC", L"", SS_RIGHT, 832, 526, 76, 19, 0, moveRight | moveDown);
        positionLabels_[1] = Add(L"STATIC", L"", SS_RIGHT, 832, 546, 76, 19, 0, moveRight | moveDown);
        Label({L"Громкость", L"Volume"}, 562, 189, 102, 22, moveRight);
        volumeValue_ = Label(L"", 674, 189, 49, 22, moveRight);
        resetButton_ = Button({L"Сброс", L"Reset"}, 853, 183, 55, resetVolume, BS_PUSHBUTTON, moveRight);
        volume_ = Add(TRACKBAR_CLASSW, L"", TBS_AUTOTICKS | WS_TABSTOP,
                      729, 177, 120, 40, volumeSlider, moveRight);
        SendMessageW(volume_, TBM_SETRANGE, FALSE, MAKELPARAM(0, maxClipVolume));
        SendMessageW(volume_, TBM_SETTICFREQ, 100, 0);
        SendMessageW(volume_, TBM_SETPAGESIZE, 0, 10);
        favorite_ = Button({L"В избранном", L"Favorite"}, 562, 223, 168, favoriteClip, BS_AUTOCHECKBOX, moveRight);
        normalize_ = Button(normalizeSound, 740, 223, 168, normalizeClip, BS_PUSHBUTTON, moveRight);
        Label({L"Категория", L"Category"}, 562, 264, 83, 21, moveRight);
        categoryInput_ = Add(L"COMBOBOX", L"", CBS_DROPDOWN | WS_TABSTOP | WS_VSCROLL | CBS_AUTOHSCROLL,
                             648, 260, 166, 215, categoryInput, moveRight);
        SendMessageW(categoryInput_, CB_LIMITTEXT, 64, 0);
        COMBOBOXINFO categoryInfo{};
        categoryInfo.cbSize = sizeof(categoryInfo);
        if (GetComboBoxInfo(categoryInput_, &categoryInfo)) categoryEdit_ = categoryInfo.hwndItem;
        SetCue(categoryEdit_, noCategory);
        saveCategory_ = Button({L"Сохранить", L"Save"}, 821, 259, 87, saveCategory, BS_PUSHBUTTON, moveRight);
        Add(L"BUTTON", {L"Маршрут Voicemeeter", L"Voicemeeter routing"}, BS_GROUPBOX, 548, 315, 374, 180, 0, moveRight);
        output_ = Add(L"COMBOBOX", L"", CBS_DROPDOWNLIST | WS_VSCROLL | WS_TABSTOP,
                      562, 340, 346, 170, outputPicker, moveRight);
        mixerStatus_ = Label(L"", 562, 371, 346, 22, moveRight);
        routeStatus_ = Add(L"STATIC", L"", SS_LEFT | SS_ENDELLIPSIS, 562, 397, 346, 20, 0, moveRight);
        for (size_t i = 0; i < std::size(buses); ++i) {
            const auto& bus = buses[i];
            const bool outputA = i < 5;
            const auto column = static_cast<int>(outputA ? i : i - 5);
            busControls_[i] = Button(bus.label, 562 + column * 43, outputA ? 425 : 456,
                                     43, bus.control, BS_AUTOCHECKBOX, moveRight);
        }
        muted_ = Button({L"Без звука", L"Mute"}, 697, 456, 92, mute, BS_AUTOCHECKBOX, moveRight);
        mixerButton_ = Button({L"Микшер", L"Mixer"}, 830, 456, 78, showMixer, BS_PUSHBUTTON, moveRight);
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
        repeat_ = ReadSetting(settingsKey, L"StopOnRepeat").value_or(0) ? RepeatMode::Stop : RepeatMode::Layer;
        activeProfile_ = ReadTextSetting(L"HotkeyProfile");
        PopulateProfiles();
        Reload();
        Layout();
        SyncPlaying();
        if (NeedsFolder()) ToggleSettings();
    }

    ~App() {
        normalizer_.request_stop();
        importer_.request_stop();
        if (normalizer_.joinable()) normalizer_.join();
        if (importer_.joinable()) importer_.join();
        if (mixerShortcutRegistered_) remote_.SetMixerButton(false, window_, trayOpen);
        Shell_NotifyIconW(NIM_DELETE, &tray_);
        if (uiFont_) DeleteObject(uiFont_);
        if (titleFont_) DeleteObject(titleFont_);
    }

    void Visible(bool visible) {
        const bool poll = visible && !settingsOpen_;
        if (mixerPolling_ == poll) return;
        mixerPolling_ = poll;
        player_.ShowPositions(poll);
        if (poll) {
            SyncPositions();
            SyncMixer(true);
            SetTimer(window_, mixerTimer, 750, nullptr);
        } else {
            KillTimer(window_, mixerTimer);
        }
    }

    void Timer(UINT_PTR id) {
        if (id == mixerTimer) {
            SyncMixer();
        } else if (id == shortcutTimer && shortcutRetrying_) {
            RefreshEdition();
            SyncMixerShortcut(true, true);
        }
    }

    void Hide() {
        ShowWindow(window_, trayAdded_ ? SW_HIDE : SW_MINIMIZE);
    }

    void Show() {
        ShowWindow(window_, SW_RESTORE);
        SetForegroundWindow(window_);
    }

    void Layout() {
        RECT client{};
        GetClientRect(window_, &client);
        const int dx = std::max(static_cast<int>(client.right), minWindowWidth) - windowWidth;
        const int dy = std::max(static_cast<int>(client.bottom), minWindowHeight) - windowHeight;
        for (const auto& p : placements_) {
            SetWindowPos(p.window, nullptr, p.x + (p.anchor & moveRight ? dx : 0),
                         p.y + (p.anchor & moveDown ? dy : 0), p.width + (p.anchor & growWide ? dx : 0),
                         p.height + (p.anchor & growTall ? dy : 0), SWP_NOZORDER | SWP_NOACTIVATE);
        }
        if (list_) {
            RECT area{};
            GetClientRect(list_, &area);
            const int width = static_cast<int>(area.right) - GetSystemMetrics(SM_CXVSCROLL);
            const int hotkey = std::clamp((width - 410) / 3 + 71, 69, 123);
            const int category = std::clamp((width - 410) / 3 + 94, 92, 148);
            constexpr int volume = 80;
            constexpr int duration = 78;
            ListView_SetColumnWidth(list_, 0, std::max(85, width - hotkey - category - volume - duration));
            ListView_SetColumnWidth(list_, 1, hotkey);
            ListView_SetColumnWidth(list_, 2, volume);
            ListView_SetColumnWidth(list_, 3, duration);
            ListView_SetColumnWidth(list_, categoryColumn, category);
        }
    }

    bool DrawButton(const DRAWITEMSTRUCT& draw) {
        if (draw.hwndItem != playButton_) return false;
        const bool disabled = (draw.itemState & ODS_DISABLED) != 0;
        const bool pressed = (draw.itemState & ODS_SELECTED) != 0;
        const int background = disabled ? COLOR_BTNFACE : pressed ? COLOR_HOTLIGHT : COLOR_HIGHLIGHT;
        const int foreground = disabled ? COLOR_GRAYTEXT : COLOR_HIGHLIGHTTEXT;
        const int saved = SaveDC(draw.hDC);
        FillRect(draw.hDC, &draw.rcItem, GetSysColorBrush(background));
        SetBkMode(draw.hDC, TRANSPARENT);
        SetTextColor(draw.hDC, GetSysColor(foreground));
        if (uiFont_) SelectObject(draw.hDC, uiFont_);
        wchar_t text[80]{};
        GetWindowTextW(playButton_, text, static_cast<int>(std::size(text)));
        RECT label = draw.rcItem;
        DrawTextW(draw.hDC, text, -1, &label, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
        if (draw.itemState & ODS_FOCUS) {
            RECT focus = draw.rcItem;
            InflateRect(&focus, -3, -3);
            DrawFocusRect(draw.hDC, &focus);
        }
        RestoreDC(draw.hDC, saved);
        return true;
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
        AppendMenuW(menu, MF_STRING, trayOpen, Text({L"Открыть", L"Open"}));
        AppendMenuW(menu, MF_STRING, stop, Text({L"Остановить всё", L"Stop all"}));
        AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
        AppendMenuW(menu, MF_STRING, trayExit, Text({L"Выход", L"Exit"}));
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
        if (id == play) Play(SelectedClip());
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
        if (id == categoryFilterPicker && notification == CBN_SELCHANGE) ChangeCategoryFilter();
        if (id == saveCategory) SaveCategory();
        if (id == editCategory) SetFocus(categoryEdit_ ? categoryEdit_ : categoryInput_);
        if (id == contextFavorite) {
            Button_SetCheck(favorite_, Button_GetCheck(favorite_) == BST_CHECKED ? BST_UNCHECKED : BST_CHECKED);
            ChangeFavorite();
        }
        if (id == resetVolume) {
            SendMessageW(volume_, TBM_SETPOS, TRUE, 100);
            ChangeClipVolume(100, true);
        }
        if (id == renameClip) BeginRename();
        if (id == revealClip) RevealClip();
        if (id == normalizeClip) NormalizeMenu();
        if (id == repeatAction && notification == CBN_SELCHANGE) ChangeRepeat();
        if (id == languagePicker && notification == CBN_SELCHANGE) ChangeLanguage();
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
        const auto gain = static_cast<unsigned>(SendMessageW(volume_, TBM_GETPOS, 0, 0));
        ChangeClipVolume(gain, action != TB_THUMBTRACK);
    }

    LRESULT ListNotification(NMHDR& message) {
        if (message.hwndFrom != list_) return 0;
        switch (message.code) {
            case LVN_ITEMCHANGED: {
                const auto& item = reinterpret_cast<const NMLISTVIEW&>(message);
                if (!updatingList_ && (item.uChanged & LVIF_STATE) &&
                    ((item.uOldState ^ item.uNewState) & LVIS_SELECTED) && !selectionSyncPending_) {
                    selectionSyncPending_ = PostMessageW(window_, selectionChangedMessage, 0, 0) != FALSE;
                }
                break;
            }
            case NM_DBLCLK: {
                const int row = reinterpret_cast<const NMITEMACTIVATE&>(message).iItem;
                if (row >= 0 && static_cast<size_t>(row) < visibleClips_.size()) Play(visibleClips_[row]);
                break;
            }
            case LVN_KEYDOWN:
                if (reinterpret_cast<const NMLVKEYDOWN&>(message).wVKey == VK_F2) {
                    PostMessageW(window_, WM_COMMAND, renameClip, 0);
                }
                break;
            case LVN_BEGINLABELEDITW:
                return !startingRename_;
            case LVN_ENDLABELEDITW:
                EndRename(reinterpret_cast<const NMLVDISPINFOW&>(message).item);
                return FALSE;
        }
        return 0;
    }

    void SelectionChanged() {
        if (!std::exchange(selectionSyncPending_, false)) return;
        SyncSelection(true);
    }

    void RefreshCategoryColors() {
        HIGHCONTRASTW contrast{};
        contrast.cbSize = sizeof(contrast);
        HIMAGELIST images = nullptr;
        if (!SystemParametersInfoW(SPI_GETHIGHCONTRAST, contrast.cbSize, &contrast, 0) ||
            !(contrast.dwFlags & HCF_HIGHCONTRASTON)) {
            images = CreateCategoryImages();
        }
        if (const auto previous = ListView_SetImageList(list_, images, LVSIL_SMALL)) ImageList_Destroy(previous);
    }

    HIMAGELIST CreateCategoryImages() const {
        constexpr int size = 10;
        const auto images = ImageList_Create(size, size, ILC_COLOR24 | ILC_MASK,
                                             static_cast<int>(std::size(categoryColors[0])), 0);
        if (!images) return nullptr;
        const auto screen = GetDC(list_);
        const auto canvas = CreateCompatibleDC(screen);
        const auto bitmap = CreateCompatibleBitmap(screen, size, size);
        const auto previous = canvas && bitmap ? SelectObject(canvas, bitmap) : nullptr;
        if (previous) {
            const auto background = GetSysColor(COLOR_WINDOW);
            const bool dark = GetRValue(background) + GetGValue(background) + GetBValue(background) < 384;
            constexpr auto transparent = RGB(255, 0, 255);
            const RECT bounds{0, 0, size, size};
            const RECT marker{1, 1, size - 1, size - 1};
            const auto brush = static_cast<HBRUSH>(GetStockObject(DC_BRUSH));
            for (const auto color : categoryColors[dark]) {
                SetDCBrushColor(canvas, transparent);
                FillRect(canvas, &bounds, brush);
                SetDCBrushColor(canvas, color);
                FillRect(canvas, &marker, brush);
                ImageList_AddMasked(images, bitmap, transparent);
            }
            SelectObject(canvas, previous);
        }
        if (bitmap) DeleteObject(bitmap);
        if (canvas) DeleteDC(canvas);
        if (screen) ReleaseDC(list_, screen);
        if (ImageList_GetImageCount(images) == static_cast<int>(std::size(categoryColors[0]))) return images;
        ImageList_Destroy(images);
        return nullptr;
    }

    void ListMenu(HWND source, LPARAM point) {
        if (source != list_) return;
        POINT cursor{GET_X_LPARAM(point), GET_Y_LPARAM(point)};
        if (cursor.x == -1 && cursor.y == -1) {
            const auto selected = static_cast<size_t>(ListView_GetNextItem(list_, -1, LVNI_SELECTED));
            if (selected >= visibleClips_.size()) return;
            RECT row{};
            if (!ListView_GetItemRect(list_, static_cast<int>(selected), &row, LVIR_BOUNDS)) return;
            cursor = {row.left + 12, row.bottom};
            ClientToScreen(list_, &cursor);
        } else {
            LVHITTESTINFO hit{};
            hit.pt = cursor;
            ScreenToClient(list_, &hit.pt);
            const int row = ListView_HitTest(list_, &hit);
            if (row < 0) return;
            if (!(ListView_GetItemState(list_, row, LVIS_SELECTED) & LVIS_SELECTED)) {
                ListView_SetItemState(list_, -1, 0, LVIS_SELECTED);
                ListView_SetItemState(list_, row, LVIS_SELECTED | LVIS_FOCUSED, LVIS_SELECTED | LVIS_FOCUSED);
            }
        }
        const int count = ListView_GetSelectedCount(list_);
        if (!count) return;
        const auto menu = CreatePopupMenu();
        if (!menu) return;
        if (count == 1) {
            AppendMenuW(menu, MF_STRING, renameClip, Text({L"Переименовать\tF2", L"Rename\tF2"}));
            AppendMenuW(menu, MF_STRING | (clips_[SelectedClip()].favorite ? MF_CHECKED : MF_UNCHECKED),
                        contextFavorite, Text({L"Избранное", L"Favorite"}));
            AppendMenuW(menu, MF_STRING, editSelectedHotkey, Text({L"Настроить хоткей…", L"Set hotkey…"}));
            AppendMenuW(menu, MF_STRING, revealClip, Text({L"Показать файл в Проводнике", L"Show file in Explorer"}));
            AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
        }
        AppendMenuW(menu, MF_STRING, editCategory, Text({L"Назначить категорию…", L"Assign category…"}));
        const int selected = TrackPopupMenu(menu, TPM_RETURNCMD | TPM_RIGHTBUTTON,
                                            cursor.x, cursor.y, 0, window_, nullptr);
        DestroyMenu(menu);
        if (selected) Command(selected, 0);
    }

    void RefreshRenamed() {
        if (renamedPath_.empty()) return;
        ReloadClips(std::exchange(renamedPath_, {}));
        SyncPlaying();
        SetWindowTextW(status_, Text({L"Клип переименован. Его настройки сохранены.", L"Clip renamed. Its settings were kept."}));
    }

    void SyncPlaying() {
        const auto regular = player_.State(false);
        const auto local = player_.State(true);
        regularPlaying_ = regular.count != 0;
        localPlaying_ = local.count != 0;
        const auto line = [&](const wchar_t* prefix, const Playing& playing) {
            const auto matching = std::ranges::find(clips_, playing.volume, &Sound::volume);
            std::wstring text = prefix + (matching == clips_.end() ? playing.path.stem().wstring() : matching->name);
            if (playing.count > 1) text += L" +" + std::to_wstring(playing.count - 1);
            return text;
        };
        SetWindowTextW(nowPlaying_, regular.count ? line(Text({L"В микшере · ", L"In mixer · "}), regular).c_str() : Text({L"Микшер · готов", L"Mixer · ready"}));
        SetWindowTextW(nowPreview_, local.count ? line(Text({L"Только мне · ", L"Preview · "}), local).c_str() : Text({L"Предпрослушивание · готово", L"Preview · ready"}));
        SetWindowTextW(previewButton_, Text(localPlaying_ ? Caption{L"Стоп локально", L"Stop preview"} : previewCaption));
        EnableWindow(previewButton_, localPlaying_ || SelectedClip() < clips_.size());
        if (mixerPolling_) SyncPositions();
    }

    HBRUSH StatusBrush(HWND control, HDC canvas) const {
        if ((control == nowPlaying_ && !regularPlaying_) || (control == nowPreview_ && !localPlaying_)) {
            SetTextColor(canvas, GetSysColor(COLOR_GRAYTEXT));
            SetBkColor(canvas, GetSysColor(COLOR_BTNFACE));
            return GetSysColorBrush(COLOR_BTNFACE);
        }
        return nullptr;
    }

    void SyncPositions() {
        if (!mixerPolling_) return;
        const auto positions = player_.Positions();
        for (size_t lane = 0; lane < positions.size(); ++lane) {
            if (positions[lane] == shownPositions_[lane]) continue;
            shownPositions_[lane] = positions[lane];
            SetWindowTextW(positionLabels_[lane], positions[lane] ? TimeText(*positions[lane]).c_str() : L"");
        }
    }

    void FinishNormalization(size_t analyzed) {
        if (!normalizer_.joinable()) return;
        const bool cancelled = normalizer_.get_stop_token().stop_requested();
        normalizer_.join();
        auto targets = std::exchange(normalizationTargets_, {});
        std::vector<NormalizationUndo> undo;
        size_t updated = 0;
        unsigned singleGain = 0;
        Caption singleStatus{L"Клип изменился за время анализа.", L"The clip changed during analysis."};
        for (size_t i = 0; i < std::min(analyzed, targets.size()); ++i) {
            const auto& target = targets[i];
            const auto clip = std::ranges::lower_bound(clips_, target.path, {}, &Sound::path);
            if (clip == clips_.end() || clip->path != target.path || clip->volume != target.volume ||
                clip->volumeRevision != target.revision) continue;
            if (target.gain > maxClipVolume) {
                singleStatus = {L"Не удалось проанализировать WAV.", L"Could not analyze the WAV file."};
            } else if (!target.gain) {
                singleStatus = {L"В клипе слишком тихий сигнал для выравнивания.", L"The clip is too quiet to normalize."};
            } else if (clip->volume->load(std::memory_order_relaxed) != target.gain &&
                       !SaveClipSetting(clip->path, clip->extra, L"Volume", target.gain)) {
                singleStatus = {L"Не удалось сохранить громкость звука.", L"Could not save the clip volume."};
            } else {
                const auto previous = clip->volume->load(std::memory_order_relaxed);
                if (previous != target.gain) {
                    ApplyNormalizedGain(clip, target.gain);
                    if (normalizationBatch_) undo.push_back({clip->volume, clip->volumeRevision, previous});
                }
                singleGain = target.gain;
                ++updated;
            }
        }
        if (!undo.empty()) normalizationUndo_ = std::move(undo);
        const auto count = targets.size();
        SyncSelection();
        if (count == 1 && !cancelled) {
            if (updated) {
                const auto message = Text({L"Громкость выровнена до ", L"Volume normalized to "}) +
                    std::to_wstring(singleGain) + L"%.";
                SetWindowTextW(status_, message.c_str());
            } else {
                SetWindowTextW(status_, Text(singleStatus));
            }
        } else {
            const auto message = (cancelled ? Text({L"Анализ отменён. Обновлено ", L"Analysis cancelled. Updated "})
                                             : Text({L"Громкость обновлена у ", L"Updated volume for "})) +
                std::to_wstring(updated) + Text({L" из ", L" of "}) + std::to_wstring(count) +
                Text({L" клипов.", L" clips."});
            SetWindowTextW(status_, message.c_str());
        }
    }

    void ApplyNormalizedGain(std::vector<Sound>::iterator clip, unsigned gain) {
        ++clip->volumeRevision;
        clip->volume->store(gain, std::memory_order_relaxed);
        const auto index = static_cast<size_t>(clip - clips_.begin());
        const auto visible = std::ranges::lower_bound(visibleClips_, index);
        if (visible != visibleClips_.end() && *visible == index) {
            SetCell(static_cast<int>(visible - visibleClips_.begin()), 2, VolumeText(*clip));
        }
    }

    void UndoNormalization() {
        if (normalizer_.joinable() || normalizationUndo_.empty()) return;
        auto undo = std::exchange(normalizationUndo_, {});
        std::ranges::sort(undo, {}, &NormalizationUndo::volume);
        size_t restored = 0;
        for (auto clip = clips_.begin(); clip != clips_.end(); ++clip) {
            const auto entry = std::ranges::lower_bound(undo, clip->volume, {}, &NormalizationUndo::volume);
            if (entry == undo.end() || entry->volume != clip->volume || entry->revision != clip->volumeRevision) continue;
            if (SaveClipSetting(clip->path, clip->extra, L"Volume", entry->gain)) {
                ApplyNormalizedGain(clip, entry->gain);
                ++restored;
            } else {
                normalizationUndo_.push_back(*entry);
            }
        }
        SyncSelection();
        const auto text = Text({L"Восстановлена громкость у ", L"Restored volume for "}) + std::to_wstring(restored) +
            Text({L" из ", L" of "}) + std::to_wstring(undo.size()) + Text({L" клипов.", L" clips."});
        SetWindowTextW(status_, text.c_str());
    }

    void NormalizationProgress(size_t processed) {
        if (!normalizer_.joinable()) return;
        normalizationDone_ = processed;
        ShowNormalizationProgress();
    }

    void FinishImport() {
        if (!importer_.joinable()) return;
        importer_.join();
        EnableWindow(addButton_, TRUE);
        if (importResult_.added) ReloadClips();
        std::wstring text = Text({L"Добавлено: ", L"Added: "}) + std::to_wstring(importResult_.added);
        if (importResult_.duplicates) text += Text({L" · Уже есть: ", L" · Already present: "}) + std::to_wstring(importResult_.duplicates);
        if (importResult_.failed) text += Text({L" · Не добавлено: ", L" · Skipped: "}) + std::to_wstring(importResult_.failed) +
            Text({L" (формат, декодер или запись на диск)", L" (format, decoder or disk write)"});
        SetWindowTextW(status_, text.c_str());
    }

    void SyncMixer(bool refreshShortcut = false) {
        RefreshEdition();
        const int strip = SelectedStrip();
        float gain = 0;
        const bool connected = strip >= 0 && remote_.Read(Parameter(strip, "Gain").c_str(), gain);
        wchar_t label[160]{};
        if (connected) {
            swprintf(label, std::size(label), Text({L"%ls   ·   Канал %d   ·   %+.1f дБ", L"%ls   ·   Strip %d   ·   %+.1f dB"}),
                     EditionName(edition_), strip + 1, static_cast<double>(gain));
        } else if (!remote_.Available()) {
            std::wcscpy(label, Text({L"Voicemeeter Remote API недоступен.", L"Voicemeeter Remote API unavailable."}));
        } else if (!edition_) {
            std::wcscpy(label, Text({L"Запустите Voicemeeter, чтобы воспроизвести звук.", L"Start Voicemeeter to play sounds."}));
        } else {
            std::wcscpy(label, Text({L"Выберите доступный вход для этой редакции Voicemeeter.", L"Choose an input supported by this edition."}));
        }
        SetWindowTextW(mixerStatus_, label);
        for (size_t i = 0; i < std::size(buses); ++i) {
            const auto& bus = buses[i];
            SyncCheck(busControls_[i], edition_ >= bus.edition ? strip : -1, bus.parameter);
        }
        SyncCheck(muted_, strip, "Mute");
        SyncRouteSummary();
        EnableWindow(mixerButton_, edition_ != 0);
        SyncMixerShortcut(refreshShortcut);
        UpdatePlayButton();
    }

    void SaveWindowSize() const {
        if (IsIconic(window_) || IsZoomed(window_)) return;
        RECT client{};
        if (GetClientRect(window_, &client) && client.right >= minWindowWidth && client.bottom >= minWindowHeight) {
            SaveSetting(settingsKey, L"WindowWidth", client.right);
            SaveSetting(settingsKey, L"WindowHeight", client.bottom);
        }
    }

    bool HandleKey(const MSG& message) {
        if (message.message != WM_KEYDOWN) return false;
        if (message.wParam == 'A' && GetFocus() == list_ && GetKeyState(VK_CONTROL) < 0 &&
            GetKeyState(VK_MENU) >= 0) {
            ListView_SetItemState(list_, -1, LVIS_SELECTED, LVIS_SELECTED);
            return true;
        }
        if (message.wParam == 'F' && GetKeyState(VK_CONTROL) < 0 && GetKeyState(VK_MENU) >= 0 &&
            (!hotkeyEdit_ || GetFocus() != hotkeyEdit_)) {
            if (settingsOpen_) ToggleSettings();
            SetFocus(search_);
            SendMessageW(search_, EM_SETSEL, 0, -1);
            return true;
        }
        if (message.wParam == VK_ESCAPE && GetFocus() == search_ && GetWindowTextLengthW(search_)) {
            SetWindowTextW(search_, L"");
            return true;
        }
        if (message.wParam == VK_RETURN && categoryEdit_ && GetFocus() == categoryEdit_ &&
            !SendMessageW(categoryInput_, CB_GETDROPPEDSTATE, 0, 0)) {
            SaveCategory();
            return true;
        }
        return false;
    }

    void AudioError(unsigned error, bool preview) {
        if (preview && error == 0x8889000A) {
            SetWindowTextW(status_, Text({L"Выход занят. Выберите другой выход Windows или отдельный вход с маршрутом только A1.", L"The output is busy. Choose another Windows output or a separate A1-only input."}));
            return;
        }
        if (error == 0) {
            SetWindowTextW(status_, Text({L"Не удалось прочитать клип. Проверьте файл WAV PCM 16 бит (моно или стерео).",
                                         L"Could not read the clip. Check the 16-bit PCM WAV file (mono or stereo)."}));
            return;
        }
        wchar_t message[110]{};
        swprintf(message, std::size(message), Text({L"Не удалось воспроизвести звук (0x%08X). Проверьте вход.", L"Could not play the sound (0x%08X). Check the input."}), error);
        SetWindowTextW(status_, message);
    }

private:
    const wchar_t* Text(Caption caption) const {
        return english_ && caption.en ? caption.en : caption.ru;
    }

    void SetCue(HWND edit, Caption caption) {
        SendMessageW(edit, EM_SETCUEBANNER, FALSE, reinterpret_cast<LPARAM>(Text(caption)));
    }

    HWND Add(const wchar_t* kind, Caption caption, DWORD style, int x, int y,
             int width, int height, int id = 0, unsigned anchor = 0) {
        const auto control = CreateWindowExW(0, kind, Text(caption), WS_CHILD | WS_VISIBLE | style,
                                             x, y, width, height, window_,
                                             reinterpret_cast<HMENU>(static_cast<INT_PTR>(id)), nullptr, nullptr);
        SendMessageW(control, WM_SETFONT,
                     reinterpret_cast<WPARAM>(uiFont_ ? uiFont_ : GetStockObject(DEFAULT_GUI_FONT)), TRUE);
        if (pageControls_) pageControls_->push_back(control);
        placements_.push_back({control, x, y, width, height, anchor, caption});
        return control;
    }

    HWND Label(Caption caption, int x, int y, int width, int height, unsigned anchor = 0) {
        return Add(L"STATIC", caption, SS_LEFT, x, y, width, height, 0, anchor);
    }

    HWND Button(Caption caption, int x, int y, int width, int id, DWORD style = BS_PUSHBUTTON, unsigned anchor = 0) {
        return Add(L"BUTTON", caption, style | WS_TABSTOP, x, y, width, 27, id, anchor);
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
            const auto label = DisplayOutputName(output);
            SendMessageW(output_, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(label.c_str()));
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
        SyncMixer(true);
        SetDefaultStatus();
    }

    void ReloadClips(const std::filesystem::path& preferred = {}) {
        const auto previous = SelectedClip();
        const auto selectedPath = !preferred.empty() ? preferred
            : previous < clips_.size() ? clips_[previous].path : std::filesystem::path{};
        for (auto& clip : clips_) {
            if (clip.binding.id) UnregisterHotKey(window_, clip.binding.id);
            clip.binding.id = 0;
        }
        auto oldClips = std::move(clips_);
        if (!preferred.empty()) std::ranges::sort(oldClips, {}, &Sound::path);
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
            const bool existing = old != oldClips.end() && old->path == path;
            auto volume = existing ? old->volume
                : std::make_shared<std::atomic<unsigned>>(gain);
            auto name = path.stem().wstring();
            const bool favorite = ReadClipSetting(path, extra, L"Favorite").value_or(0) != 0;
            const auto duration = WavDuration(path);
            auto category = ReadClipCategory(path, extra);
            Sound clip{std::move(path), std::move(name), std::move(volume),
                       duration, std::move(category), {}, extra, favorite, existing ? old->volumeRevision : 0};
            clips_.push_back(std::move(clip));
        }
        if (migrate && migrated && !error && !folder_.empty()) SaveSetting(settingsKey, L"HotkeysInitialized", 1);
        BindHotkeys();
        SyncCategories();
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
        SyncProfiles();
    }

    void SyncProfiles() {
        SendMessageW(profilesPicker_, CB_RESETCONTENT, 0, 0);
        SendMessageW(profilesPicker_, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(Text({L"По умолчанию", L"Default profile"})));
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
            SetWindowTextW(status_, Text({L"Не удалось переключить профиль.", L"Could not switch profiles."}));
            return;
        }
        activeProfile_ = profile;
        BindHotkeys();
        PopulateList(SelectedClip());
        if (hotkeyEdit_) SyncHotkeyEditor();
        SetWindowTextW(status_, Text({L"Профиль хоткеев переключён.", L"Hotkey profile switched."}));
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
            SetWindowTextW(status_, Text({L"Укажите уникальное имя профиля без обратной косой черты.", L"Enter a unique profile name without a backslash."}));
            return;
        }
        if (!SaveTextSetting(L"HotkeyProfile", name)) {
            PopulateProfiles();
            SetWindowTextW(status_, Text({L"Профиль создан. Выберите его в списке.", L"Profile created. Select it from the list."}));
            return;
        }
        activeProfile_ = name;
        PopulateProfiles();
        BindHotkeys();
        PopulateList(SelectedClip());
        SyncHotkeyEditor();
        SetWindowTextW(profileName_, L"");
        SetWindowTextW(status_, Text({L"Профиль создан. Назначьте хоткеи в настройках.", L"Profile created. Assign hotkeys in Settings."}));
    }

    void PopulateList(size_t preferredClip, std::span<const size_t> selectedClips = {}) {
        wchar_t query[256]{};
        GetWindowTextW(search_, query, static_cast<int>(std::size(query)));
        const bool favoritesOnly = Button_GetCheck(favoritesOnly_) == BST_CHECKED;
        const bool redraw = (GetWindowLongPtrW(list_, GWL_STYLE) & WS_VISIBLE) != 0;
        updatingList_ = true;
        visibleClips_.clear();
        if (redraw) SendMessageW(list_, WM_SETREDRAW, FALSE, 0);
        ListView_DeleteAllItems(list_);
        int selection = 0;
        bool selectionRestored = false;
        for (size_t i = 0; i < clips_.size(); ++i) {
            const auto& clip = clips_[i];
            if (favoritesOnly && !clip.favorite) continue;
            if (!categoryFilter_.empty() && CompareCategories(clip.category, categoryFilter_) != CSTR_EQUAL) continue;
            if (*query && FindNLSStringEx(LOCALE_NAME_INVARIANT, FIND_FROMSTART | NORM_IGNORECASE,
                                          clip.name.c_str(), -1, query, -1, nullptr, nullptr, nullptr, 0) < 0) continue;
            auto name = SoundName(clip);
            LVITEMW item{};
            item.mask = LVIF_TEXT | LVIF_IMAGE;
            item.iItem = static_cast<int>(visibleClips_.size());
            item.pszText = name.data();
            item.iImage = I_IMAGENONE;
            const int row = ListView_InsertItem(list_, &item);
            if (row < 0) break;
            if (i == preferredClip) selection = row;
            SetCell(row, 1, SoundHotkey(clip));
            SetCell(row, 2, VolumeText(clip));
            SetCell(row, 3, clip.duration ? TimeText(clip.duration) : L"—");
            if (!clip.category.empty()) {
                LVITEMW category{};
                category.mask = LVIF_TEXT | LVIF_IMAGE;
                category.iItem = row;
                category.iSubItem = categoryColumn;
                category.pszText = const_cast<wchar_t*>(clip.category.c_str());
                category.iImage = static_cast<int>(clip.categoryTint) - 1;
                ListView_SetItem(list_, &category);
            }
            visibleClips_.push_back(i);
            if (std::ranges::binary_search(selectedClips, i)) {
                if (!selectionRestored) selection = row;
                selectionRestored = true;
                ListView_SetItemState(list_, row, LVIS_SELECTED, LVIS_SELECTED);
            }
        }
        if (!visibleClips_.empty()) {
            ListView_SetItemState(list_, selection, LVIS_SELECTED | LVIS_FOCUSED, LVIS_SELECTED | LVIS_FOCUSED);
            ListView_EnsureVisible(list_, selection, FALSE);
        }
        if (redraw) {
            SendMessageW(list_, WM_SETREDRAW, TRUE, 0);
            InvalidateRect(list_, nullptr, TRUE);
        }
        updatingList_ = false;
        selectionSyncPending_ = false;
        SyncSelection(true);
    }

    void SyncCategoryFilter() {
        SendMessageW(categoryFilterPicker_, CB_RESETCONTENT, 0, 0);
        SendMessageW(categoryFilterPicker_, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(Text(allCategories)));
        int selected = 0;
        for (const auto& category : categories_) {
            const auto entry = SendMessageW(categoryFilterPicker_, CB_ADDSTRING, 0,
                                            reinterpret_cast<LPARAM>(category.c_str()));
            if (entry > 0 && CompareCategories(category, categoryFilter_) == CSTR_EQUAL) {
                selected = static_cast<int>(entry);
            }
        }
        if (!selected) categoryFilter_.clear();
        SendMessageW(categoryFilterPicker_, CB_SETCURSEL, selected, 0);
    }

    void SyncCategories() {
        categories_.clear();
        for (const auto& clip : clips_) {
            if (!clip.category.empty()) categories_.push_back(clip.category);
        }
        std::ranges::sort(categories_, [](const auto& a, const auto& b) {
            return CompareCategories(a, b) == CSTR_LESS_THAN;
        });
        categories_.erase(std::unique(categories_.begin(), categories_.end(), [](const auto& a, const auto& b) {
            return CompareCategories(a, b) == CSTR_EQUAL;
        }), categories_.end());
        for (auto& clip : clips_) {
            clip.categoryTint = 0;
            if (clip.category.empty()) continue;
            const auto canonical = std::ranges::lower_bound(categories_, clip.category, [](const auto& a, const auto& b) {
                return CompareCategories(a, b) == CSTR_LESS_THAN;
            });
            if (canonical == categories_.end()) continue;
            uint32_t hash = 2166136261u;
            for (const auto ch : *canonical) hash = (hash ^ ch) * 16777619u;
            clip.categoryTint = static_cast<unsigned>(hash % std::size(categoryColors[0])) + 1;
        }
        SyncCategoryFilter();
        SendMessageW(categoryInput_, CB_RESETCONTENT, 0, 0);
        for (const auto& category : categories_) {
            SendMessageW(categoryInput_, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(category.c_str()));
        }
        categoryRow_ = SIZE_MAX;
    }

    void ChangeCategoryFilter() {
        const auto selected = SendMessageW(categoryFilterPicker_, CB_GETCURSEL, 0, 0);
        if (selected < 0 || static_cast<size_t>(selected) > categories_.size()) return;
        categoryFilter_ = selected ? categories_[selected - 1] : std::wstring{};
        PopulateList(SelectedClip());
        SetDefaultStatus();
    }

    void SaveCategory() {
        std::vector<size_t> selected;
        for (int row = -1; (row = ListView_GetNextItem(list_, row, LVNI_SELECTED)) >= 0;) {
            selected.push_back(visibleClips_[row]);
        }
        if (selected.empty()) return;
        wchar_t input[65]{};
        GetWindowTextW(categoryInput_, input, static_cast<int>(std::size(input)));
        std::wstring category(input);
        const auto first = category.find_first_not_of(L" \t");
        category = first == std::wstring::npos ? std::wstring{}
            : category.substr(first, category.find_last_not_of(L" \t") - first + 1);
        const auto existing = std::ranges::find_if(categories_, [&](const auto& name) {
            return CompareCategories(name, category) == CSTR_EQUAL;
        });
        if (existing != categories_.end()) category = *existing;
        size_t saved = 0;
        for (const auto index : selected) {
            auto& clip = clips_[index];
            if (clip.category == category || SaveClipCategory(clip.path, clip.extra, category)) {
                clip.category = category;
                ++saved;
            }
        }
        if (!saved) {
            SetWindowTextW(status_, Text({L"Не удалось сохранить категорию.", L"Could not save the category."}));
            return;
        }
        SyncCategories();
        PopulateList(selected.front(), selected);
        if (selected.size() == 1) {
            SetWindowTextW(status_, category.empty() ? Text({L"Категория снята.", L"Category cleared."})
                                                       : Text({L"Категория сохранена.", L"Category saved."}));
        } else {
            const auto text = Text({L"Категория обновлена у ", L"Category updated for "}) + std::to_wstring(saved) +
                Text({L" из ", L" of "}) + std::to_wstring(selected.size()) + Text({L" клипов.", L" clips."});
            SetWindowTextW(status_, text.c_str());
        }
    }

    static int ClipHotkeyId(size_t row) { return firstHotkey + 2 * static_cast<int>(row); }

    bool RegisterBinding(Binding& binding, int id) {
        if (!binding.chord) return true;
        if (!LOBYTE(binding.chord) || !RegisterHotKey(window_, id,
            HotkeyModifiers(binding.chord) | MOD_NOREPEAT, LOBYTE(binding.chord))) return false;
        binding.id = id;
        return true;
    }

    static std::wstring SoundName(const Sound& clip) {
        return clip.favorite ? L"★ " + clip.name : clip.name;
    }

    std::wstring SoundHotkey(const Sound& clip) const {
        if (!clip.binding.chord) return L"";
        auto text = HotkeyText(clip.binding.chord);
        if (!clip.binding.id) text += Text({L" (занят)", L" (in use)"});
        return text;
    }

    static std::wstring VolumeText(const Sound& clip) {
        return std::to_wstring(clip.volume->load(std::memory_order_relaxed)) + L"%";
    }

    static std::wstring TimeText(uint64_t seconds) {
        wchar_t text[32]{};
        const auto hours = static_cast<unsigned long long>(seconds / 3600);
        const auto minutes = static_cast<unsigned>(seconds / 60 % 60);
        const auto remainder = static_cast<unsigned>(seconds % 60);
        if (hours) swprintf(text, std::size(text), L"%llu:%02u:%02u", hours, minutes, remainder);
        else swprintf(text, std::size(text), L"%u:%02u", minutes, remainder);
        return text;
    }

    void SetCell(int row, int column, std::wstring text) {
        LVITEMW item{};
        item.iSubItem = column;
        item.pszText = text.data();
        SendMessageW(list_, LVM_SETITEMTEXTW, row, reinterpret_cast<LPARAM>(&item));
    }

    size_t SelectedRow() const {
        return ListView_GetSelectedCount(list_) == 1
            ? static_cast<size_t>(ListView_GetNextItem(list_, -1, LVNI_SELECTED)) : SIZE_MAX;
    }

    size_t SelectedClip() const {
        const auto row = SelectedRow();
        return row < visibleClips_.size() ? visibleClips_[row] : clips_.size();
    }

    void UpdateClipLabel(size_t clip) {
        const auto entry = std::ranges::lower_bound(visibleClips_, clip);
        if (entry == visibleClips_.end() || *entry != clip) return;
        const auto row = static_cast<int>(entry - visibleClips_.begin());
        SetCell(row, 0, SoundName(clips_[clip]));
        SetCell(row, 1, SoundHotkey(clips_[clip]));
        SetCell(row, 2, VolumeText(clips_[clip]));
    }

    void ChangeClipVolume(unsigned gain, bool persist) {
        const auto clip = SelectedClip();
        if (clip >= clips_.size()) return;
        auto& sound = clips_[clip];
        ++sound.volumeRevision;
        sound.volume->store(gain, std::memory_order_relaxed);
        SyncVolumeLabel();
        SetCell(static_cast<int>(SelectedRow()), 2, VolumeText(sound));
        if (persist && !SaveClipSetting(sound.path, sound.extra, L"Volume", gain)) {
            SetWindowTextW(status_, Text({L"Не удалось сохранить громкость звука.", L"Could not save the clip volume."}));
        }
    }

    void BeginRename() {
        const auto clip = SelectedClip();
        if (clip >= clips_.size()) return;
        if (importer_.joinable() ||
            std::ranges::find(normalizationTargets_, clips_[clip].volume, &NormalizationTarget::volume) !=
                normalizationTargets_.end()) {
            SetWindowTextW(status_, Text({L"Переименование доступно после обработки файла.", L"You can rename the clip after processing finishes."}));
            return;
        }
        SetFocus(list_);
        startingRename_ = true;
        const auto edit = ListView_EditLabel(list_, static_cast<int>(SelectedRow()));
        startingRename_ = false;
        if (!edit) return;
        SendMessageW(edit, EM_SETLIMITTEXT, 240, 0);
        SetWindowTextW(edit, clips_[clip].name.c_str());
        SendMessageW(edit, EM_SETSEL, 0, -1);
    }

    void EndRename(const LVITEMW& item) {
        if (!item.pszText || item.iItem < 0 || static_cast<size_t>(item.iItem) >= visibleClips_.size()) return;
        auto& clip = clips_[visibleClips_[item.iItem]];
        const std::wstring name(item.pszText);
        if (name == clip.name) return;
        if (name.empty() || name.size() > 240 || name.find_first_of(L"<>:\"/\\|?*") != std::wstring::npos ||
            std::ranges::any_of(name, [](wchar_t c) { return c < 32; }) || name.back() == L'.' || name.back() == L' ') {
            SetWindowTextW(status_, Text({L"Введите допустимое имя файла без точки или пробела в конце.", L"Enter a valid file name that doesn't end with a period or a space."}));
            return;
        }
        const auto to = clip.path.parent_path() / (name + clip.path.extension().wstring());
        if (!RenameClipFile(clip.path, to, clip.extra)) {
            SetWindowTextW(status_, Text({L"Не удалось переименовать клип. Проверьте имя и доступ к файлу.", L"Could not rename the clip. Check the name and file permissions."}));
            return;
        }
        clip.path = to;
        clip.name = name;
        renamedPath_ = to;
        PostMessageW(window_, refreshRenamedMessage, 0, 0);
    }

    void RevealClip() {
        const auto clip = SelectedClip();
        if (clip >= clips_.size()) return;
        const auto item = ILCreateFromPathW(clips_[clip].path.c_str());
        const auto result = item ? SHOpenFolderAndSelectItems(item, 0, nullptr, 0) : E_FAIL;
        if (item) ILFree(item);
        if (FAILED(result)) OpenFolder();
    }

    bool StopIsTarget() const {
        return SendMessageW(hotkeyTarget_, CB_GETCURSEL, 0, 0) == 1;
    }

    void SyncStopButton() {
        auto text = std::wstring(Text(stopCaption));
        if (stopBinding_.id) text += L" · " + HotkeyText(stopBinding_.chord);
        SetWindowTextW(stopButton_, text.c_str());
    }

    void SyncVolumeLabel() {
        const auto row = SelectedClip();
        SetWindowTextW(volumeValue_, row < clips_.size() ? VolumeText(clips_[row]).c_str() : L"—");
    }

    void SyncSelectionCaption(size_t row, int count) {
        if (count > 1) {
            const auto text = Text({L"Выбрано клипов: ", L"Clips selected: "}) + std::to_wstring(count);
            SetWindowTextW(selectionLabel_, text.c_str());
        } else {
            SetWindowTextW(selectionLabel_, row < clips_.size() ? clips_[row].name.c_str() : Text(emptySelection));
        }
    }

    void SyncSelection(bool selectionChanged = false) {
        UpdatePlayButton();
        const auto row = SelectedClip();
        const bool selected = row < clips_.size();
        const int count = ListView_GetSelectedCount(list_);
        SyncSelectionCaption(row, count);
        EnableWindow(volume_, selected);
        EnableWindow(previewButton_, selected || localPlaying_);
        EnableWindow(resetButton_, selected);
        EnableWindow(editHotkey_, selected);
        EnableWindow(favorite_, selected);
        SyncNormalizeButton();
        EnableWindow(categoryInput_, count != 0);
        EnableWindow(saveCategory_, count != 0);
        if (categoryRow_ != row || selectionChanged) {
            categoryRow_ = row;
            const std::wstring* category = selected ? &clips_[row].category : nullptr;
            if (count > 1) {
                for (int item = -1; (item = ListView_GetNextItem(list_, item, LVNI_SELECTED)) >= 0;) {
                    const auto& name = clips_[visibleClips_[item]].category;
                    if (category && CompareCategories(*category, name) != CSTR_EQUAL) {
                        category = nullptr;
                        break;
                    }
                    category = &name;
                }
            }
            SetWindowTextW(categoryInput_, category ? category->c_str() : L"");
            SetCue(categoryEdit_, count > 1 ? Caption{L"Общая категория", L"Shared category"} : noCategory);
        }
        Button_SetCheck(favorite_, selected && clips_[row].favorite ? BST_CHECKED : BST_UNCHECKED);
        SendMessageW(volume_, TBM_SETPOS, TRUE,
                     selected ? clips_[row].volume->load(std::memory_order_relaxed) : 0);
        SyncVolumeLabel();
        if (hotkeyEdit_ && !StopIsTarget()) SyncHotkeyEditor();
    }

    void CreateSettings() {
        pageControls_ = &settingsControls_;
        Add(L"BUTTON", {L"Папка библиотеки", L"Library folder"}, BS_GROUPBOX, 16, 57, 518, 106, 0, growWide);
        folderPath_ = Add(L"EDIT", L"", WS_BORDER | ES_READONLY | ES_AUTOHSCROLL | WS_TABSTOP,
                          29, 88, 366, 25, 0, growWide);
        Button({L"Сменить…", L"Change…"}, 405, 86, 116, chooseFolder, BS_PUSHBUTTON, moveRight);
        Label({L"Импорт и поиск звуков используют эту папку.", L"Sounds are imported to and scanned from this folder."}, 29, 124, 492, 22, growWide);
        Add(L"BUTTON", {L"Локальное прослушивание", L"Local preview"}, BS_GROUPBOX, 16, 176, 518, 106, 0, growWide);
        Label({L"Выход Windows или отдельный вход Voicemeeter с A1", L"Windows output or a separate A1-only Voicemeeter input"}, 29, 203, 492, 20, growWide);
        previewOutput_ = Add(L"COMBOBOX", L"", CBS_DROPDOWNLIST | WS_VSCROLL | WS_TABSTOP,
                             29, 228, 492, 166, previewPicker, growWide);
        Add(L"BUTTON", {L"Поведение", L"Behavior"}, BS_GROUPBOX, 16, 295, 518, 226, 0, growWide);
        autoStart_ = Button({L"Запускать в трее при входе в Windows", L"Start in the tray when I sign in to Windows"}, 29, 320, 492, autoStart, BS_AUTOCHECKBOX, growWide);
        Label({L"Повторное нажатие на хоткей клипа", L"When a clip hotkey is pressed again"}, 29, 361, 492, 20, growWide);
        repeatPicker_ = Add(L"COMBOBOX", L"", CBS_DROPDOWNLIST | WS_TABSTOP,
                            29, 386, 492, 120, repeatAction, growWide);
        Label({L"Язык интерфейса", L"Interface language"}, 29, 432, 492, 20, growWide);
        languagePicker_ = Add(L"COMBOBOX", L"", CBS_DROPDOWNLIST | WS_TABSTOP,
                              29, 457, 492, 120, languagePicker, growWide);
        SetChoices(languagePicker_, {L"Русский", L"English"}, english_ ? 1 : 0);

        Add(L"BUTTON", {L"Новый профиль хоткеев", L"New hotkey profile"}, BS_GROUPBOX, 548, 57, 374, 106, 0, moveRight);
        profileName_ = Add(L"EDIT", L"", WS_BORDER | ES_AUTOHSCROLL | WS_TABSTOP,
                           562, 88, 224, 25, profileNameInput, moveRight);
        SendMessageW(profileName_, EM_SETLIMITTEXT, 48, 0);
        Button({L"Создать", L"Create"}, 795, 86, 113, newProfile, BS_PUSHBUTTON, moveRight);
        Label({L"Профиль выбирается в верхней панели.", L"Select a profile in the top bar."}, 562, 124, 346, 22, moveRight);

        Add(L"BUTTON", {L"Хоткей активного профиля", L"Active profile hotkey"}, BS_GROUPBOX, 548, 176, 374, 228, 0, moveRight);
        settingsClip_ = Add(L"STATIC", L"", SS_LEFT | SS_ENDELLIPSIS, 562, 199, 346, 22, 0, moveRight);
        Label({L"Назначить хоткей для", L"Assign a hotkey for"}, 562, 230, 346, 19, moveRight);
        hotkeyTarget_ = Add(L"COMBOBOX", L"", CBS_DROPDOWNLIST | WS_TABSTOP,
                           562, 253, 346, 130, hotkeyTarget, moveRight);
        Label({L"Нажмите сочетание в поле", L"Press a key combination in the field"}, 562, 285, 346, 20, moveRight);
        hotkeyEdit_ = Add(HOTKEY_CLASSW, L"", WS_BORDER | WS_TABSTOP, 562, 309, 346, 25, hotkeyEditor, moveRight);
        saveHotkey_ = Button({L"Назначить", L"Assign"}, 562, 347, 168, saveHotkey, BS_PUSHBUTTON, moveRight);
        clearHotkey_ = Button({L"Снять", L"Clear"}, 740, 347, 168, clearHotkey, BS_PUSHBUTTON, moveRight);
        Add(L"BUTTON", {L"Быстрый доступ из Voicemeeter Potato", L"Quick access from Voicemeeter Potato"}, BS_GROUPBOX, 548, 417, 374, 104, 0, moveRight);
        shortcutStatus_ = Label(L"", 562, 442, 346, 22, moveRight);
        mixerShortcut_ = Button(addMixerShortcut, 562, 472, 346,
                                mixerShortcut, BS_PUSHBUTTON, moveRight);
        pageControls_ = nullptr;
        SyncSettingsChoices(false);
        SyncFolderSetting();
        Layout();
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
            RefreshEdition();
            SyncMixerShortcut(true);
        } else if (GetFocus() && !IsWindowVisible(GetFocus())) {
            SetFocus(GetDlgItem(window_, settingsButton));
        }
        SetWindowTextW(GetDlgItem(window_, settingsButton), Text(settingsOpen_ ? Caption{L"К библиотеке", L"Back to library"} : settingsCaption));
        Visible(IsWindowVisible(window_) != FALSE);
        InvalidateRect(window_, nullptr, TRUE);
    }

    void ChangeAutoStart() {
        const bool enabled = Button_GetCheck(autoStart_) == BST_CHECKED;
        if (SetAutoStart(enabled)) {
            SetWindowTextW(status_, enabled ? Text({L"Автозапуск в трее включён.", L"Startup in the tray is enabled."}) : Text({L"Автозапуск выключен.", L"Startup is disabled."}));
        } else {
            Button_SetCheck(autoStart_, AutoStartEnabled() ? BST_CHECKED : BST_UNCHECKED);
            SetWindowTextW(status_, Text({L"Windows не сохранила настройку автозапуска.", L"Windows could not save the startup setting."}));
        }
    }

    void SyncHotkeyEditor() {
        const auto row = SelectedClip();
        const bool stopTarget = StopIsTarget();
        SetWindowTextW(settingsClip_, row < clips_.size() ? clips_[row].name.c_str() : Text(emptyHotkeySelection));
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
            SetWindowTextW(status_, Text({L"Этот хоткей занят или зарезервирован Windows.", L"This hotkey is in use or reserved by Windows."}));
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
            SetWindowTextW(status_, Text({L"Не удалось сохранить хоткей.", L"Could not save the hotkey."}));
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
        SetWindowTextW(status_, chord ? Text({L"Хоткей сохранён.", L"Hotkey saved."}) : Text({L"Хоткей снят.", L"Hotkey cleared."}));
    }

    void AddSounds() {
        if (importer_.joinable()) return;
        if (NeedsFolder()) ChangeFolder();
        if (NeedsFolder()) return;
        auto files = PickSoundFiles(window_, english_);
        if (!files) return;
        if (files->empty()) {
            SetWindowTextW(status_, Text({L"Не удалось получить выбранные аудиофайлы.", L"Could not open the selected audio files."}));
            return;
        }
        try {
            importer_ = std::jthread([this, files = std::move(*files), folder = folder_](std::stop_token stop) {
                try {
                    importResult_ = ImportSounds(files, folder, stop);
                } catch (...) {
                    importResult_ = {0, 0, static_cast<unsigned>(files.size())};
                }
                PostMessageW(window_, importMessage, 0, 0);
            });
        } catch (const std::system_error&) {
            SetWindowTextW(status_, Text({L"Не удалось запустить импорт звуков.", L"Could not start importing sounds."}));
            return;
        }
        EnableWindow(addButton_, FALSE);
        SetWindowTextW(status_, Text(importProgress));
    }

    void ChangeFavorite() {
        const auto row = SelectedClip();
        if (row >= clips_.size()) return;
        auto& clip = clips_[row];
        const bool favorite = Button_GetCheck(favorite_) == BST_CHECKED;
        if (!SaveClipSetting(clip.path, clip.extra, L"Favorite", favorite)) {
            Button_SetCheck(favorite_, clip.favorite ? BST_CHECKED : BST_UNCHECKED);
            SetWindowTextW(status_, Text({L"Не удалось сохранить избранное.", L"Could not save the favorite."}));
            return;
        }
        clip.favorite = favorite;
        if (Button_GetCheck(favoritesOnly_) == BST_CHECKED) PopulateList(row);
        else UpdateClipLabel(row);
        SetDefaultStatus();
    }

    void NormalizeMenu() {
        if (normalizer_.joinable()) {
            normalizer_.request_stop();
            SyncNormalizeButton();
            ShowNormalizationProgress();
            return;
        }
        if (clips_.empty()) return;
        constexpr UINT oneClip = 1, allClips = 2, undo = 3, firstCategory = 4;
        const auto row = SelectedClip();
        const auto menu = CreatePopupMenu();
        if (!menu) return;
        AppendMenuW(menu, MF_STRING | (row >= clips_.size() ? MF_GRAYED : 0), oneClip,
                    Text({L"Выбранный звук", L"Selected sound"}));
        const auto categoryNames = categories_;
        if (!categoryNames.empty()) {
            if (const auto submenu = CreatePopupMenu()) {
                for (size_t i = 0; i < categoryNames.size(); ++i) {
                    auto name = categoryNames[i];
                    for (size_t amp = 0; (amp = name.find(L'&', amp)) != std::wstring::npos; amp += 2) {
                        name.insert(amp, 1, L'&');
                    }
                    AppendMenuW(submenu, MF_STRING, firstCategory + i, name.c_str());
                }
                if (!AppendMenuW(menu, MF_POPUP, reinterpret_cast<UINT_PTR>(submenu),
                                 Text({L"По категории", L"By category"}))) DestroyMenu(submenu);
            }
        }
        AppendMenuW(menu, MF_STRING, allClips, Text({L"Вся библиотека", L"Entire library"}));
        if (!normalizationUndo_.empty()) {
            AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
            AppendMenuW(menu, MF_STRING, undo,
                        Text({L"Отменить последнее пакетное выравнивание", L"Undo last batch normalization"}));
        }
        RECT area{};
        GetWindowRect(normalize_, &area);
        const auto selected = static_cast<UINT>(TrackPopupMenu(menu, TPM_RETURNCMD | TPM_RIGHTALIGN,
                                                              area.right, area.bottom, 0, window_, nullptr));
        DestroyMenu(menu);
        if (selected == oneClip) {
            const auto clip = SelectedClip();
            if (clip < clips_.size()) StartNormalization(clip, {});
        } else if (selected == allClips) {
            StartNormalization(clips_.size(), {});
        } else if (selected == undo) {
            UndoNormalization();
        } else if (selected >= firstCategory && selected - firstCategory < categoryNames.size()) {
            StartNormalization(clips_.size(), categoryNames[selected - firstCategory]);
        }
    }

    void StartNormalization(size_t row, const std::wstring& category) {
        if (normalizer_.joinable()) return;
        normalizationBatch_ = row >= clips_.size();
        for (size_t i = 0; i < clips_.size(); ++i) {
            const auto& clip = clips_[i];
            if (row < clips_.size() && i != row) continue;
            if (!category.empty() && CompareCategories(clip.category, category) != CSTR_EQUAL) continue;
            normalizationTargets_.push_back({clip.path, clip.volume, clip.volumeRevision});
        }
        if (normalizationTargets_.empty()) return;
        normalizationDone_ = 0;
        try {
            normalizer_ = std::jthread([this](std::stop_token stop) {
                if (normalizationTargets_.size() > 1) SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
                size_t done = 0;
                auto lastUpdate = GetTickCount64();
                for (auto& target : normalizationTargets_) {
                    if (stop.stop_requested()) break;
                    try {
                        target.gain = NormalizedVolume(target.path, stop).value_or(UINT_MAX);
                    } catch (...) {
                        // A decoding or allocation failure applies only to this clip.
                    }
                    if (stop.stop_requested()) break;
                    ++done;
                    const auto now = GetTickCount64();
                    if (now - lastUpdate >= 500) {
                        PostMessageW(window_, normalizationProgressMessage, done, 0);
                        lastUpdate = now;
                    }
                }
                PostMessageW(window_, normalizationMessage, done, 0);
            });
        } catch (const std::system_error&) {
            normalizationTargets_.clear();
            SetWindowTextW(status_, Text({L"Не удалось запустить анализ WAV.", L"Could not start WAV analysis."}));
            return;
        }
        SyncNormalizeButton();
        ShowNormalizationProgress();
    }

    void SyncNormalizeButton() {
        const bool active = normalizer_.joinable();
        EnableWindow(normalize_, active ? !normalizer_.get_stop_token().stop_requested() : !clips_.empty());
        SetWindowTextW(normalize_, Text(active ? cancelNormalization : normalizeSound));
    }

    void ShowNormalizationProgress() {
        if (normalizer_.get_stop_token().stop_requested()) {
            SetWindowTextW(status_, Text({L"Отмена анализа…", L"Cancelling analysis…"}));
        } else if (normalizationTargets_.size() == 1) {
            SetWindowTextW(status_, Text(normalizationProgress));
        } else {
            const auto text = Text({L"Выравнивание звука · ", L"Normalizing audio · "}) +
                std::to_wstring(normalizationDone_) + L" / " + std::to_wstring(normalizationTargets_.size());
            SetWindowTextW(status_, text.c_str());
        }
    }

    void ChangeRepeat() {
        const bool stops = SendMessageW(repeatPicker_, CB_GETCURSEL, 0, 0) == 1;
        if (SaveSetting(settingsKey, L"StopOnRepeat", stops)) {
            repeat_ = stops ? RepeatMode::Stop : RepeatMode::Layer;
        } else {
            SendMessageW(repeatPicker_, CB_SETCURSEL, repeat_ == RepeatMode::Stop ? 1 : 0, 0);
            SetWindowTextW(status_, Text({L"Не удалось сохранить режим повторного нажатия.", L"Could not save the repeat action."}));
        }
    }

    void SetChoices(HWND combo, std::initializer_list<Caption> choices, int selected) {
        SendMessageW(combo, CB_RESETCONTENT, 0, 0);
        for (const auto choice : choices) {
            SendMessageW(combo, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(Text(choice)));
        }
        SendMessageW(combo, CB_SETCURSEL, selected, 0);
    }

    void SyncSettingsChoices(bool stopIsTarget) {
        SetChoices(repeatPicker_, {{L"Воспроизвести ещё одну копию", L"Play another copy"},
                                   {L"Остановить этот звук", L"Stop this sound"}},
                   repeat_ == RepeatMode::Stop ? 1 : 0);
        SetChoices(hotkeyTarget_, {{L"Выбранного звука", L"Selected sound"},
                                  {L"Остановки всех звуков", L"Stop all sounds"}}, stopIsTarget ? 1 : 0);
        SetCue(profileName_, {L"Название профиля", L"Profile name"});
    }

    void ChangeLanguage() {
        const auto selected = SendMessageW(languagePicker_, CB_GETCURSEL, 0, 0);
        if (selected == CB_ERR || selected == static_cast<int>(english_)) return;
        if (!SaveSetting(settingsKey, languageSetting, static_cast<DWORD>(selected))) {
            SendMessageW(languagePicker_, CB_SETCURSEL, english_ ? 1 : 0, 0);
            SetWindowTextW(status_, Text({L"Не удалось сохранить язык интерфейса.", L"Could not save the interface language."}));
            return;
        }
        english_ = selected == 1;
        for (const auto& placement : placements_) {
            if (placement.caption.en) SetWindowTextW(placement.window, Text(placement.caption));
        }
        SetWindowTextW(GetDlgItem(window_, settingsButton), Text({L"К библиотеке", L"Back to library"}));
        SetCue(search_, searchCue);
        const int count = ListView_GetSelectedCount(list_);
        SetCue(categoryEdit_, count > 1 ? Caption{L"Общая категория", L"Shared category"} : noCategory);
        SyncCategoryFilter();
        for (int i = 0; i < int(std::size(clipColumns)); ++i) {
            LVCOLUMNW column{};
            column.mask = LVCF_TEXT;
            column.pszText = const_cast<wchar_t*>(Text(clipColumns[i]));
            ListView_SetColumn(list_, i, &column);
        }
        for (size_t row = 0; row < visibleClips_.size(); ++row) {
            const auto& clip = clips_[visibleClips_[row]];
            if (clip.binding.chord && !clip.binding.id) SetCell(static_cast<int>(row), 1, SoundHotkey(clip));
        }
        if (SelectedClip() >= clips_.size()) {
            SyncSelectionCaption(SelectedClip(), count);
            SetWindowTextW(settingsClip_, Text(emptyHotkeySelection));
        }
        InvalidateRect(playButton_, nullptr, FALSE);
        SyncNormalizeButton();
        SyncProfiles();
        SyncSettingsChoices(StopIsTarget());
        SyncPreviewOutputs();
        SyncFolderSetting();
        SyncPlaying();
        SyncStopButton();
        SyncMixer();
        if (importer_.joinable()) SetWindowTextW(status_, Text(importProgress));
        else if (normalizer_.joinable()) ShowNormalizationProgress();
        else SetDefaultStatus();
    }

    void SyncFolderSetting() {
        if (folderPath_) SetWindowTextW(folderPath_, NeedsFolder() ? Text({L"Выберите папку", L"Choose a folder"}) : folder_.c_str());
    }

    void ChangeFolder() {
        if (importer_.joinable()) {
            SetWindowTextW(status_, Text({L"Смена папки доступна после завершения импорта.", L"You can change the library folder after the import finishes."}));
            return;
        }
        const bool first = NeedsFolder();
        const auto chosen = ChooseClipFolder(window_, first ? executableFolder_ : folder_, english_);
        if (!chosen) return;
        std::error_code error;
        if (!chosen->is_absolute() || !std::filesystem::is_directory(*chosen, error)) {
            SetWindowTextW(status_, Text({L"Не удалось открыть выбранную папку.", L"Could not open the selected folder."}));
            return;
        }
        if (!SaveTextSetting(L"LibraryFolder", chosen->native())) {
            SetWindowTextW(status_, Text({L"Не удалось сохранить папку.", L"Could not save the library folder."}));
            return;
        }
        player_.Stop();
        folder_ = *chosen;
        normalizationUndo_.clear();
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
            SetWindowTextW(status_, Text({L"Не удалось открыть папку. Проверьте путь библиотеки в настройках.", L"Could not open the folder. Check the library path in Settings."}));
        }
    }

    void SyncPreviewOutputs() {
        if (!previewOutput_) return;
        const auto saved = ReadTextSetting(L"PreviewOutput");
        SendMessageW(previewOutput_, CB_RESETCONTENT, 0, 0);
        SendMessageW(previewOutput_, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(Text({L"Выберите выход", L"Choose an output"})));
        size_t selected = 0;
        for (size_t i = 0; i < localOutputs_.size(); ++i) {
            const auto& output = localOutputs_[i];
            SendMessageW(previewOutput_, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(output.name.c_str()));
            if (output.id == saved) selected = i + 1;
        }
        for (size_t i = 0; i < outputs_.size(); ++i) {
            const auto& output = outputs_[i];
            const auto label = Text({L"Только A1 · ", L"A1 only · "}) + DisplayOutputName(output);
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
            SetWindowTextW(status_, Text({L"Не удалось сохранить выход предпрослушивания.", L"Could not save the preview output."}));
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
        if (localPlaying_) {
            player_.StopPreview();
            return;
        }
        const auto row = SelectedClip();
        if (row >= clips_.size()) return;
        const auto id = ReadTextSetting(L"PreviewOutput");
        const auto output = std::ranges::find(localOutputs_, id, &Output::id);
        if (output == localOutputs_.end()) {
            const auto viaMixer = std::ranges::find(outputs_, id, &Output::id);
            if (viaMixer == outputs_.end()) {
                if (!settingsOpen_) ToggleSettings();
                SetFocus(previewOutput_);
                SetWindowTextW(status_, Text({L"Выберите выход предпрослушивания в настройках.", L"Choose a preview output in Settings."}));
                return;
            }
            RefreshEdition();
            if (!HasPrivateA1Route(*viaMixer)) {
                SetWindowTextW(status_, Text({L"Для предпрослушивания выберите отдельный вход. Включите на нём только A1 и снимите Mute.", L"For preview, choose a separate input, enable only A1, and turn off Mute."}));
                return;
            }
        }
        const auto& clip = clips_[row];
        if (player_.Play(id, clip.path, clip.volume, RepeatMode::Layer, true)) {
            SetWindowTextW(status_, (Text({L"Предпрослушивание · ", L"Preview · "}) + clip.name).c_str());
        } else {
            SetWindowTextW(status_, Text({L"Не удалось запустить предпрослушивание.", L"Could not start preview."}));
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

    void SyncRouteSummary() {
        std::wstring route;
        for (size_t i = 0; i < std::size(buses); ++i) {
            if (Button_GetCheck(busControls_[i]) != BST_CHECKED) continue;
            if (!route.empty()) route += L" + ";
            route += buses[i].label;
        }
        if (SelectedStrip() < 0) route = Text({L"Ожидание подключения", L"Waiting for connection"});
        else if (Button_GetCheck(muted_) == BST_CHECKED) route = Text({L"Маршрут приглушён", L"Routing muted"});
        else if (route.empty()) route = Text({L"Выберите одну или несколько шин", L"Choose one or more buses"});
        else route = Text({L"Подача · ", L"Sending to · "}) + route;
        if (route == routeSummary_) return;
        routeSummary_ = std::move(route);
        SetWindowTextW(routeStatus_, routeSummary_.c_str());
    }

    void SetMixerValue(HWND control, const char* suffix, long requiredEdition = 1) {
        const auto* before = SelectedOutput();
        const auto value = Button_GetCheck(control) == BST_CHECKED ? 1.0f : 0.0f;
        RefreshEdition();
        const auto strip = SelectedStrip();
        if (before != SelectedOutput() || strip < 0 || edition_ < requiredEdition ||
            !remote_.Write(Parameter(strip, suffix).c_str(), value)) {
            SyncMixer();
            SetWindowTextW(status_, Text({L"Voicemeeter не принял команду.", L"Voicemeeter did not accept the command."}));
        } else {
            SyncRouteSummary();
        }
    }

    void UpdatePlayButton() {
        EnableWindow(playButton_, SelectedStrip() >= 0 && SelectedClip() < clips_.size());
    }

    void SyncMixerShortcut(bool refreshRegistration = false, bool retry = false) {
        if (!mixerShortcut_ && !mixerShortcutEnabled_ && !mixerShortcutRegistered_) return;
        const bool available = edition_ == 3 && remote_.SupportsMixerButton();
        if (!available) {
            mixerShortcutRegistered_ = false;
            shortcutConfirmed_ = false;
        } else if ((mixerShortcutEnabled_ != mixerShortcutRegistered_ ||
                    (refreshRegistration && mixerShortcutEnabled_)) &&
                   !FindWindowW(legacyShortcutWindowClass, nullptr)) {
            if (remote_.SetMixerButton(mixerShortcutEnabled_, window_, trayOpen)) {
                // The mixer can accept the button before its main window has finished starting.
                shortcutConfirmed_ = mixerShortcutEnabled_ && (shortcutConfirmed_ || (retry && mixerShortcutRegistered_));
                mixerShortcutRegistered_ = mixerShortcutEnabled_;
            } else if (mixerShortcutEnabled_) {
                mixerShortcutRegistered_ = false;
                shortcutConfirmed_ = false;
            }
        }
        const bool pending = mixerShortcutEnabled_ && remote_.Available() && !shortcutConfirmed_;
        if (pending != shortcutRetrying_) {
            if (pending) shortcutRetrying_ = SetTimer(window_, shortcutTimer, 3000, nullptr) != 0;
            else {
                KillTimer(window_, shortcutTimer);
                shortcutRetrying_ = false;
            }
        }
        if (!mixerShortcut_) return;
        EnableWindow(mixerShortcut_, available || mixerShortcutEnabled_);
        SetWindowTextW(mixerShortcut_, !mixerShortcutEnabled_ ? Text(addMixerShortcut)
            : mixerShortcutRegistered_ ? Text({L"Убрать кнопку Soundpad из Voicemeeter", L"Remove Soundpad button from Voicemeeter"}) : Text({L"Отменить добавление кнопки", L"Cancel button setup"}));
        SetWindowTextW(shortcutStatus_, mixerShortcutRegistered_ ? Text({L"Кнопка доступна, пока Soundpad запущен", L"Button available while Soundpad is running"}) :
            mixerShortcutEnabled_ ? Text({L"Ожидается подключение к Potato", L"Waiting for Voicemeeter Potato"}) :
            available ? Text({L"Кнопка выключена", L"Button disabled"}) : Text({L"Доступно в Voicemeeter Potato 3.1.2.9+", L"Available in Voicemeeter Potato 3.1.2.9+"}));
    }

    void ToggleMixerShortcut() {
        RefreshEdition();
        const bool enabled = !mixerShortcutEnabled_;
        if (enabled && (edition_ != 3 || !remote_.SupportsMixerButton())) return;
        if (enabled &&
            MessageBoxW(window_, Text({L"Занять второй слот над FX в Voicemeeter Potato? "
                                       L"Кнопка открывает Soundpad, пока панель запущена или свёрнута в трей.",
                                       L"Use the second slot above FX in Voicemeeter Potato? "
                                       L"The button opens Soundpad while it is running, including in the tray."}),
                        L"VM Soundpad", MB_YESNO | MB_ICONQUESTION) != IDYES) return;
        if (!SaveSetting(settingsKey, L"MixerShortcutEnabled", enabled)) {
            SetWindowTextW(status_, Text({L"Не удалось сохранить настройку кнопки Voicemeeter.", L"Could not save the Voicemeeter button setting."}));
            return;
        }
        mixerShortcutEnabled_ = enabled;
        SyncMixerShortcut();
        SetWindowTextW(status_, mixerShortcutRegistered_ != enabled ? Text({L"Настройка сохранена. Проверьте подключение к Voicemeeter.", L"Setting saved. Check the Voicemeeter connection."})
            : enabled ? Text({L"Кнопка Voicemeeter открывает запущенный Soundpad.", L"The Voicemeeter button opens Soundpad while it is running."})
                      : Text({L"Кнопка Soundpad в Voicemeeter отключена.", L"Soundpad button disabled in Voicemeeter."}));
    }

    void SetDefaultStatus() {
        if (normalizer_.joinable()) {
            ShowNormalizationProgress();
            return;
        }
        const auto* output = SelectedOutput();
        if (NeedsFolder()) SetWindowTextW(status_, Text({L"Для начала выберите папку библиотеки в настройках.", L"Choose a library folder in Settings to get started."}));
        else if (folderScanFailed_) SetWindowTextW(status_, Text({L"Не удалось прочитать папку звуков. Проверьте путь в настройках.", L"Could not read the library folder. Check the path in Settings."}));
        else if (clips_.empty()) SetWindowTextW(status_, Text({L"Нажмите «Добавить звуки…», чтобы заполнить список.", L"Select “Add sounds…” to fill the library."}));
        else if (visibleClips_.empty()) SetWindowTextW(status_, Text({L"Нет звуков по этому фильтру.", L"No sounds match this filter."}));
        else if (!output) SetWindowTextW(status_, Text({L"В Windows нет доступного входа Voicemeeter.", L"No Voicemeeter input is available in Windows."}));
        else if (output->input == 0) SetWindowTextW(status_, Text({L"Основной вход может быть общим с системным звуком.", L"The main input may also carry Windows audio."}));
        else if (stopBinding_.chord && !stopBinding_.id)
            SetWindowTextW(status_, Text({L"Хоткей остановки занят. Остановка доступна кнопкой «Стоп».", L"The stop hotkey is in use. You can use the “Stop all” button."}));
        else {
            const auto count = std::to_wstring(visibleClips_.size()) + Text({L" из ", L" of "}) + std::to_wstring(clips_.size());
            SetWindowTextW(status_, (Text({L"Звуков в списке: ", L"Sounds listed: "}) + count).c_str());
        }
    }

    void Play(size_t index) {
        if (index >= clips_.size()) return;
        RefreshEdition();
        const auto* output = SelectedOutput();
        if (!output || SelectedStrip() < 0) {
            SyncMixer();
            SetWindowTextW(status_, Text({L"Для воспроизведения нужен запущенный Voicemeeter и доступный вход.", L"Start Voicemeeter and choose an available input to play sounds."}));
            if (!IsWindowVisible(window_)) Show();
            return;
        }
        if (!player_.Play(output->id, clips_[index].path, clips_[index].volume, repeat_)) {
            SetWindowTextW(status_, Text({L"Запрос воспроизведения не удалось добавить.", L"Could not queue the sound for playback."}));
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
    bool mixerShortcutRegistered_ = false;
    bool shortcutRetrying_ = false;
    bool shortcutConfirmed_ = false;
    bool settingsOpen_ = false;
    bool english_ = false;
    bool folderScanFailed_ = false;
    bool mixerPolling_ = false;
    bool regularPlaying_ = false;
    bool localPlaying_ = false;
    bool startingRename_ = false;
    bool updatingList_ = false;
    bool selectionSyncPending_ = false;
    size_t categoryRow_ = SIZE_MAX;
    std::filesystem::path renamedPath_;
    RepeatMode repeat_ = RepeatMode::Layer;
    std::jthread normalizer_;
    std::jthread importer_;
    ImportResult importResult_{};
    std::vector<NormalizationTarget> normalizationTargets_;
    std::vector<NormalizationUndo> normalizationUndo_;
    bool normalizationBatch_ = false;
    size_t normalizationDone_ = 0;
    std::vector<Output> outputs_;
    std::vector<Output> localOutputs_;
    std::vector<Sound> clips_;
    std::vector<size_t> visibleClips_;
    std::vector<std::wstring> categories_;
    std::wstring categoryFilter_;
    std::vector<HWND> settingsControls_;
    std::vector<HWND> libraryControls_;
    std::vector<HWND>* pageControls_ = nullptr;
    std::vector<Placement> placements_;
    std::vector<std::wstring> profiles_;
    std::wstring activeProfile_;
    std::wstring routeSummary_;
    HFONT uiFont_ = nullptr;
    HFONT titleFont_ = nullptr;
    HWND output_ = nullptr;
    HWND list_ = nullptr;
    HWND search_ = nullptr;
    HWND categoryFilterPicker_ = nullptr;
    HWND categoryInput_ = nullptr;
    HWND categoryEdit_ = nullptr;
    HWND saveCategory_ = nullptr;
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
    HWND volumeValue_ = nullptr;
    HWND resetButton_ = nullptr;
    HWND nowPlaying_ = nullptr;
    HWND nowPreview_ = nullptr;
    std::array<HWND, 2> positionLabels_{};
    std::array<std::optional<uint64_t>, 2> shownPositions_{};
    HWND autoStart_ = nullptr;
    HWND hotkeyTarget_ = nullptr;
    HWND hotkeyEdit_ = nullptr;
    HWND saveHotkey_ = nullptr;
    HWND clearHotkey_ = nullptr;
    HWND repeatPicker_ = nullptr;
    HWND languagePicker_ = nullptr;
    HWND folderPath_ = nullptr;
    HWND previewOutput_ = nullptr;
    HWND previewButton_ = nullptr;
    HWND editHotkey_ = nullptr;
    HWND selectionLabel_ = nullptr;
    HWND settingsClip_ = nullptr;
    HWND profilesPicker_ = nullptr;
    HWND profileName_ = nullptr;
    HWND mixerStatus_ = nullptr;
    HWND routeStatus_ = nullptr;
    HWND shortcutStatus_ = nullptr;
    HWND status_ = nullptr;
};

LRESULT CALLBACK WindowProc(HWND window, UINT message, WPARAM wparam, LPARAM lparam) {
    if (message == WM_GETMINMAXINFO) {
        RECT rect{0, 0, minWindowWidth, minWindowHeight};
        AdjustWindowRectEx(&rect, static_cast<DWORD>(GetWindowLongPtrW(window, GWL_STYLE)), FALSE,
                           static_cast<DWORD>(GetWindowLongPtrW(window, GWL_EXSTYLE)));
        auto* limits = reinterpret_cast<MINMAXINFO*>(lparam);
        limits->ptMinTrackSize = {rect.right - rect.left, rect.bottom - rect.top};
        return 0;
    }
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
            case WM_NOTIFY: return app->ListNotification(*reinterpret_cast<NMHDR*>(lparam));
            case WM_CONTEXTMENU: app->ListMenu(reinterpret_cast<HWND>(wparam), lparam); return 0;
            case WM_DRAWITEM: if (app->DrawButton(*reinterpret_cast<const DRAWITEMSTRUCT*>(lparam))) return TRUE; break;
            case WM_TIMER: app->Timer(wparam); return 0;
            case WM_SYSCOLORCHANGE:
            case WM_SETTINGCHANGE: app->RefreshCategoryColors(); break;
            case WM_CTLCOLORSTATIC:
                if (const auto brush = app->StatusBrush(reinterpret_cast<HWND>(lparam), reinterpret_cast<HDC>(wparam)))
                    return reinterpret_cast<LRESULT>(brush);
                break;
            case WM_SHOWWINDOW: app->Visible(wparam != 0); break;
            case WM_SIZE:
                if (wparam != SIZE_MINIMIZED) app->Layout();
                app->Visible(wparam != SIZE_MINIMIZED && IsWindowVisible(window));
                break;
            case WM_EXITSIZEMOVE: app->SaveWindowSize(); break;
            case WM_CLOSE: app->Hide(); return 0;
            case WM_SYSCOMMAND:
                if ((wparam & 0xfff0) == SC_MINIMIZE) {
                    app->Hide();
                    return 0;
                }
                break;
            case trayMessage: app->TrayAction(lparam); return 0;
            case audioErrorMessage: app->AudioError(static_cast<unsigned>(wparam), lparam != 0); return 0;
            case playbackChangedMessage: app->SyncPlaying(); return 0;
            case playbackProgressMessage: app->SyncPositions(); return 0;
            case normalizationMessage: app->FinishNormalization(wparam); return 0;
            case normalizationProgressMessage: app->NormalizationProgress(wparam); return 0;
            case selectionChangedMessage: app->SelectionChanged(); return 0;
            case firstRunMessage: app->FirstRun(); return 0;
            case importMessage: app->FinishImport(); return 0;
            case refreshRenamedMessage: app->RefreshRenamed(); return 0;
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
    RemoveLegacyShortcutStartup();
    if (const auto helper = FindWindowW(legacyShortcutWindowClass, nullptr)) {
        SendMessageTimeoutW(helper, WM_CLOSE, 0, 0, SMTO_ABORTIFHUNG, 500, nullptr);
    }
    if (std::wcscmp(commandLine, retiredShortcutArgument) == 0) return 0;
    const bool startHidden = std::wcscmp(commandLine, L"--tray") == 0;
    if (const auto running = FindWindowW(soundpadWindowClass, nullptr)) {
        if (!startHidden) PostMessageW(running, WM_COMMAND, trayOpen, 0);
        return 0;
    }
    if (FAILED(CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED))) return 1;
    const INITCOMMONCONTROLSEX controls{sizeof(controls), ICC_BAR_CLASSES | ICC_HOTKEY_CLASS | ICC_LISTVIEW_CLASSES};
    InitCommonControlsEx(&controls);
    WNDCLASSW wc{};
    wc.lpfnWndProc = WindowProc;
    wc.hInstance = instance;
    wc.hIcon = LoadIconW(nullptr, IDI_APPLICATION);
    wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    wc.hbrBackground = GetSysColorBrush(COLOR_BTNFACE);
    wc.lpszClassName = soundpadWindowClass;
    RegisterClassW(&wc);
    constexpr DWORD style = WS_OVERLAPPEDWINDOW;
    constexpr DWORD extendedStyle = WS_EX_CONTROLPARENT;
    RECT area{};
    SystemParametersInfoW(SPI_GETWORKAREA, 0, &area, 0);
    const auto width = std::clamp<DWORD>(ReadSetting(settingsKey, L"WindowWidth").value_or(windowWidth),
                                        minWindowWidth, std::max<DWORD>(minWindowWidth, area.right - area.left - 20));
    const auto height = std::clamp<DWORD>(ReadSetting(settingsKey, L"WindowHeight").value_or(windowHeight),
                                         minWindowHeight, std::max<DWORD>(minWindowHeight, area.bottom - area.top - 45));
    RECT rect{0, 0, static_cast<LONG>(width), static_cast<LONG>(height)};
    AdjustWindowRectEx(&rect, style, FALSE, extendedStyle);
    const auto window = CreateWindowExW(extendedStyle, soundpadWindowClass, L"VM Soundpad", style,
                                        CW_USEDEFAULT, CW_USEDEFAULT, rect.right - rect.left,
                                        rect.bottom - rect.top, nullptr, nullptr, instance, nullptr);
    if (window) {
        auto* app = reinterpret_cast<App*>(GetWindowLongPtrW(window, GWLP_USERDATA));
        if (app->NeedsFolder()) {
            ShowWindow(window, SW_SHOWNORMAL);
            PostMessageW(window, firstRunMessage, 0, 0);
        } else if (!startHidden || !app->HasTray()) {
            ShowWindow(window, showCommand);
        }
        MSG message{};
        while (GetMessageW(&message, nullptr, 0, 0) > 0) {
            auto* running = reinterpret_cast<App*>(GetWindowLongPtrW(window, GWLP_USERDATA));
            if (!(running && running->HandleKey(message)) && !IsDialogMessageW(window, &message)) {
                TranslateMessage(&message);
                DispatchMessageW(&message);
            }
        }
    }
    CoUninitialize();
    return window ? 0 : 1;
}
