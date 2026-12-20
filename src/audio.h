#pragma once

#include <windows.h>

#include <array>
#include <atomic>
#include <cstdint>
#include <deque>
#include <filesystem>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <stop_token>
#include <thread>
#include <vector>

struct Output {
    std::wstring id;
    std::wstring name;
    unsigned input; // VAIO = 0, AUX = 1, VAIO3 = 2
};

std::vector<Output> VoicemeeterOutputs(std::vector<Output>* localOutputs);

inline constexpr UINT audioErrorMessage = WM_APP + 1;
inline constexpr UINT playbackChangedMessage = WM_APP + 8;
inline constexpr UINT playbackProgressMessage = WM_APP + 10;
inline constexpr unsigned maxClipVolume = 400;
using ClipVolume = std::shared_ptr<std::atomic<unsigned>>;

uint64_t WavDuration(const std::filesystem::path& path);
std::optional<unsigned> NormalizedVolume(const std::filesystem::path& path, std::stop_token stop = {});

enum class RepeatMode { Layer, Stop };

struct Playing {
    ClipVolume volume;
    std::filesystem::path path;
    size_t count = 0;
    uint64_t elapsed = 0;
};

class Player {
public:
    explicit Player(HWND window);
    ~Player();
    bool Play(const std::wstring& device, const std::filesystem::path& path, ClipVolume volume,
              RepeatMode repeat, bool preview = false);
    void Stop();
    void StopPreview();
    Playing State(bool preview);
    std::array<std::optional<uint64_t>, 2> Positions();
    void ShowPositions(bool visible);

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
    bool stopPreview_ = false;
    std::array<Playing, 2> playing_{};
    std::atomic<bool> showPositions_{false};
    std::deque<Request> requests_;
    std::thread thread_;
};
