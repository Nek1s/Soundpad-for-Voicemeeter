#pragma once

#include <windows.h>

class Remote {
public:
    Remote();
    ~Remote();

    Remote(const Remote&) = delete;
    Remote& operator=(const Remote&) = delete;

    bool Available() const { return loggedIn_; }
    long Edition() const;
    bool Read(const char* name, float& value) const;
    bool Write(const char* name, float value) const;
    bool SupportsMixerButton() const;
    bool SetMixerButton(bool enabled, HWND window, long command) const;

private:
    using Command = long(__stdcall*)();
    using GetType = long(__stdcall*)(long*);
    using GetFloat = long(__stdcall*)(const char*, float*);
    using SetFloat = long(__stdcall*)(const char*, float);
    using CustomButton = long(__stdcall*)(long, long, long, wchar_t*, HWND, long);

    HMODULE library_ = nullptr;
    bool loggedIn_ = false;
    Command logout_ = nullptr;
    Command dirty_ = nullptr;
    GetType type_ = nullptr;
    GetType version_ = nullptr;
    GetFloat get_ = nullptr;
    SetFloat set_ = nullptr;
    CustomButton button_ = nullptr;
};
