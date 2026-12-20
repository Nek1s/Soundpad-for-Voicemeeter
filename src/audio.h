#pragma once

#include <windows.h>

#include <atomic>
#include <deque>
#include <filesystem>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <vector>

struct Output {
    std::wstring id;
    std::wstring name;
    unsigned input; // VAIO = 0, AUX = 1, VAIO3 = 2
};

std::vector<Output> VoicemeeterOutputs(std::vector<Output>* localOutputs);

inline constexpr UINT audioErrorMessage = WM_APP + 1;
inline constexpr unsigned maxClipFileSize = 12 * 1024 * 1024;
inline constexpr unsigned maxClipSeconds = 30;
inline constexpr unsigned maxClipVolume = 400;
using ClipVolume = std::shared_ptr<std::atomic<unsigned>>;

std::optional<unsigned> NormalizedVolume(const std::filesystem::path& path);

enum class RepeatMode { Layer, Stop };

class Player {
public:
    explicit Player(HWND window);
    ~Player();
    bool Play(const std::wstring& device, const std::filesystem::path& path, ClipVolume volume,
              RepeatMode repeat, bool preview = false);
    void Stop();

private:
    struct Request {
        std::wstring device;
        std::filesystem::path path;
        ClipVolume volume;
        RepeatMode repeat;
        bool preview;
    };

    void Run();
    void Report(unsigned error, bool preview = false);

    HWND window_;
    HANDLE command_;
    HANDLE ready_;
    HANDLE previewReady_;
    std::mutex mutex_;
    bool quit_ = false;
    bool stop_ = false;
    std::deque<Request> requests_;
    std::thread thread_;
};
