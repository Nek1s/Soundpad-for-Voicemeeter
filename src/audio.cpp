#include "audio.h"

#include <audioclient.h>
#include <mmdeviceapi.h>
#include <propidl.h>
#include <wrl/client.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <fstream>
#include <memory>
#include <utility>

using Microsoft::WRL::ComPtr;

namespace {
constexpr unsigned sampleRate = 48000;
constexpr size_t maxVoices = 8;
constexpr PROPERTYKEY friendlyName = {
    {0xa45c254e, 0xdf1c, 0x4efd, {0x80, 0x20, 0x67, 0xd1, 0x46, 0xa8, 0x50, 0xe0}}, 14};
constexpr PROPERTYKEY deviceDescription = {
    {0xa45c254e, 0xdf1c, 0x4efd, {0x80, 0x20, 0x67, 0xd1, 0x46, 0xa8, 0x50, 0xe0}}, 2};
constexpr PROPERTYKEY interfaceName = {
    {0x026e516e, 0xb814, 0x414b, {0x83, 0xcd, 0x85, 0x6d, 0x6f, 0xef, 0x48, 0x22}}, 2};
constexpr PROPERTYKEY formFactor = {
    {0x1da5d803, 0xd492, 0x4edd, {0x8c, 0x23, 0xe0, 0xc0, 0xff, 0xee, 0x7f, 0x0e}}, 0};

std::wstring Property(IPropertyStore& store, const PROPERTYKEY& key) {
    PROPVARIANT value{};
    std::wstring result;
    if (SUCCEEDED(store.GetValue(key, &value)) && value.vt == VT_LPWSTR && value.pwszVal) {
        result = value.pwszVal;
    }
    PropVariantClear(&value);
    return result;
}

bool IsLocalOutput(IPropertyStore& store, const std::wstring& name, const std::wstring& description,
                   const std::wstring& hardware) {
    for (const auto* value : {&name, &description, &hardware}) {
        for (const auto* virtualDevice : {L"Voicemeeter", L"VB-Audio", L"Virtual", L"CABLE Input", L"Loopback"}) {
            if (!value->empty() && FindStringOrdinal(FIND_FROMSTART, value->c_str(), -1,
                                                    virtualDevice, -1, TRUE) >= 0) return false;
        }
    }
    PROPVARIANT value{};
    const bool local = SUCCEEDED(store.GetValue(formFactor, &value)) && value.vt == VT_UI4 &&
        (value.uintVal == Headphones || value.uintVal == Headset || value.uintVal == Speakers);
    PropVariantClear(&value);
    return local;
}

struct Clip {
    unsigned channels;
    std::vector<int16_t> samples;

    size_t Frames() const { return samples.size() / channels; }
};

unsigned Read16(const char* bytes) {
    return static_cast<unsigned char>(bytes[0]) |
           static_cast<unsigned>(static_cast<unsigned char>(bytes[1])) << 8;
}

unsigned Read32(const char* bytes) {
    return Read16(bytes) | Read16(bytes + 2) << 16;
}

std::shared_ptr<const Clip> ReadWav(const std::filesystem::path& path) {
    std::ifstream file(path, std::ios::binary | std::ios::ate);
    const auto size = file.tellg();
    if (size < 12 || size > std::streamoff(maxClipFileSize)) return {};

    std::vector<char> bytes(static_cast<size_t>(size));
    file.seekg(0);
    if (!file.read(bytes.data(), size) || std::memcmp(bytes.data(), "RIFF", 4) ||
        std::memcmp(bytes.data() + 8, "WAVE", 4)) return {};

    const size_t end = size_t(Read32(bytes.data() + 4)) + 8;
    if (end < 12 || end > bytes.size()) return {};

    const char* format = nullptr;
    const char* data = nullptr;
    size_t dataSize = 0;
    for (size_t offset = 12; end - offset >= 8;) {
        const char* header = bytes.data() + offset;
        const size_t length = Read32(header + 4);
        const size_t padded = length + (length & 1);
        if (padded > end - offset - 8) return {};
        if (!format && std::memcmp(header, "fmt ", 4) == 0 && length >= 16) {
            format = header + 8;
        }
        if (!data && std::memcmp(header, "data", 4) == 0) {
            data = header + 8;
            dataSize = length;
        }
        offset += 8 + padded;
    }

    if (!format || !data || Read16(format) != WAVE_FORMAT_PCM || Read16(format + 14) != 16) return {};
    const unsigned channels = Read16(format + 2);
    const unsigned rate = Read32(format + 4);
    if ((channels != 1 && channels != 2) || rate < 8000 || rate > 96000) return {};
    const unsigned stride = channels * 2;
    if (Read16(format + 12) != stride || dataSize % stride != 0) return {};
    const size_t frames = dataSize / stride;
    if (frames == 0 || frames > rate * maxClipSeconds) return {};

    const size_t outputFrames = (uint64_t(frames) * sampleRate + rate - 1) / rate;
    auto clip = std::make_shared<Clip>(Clip{channels, std::vector<int16_t>(outputFrames * channels)});
    for (size_t i = 0; i < outputFrames; ++i) {
        const uint64_t position = uint64_t(i) * rate;
        const size_t frame = position / sampleRate;
        const size_t next = std::min(frame + 1, frames - 1);
        const float fraction = float(position % sampleRate) / sampleRate;
        for (unsigned c = 0; c < channels; ++c) {
            const unsigned offset = c * 2;
            const auto first = static_cast<int16_t>(Read16(data + frame * stride + offset));
            const auto last = static_cast<int16_t>(Read16(data + next * stride + offset));
            clip->samples[i * channels + c] = static_cast<int16_t>(first + (last - first) * fraction);
        }
    }
    return clip;
}

struct Voice {
    std::shared_ptr<const Clip> clip;
    ClipVolume volume;
    std::filesystem::path path;
    size_t frame = 0;

    size_t Remaining() const { return clip->Frames() - frame; }
};

struct CachedClip {
    std::filesystem::path path;
    std::filesystem::file_time_type modified;
    std::shared_ptr<const Clip> clip;
};

class Stream {
public:
    ~Stream() { Close(); }

    HRESULT Open(const std::wstring& id, HANDLE event) {
        ComPtr<IMMDeviceEnumerator> enumerator;
        ComPtr<IMMDevice> device;
        auto hr = CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_INPROC_SERVER,
                                   IID_PPV_ARGS(&enumerator));
        if (SUCCEEDED(hr)) hr = enumerator->GetDevice(id.c_str(), &device);
        if (SUCCEEDED(hr)) hr = device->Activate(__uuidof(IAudioClient), CLSCTX_INPROC_SERVER,
                                              nullptr, reinterpret_cast<void**>(client.GetAddressOf()));
        if (FAILED(hr)) return hr;

        WAVEFORMATEX format{WAVE_FORMAT_IEEE_FLOAT, 2, sampleRate, sampleRate * 8, 8, 32, 0};
        hr = client->Initialize(AUDCLNT_SHAREMODE_SHARED,
                                AUDCLNT_STREAMFLAGS_EVENTCALLBACK |
                                AUDCLNT_STREAMFLAGS_AUTOCONVERTPCM |
                                AUDCLNT_STREAMFLAGS_SRC_DEFAULT_QUALITY,
                                0, 0, &format, nullptr);
        if (SUCCEEDED(hr)) hr = client->SetEventHandle(event);
        UINT32 capacity = 0;
        if (SUCCEEDED(hr)) hr = client->GetBufferSize(&capacity);
        if (SUCCEEDED(hr)) hr = client->GetService(IID_PPV_ARGS(&render));
        if (SUCCEEDED(hr)) {
            REFERENCE_TIME period = 100000; // 10 ms in 100 ns units
            client->GetDevicePeriod(&period, nullptr);
            const auto periodFrames = static_cast<UINT32>((uint64_t(period) * sampleRate + 9999999) / 10000000);
            // Keep enough audio for several engine periods without queuing the whole clip.
            targetPadding = std::min(capacity, std::max(sampleRate * 30 / 1000, periodFrames * 3));
        }
        return hr;
    }

    HRESULT Fill(std::vector<Voice>& voices) {
        UINT32 padding = 0;
        auto hr = client->GetCurrentPadding(&padding);
        if (FAILED(hr)) return hr;
        if (voices.empty()) {
            if (!padding) Close();
            return S_OK;
        }

        size_t remaining = 0;
        for (const auto& voice : voices) {
            remaining = std::max(remaining, voice.Remaining());
        }
        if (padding >= targetPadding) return S_OK;
        const auto frames = static_cast<UINT32>(std::min<size_t>(remaining, targetPadding - padding));
        if (frames == 0) return S_OK;

        BYTE* buffer = nullptr;
        hr = render->GetBuffer(frames, &buffer);
        if (FAILED(hr)) return hr;

        auto* output = reinterpret_cast<float*>(buffer);
        const size_t samples = size_t(frames) * 2;
        std::fill_n(output, samples, 0.0f);
        for (auto& voice : voices) {
            const size_t count = std::min<size_t>(frames, voice.Remaining());
            const unsigned channels = voice.clip->channels;
            const auto* input = voice.clip->samples.data() + voice.frame * channels;
            const float scale = voice.volume->load(std::memory_order_relaxed) / (100.0f * 32768.0f);
            for (size_t i = 0; i < count; ++i, input += channels) {
                output[i * 2] += input[0] * scale;
                output[i * 2 + 1] += input[channels - 1] * scale;
            }
            voice.frame += count;
        }
        for (size_t i = 0; i < samples; ++i) output[i] = std::clamp(output[i], -1.0f, 1.0f);
        std::erase_if(voices, [](const auto& voice) { return voice.Remaining() == 0; });
        return render->ReleaseBuffer(frames, 0);
    }

    void Close() {
        if (client && started) client->Stop();
        started = false;
        render.Reset();
        client.Reset();
    }

    ComPtr<IAudioClient> client;
    bool started = false;

private:
    ComPtr<IAudioRenderClient> render;
    UINT32 targetPadding = 0;
};
}

std::optional<unsigned> NormalizedVolume(const std::filesystem::path& path) {
    const auto clip = ReadWav(path);
    if (!clip) return std::nullopt;

    constexpr double targetRms = 0.1;       // -20 dBFS
    constexpr double peakCeiling = 0.89125; // -1 dBFS
    constexpr double silence = 0.0031623;  // -50 dBFS
    const size_t blockSamples = sampleRate / 50 * clip->channels;
    double activeEnergy = 0;
    size_t activeSamples = 0;
    double peak = 0;
    for (size_t start = 0; start < clip->samples.size(); start += blockSamples) {
        const size_t count = std::min(blockSamples, clip->samples.size() - start);
        double energy = 0;
        for (size_t i = start; i < start + count; ++i) {
            const double value = clip->samples[i] / 32768.0;
            energy += value * value;
            peak = std::max(peak, std::abs(value));
        }
        if (energy / count >= silence * silence) {
            activeEnergy += energy;
            activeSamples += count;
        }
    }
    if (!activeSamples) return 0;
    const double rms = std::sqrt(activeEnergy / activeSamples);
    const double gain = std::min(targetRms / rms, peakCeiling / peak);
    return static_cast<unsigned>(std::clamp(std::lround(gain * 100), 1L, long(maxClipVolume)));
}

std::vector<Output> VoicemeeterOutputs(std::vector<Output>* localOutputs) {
    ComPtr<IMMDeviceEnumerator> enumerator;
    ComPtr<IMMDeviceCollection> devices;
    std::vector<Output> outputs;
    if (localOutputs) localOutputs->clear();
    if (FAILED(CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_INPROC_SERVER,
                                IID_PPV_ARGS(&enumerator))) ||
        FAILED(enumerator->EnumAudioEndpoints(eRender, DEVICE_STATE_ACTIVE, &devices))) return outputs;

    UINT count = 0;
    devices->GetCount(&count);
    for (UINT i = 0; i < count; ++i) {
        ComPtr<IMMDevice> device;
        ComPtr<IPropertyStore> store;
        if (FAILED(devices->Item(i, &device)) || FAILED(device->OpenPropertyStore(STGM_READ, &store))) {
            continue;
        }
        // The device description preserves the driver name when Windows renames the endpoint.
        const auto description = Property(*store.Get(), deviceDescription);
        const auto hardware = Property(*store.Get(), interfaceName);
        auto name = Property(*store.Get(), friendlyName);
        unsigned input = 0;
        bool virtualInput = true;
        if (description == L"Voicemeeter AUX Input" || hardware == L"VB-Audio Voicemeeter AUX VAIO") {
            input = 1;
        } else if (description == L"Voicemeeter VAIO3 Input" ||
                   hardware == L"VB-Audio Voicemeeter VAIO3") {
            input = 2;
        } else if (description != L"Voicemeeter Input" &&
                   hardware != L"VB-Audio Voicemeeter VAIO") {
            virtualInput = false;
        }
        if (!virtualInput && (!localOutputs || !IsLocalOutput(*store.Get(), name, description, hardware))) continue;
        LPWSTR id = nullptr;
        if (SUCCEEDED(device->GetId(&id))) {
            (virtualInput ? outputs : *localOutputs).push_back({id, name.empty() ? description : std::move(name), input});
            CoTaskMemFree(id);
        }
    }
    std::ranges::sort(outputs, {}, &Output::input);
    return outputs;
}

Player::Player(HWND window)
    : window_(window), command_(CreateEventW(nullptr, FALSE, FALSE, nullptr)),
      ready_(CreateEventW(nullptr, FALSE, FALSE, nullptr)),
      previewReady_(CreateEventW(nullptr, FALSE, FALSE, nullptr)) {}

Player::~Player() {
    if (thread_.joinable()) {
        {
            std::lock_guard lock(mutex_);
            quit_ = true;
        }
        SetEvent(command_);
        thread_.join();
    }
    if (ready_) CloseHandle(ready_);
    if (previewReady_) CloseHandle(previewReady_);
    if (command_) CloseHandle(command_);
}

bool Player::Play(const std::wstring& device, const std::filesystem::path& path, ClipVolume volume,
                  RepeatMode repeat, bool preview) {
    if (!command_ || !ready_ || (preview && !previewReady_)) return false;
    if (!thread_.joinable()) thread_ = std::thread(&Player::Run, this);
    {
        std::lock_guard lock(mutex_);
        if (requests_.size() >= maxVoices) return false;
        requests_.push_back({device, path, std::move(volume), repeat, preview});
    }
    SetEvent(command_);
    return true;
}

void Player::Stop() {
    if (!thread_.joinable()) return;
    {
        std::lock_guard lock(mutex_);
        requests_.clear();
        stop_ = true;
    }
    SetEvent(command_);
}

void Player::StopPreview() {
    if (!thread_.joinable()) return;
    {
        std::lock_guard lock(mutex_);
        std::erase_if(requests_, [](const auto& request) { return request.preview; });
        stopPreview_ = true;
    }
    SetEvent(command_);
}

Playing Player::State(bool preview) {
    std::lock_guard lock(mutex_);
    return playing_[preview ? 1 : 0];
}

void Player::Report(unsigned error, bool preview) {
    PostMessageW(window_, audioErrorMessage, error, preview);
}

void Player::Run() {
    const auto com = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    {
        struct Channel {
            Stream stream;
            std::wstring device;
            std::vector<Voice> voices;
            HANDLE ready = nullptr;
            const void* reportedClip = nullptr;
            size_t reportedCount = 0;

            void Stop() {
                stream.Close();
                voices.clear();
            }
        };
        std::array<Channel, 2> channels{};
        channels[0].ready = ready_;
        channels[0].voices.reserve(maxVoices);
        channels[1].ready = previewReady_;
        std::array<CachedClip, 2> cache{};
        size_t nextCache = 0;

        for (;;) {
            HANDLE events[3]{command_};
            Channel* active[3]{};
            DWORD count = 1;
            for (auto& channel : channels) {
                if (!channel.stream.started) continue;
                active[count] = &channel;
                events[count++] = channel.ready;
            }
            const auto event = WaitForMultipleObjects(count, events, FALSE, INFINITE);
            if (event == WAIT_OBJECT_0) {
                std::deque<Request> requests;
                bool stop;
                bool stopPreview;
                {
                    std::lock_guard lock(mutex_);
                    if (quit_) break;
                    stop = std::exchange(stop_, false);
                    stopPreview = std::exchange(stopPreview_, false);
                    requests.swap(requests_);
                }
                if (stop) {
                    for (auto& channel : channels) channel.Stop();
                } else if (stopPreview) {
                    channels[1].Stop();
                }
                for (const auto& request : requests) {
                    if (FAILED(com)) {
                        Report(static_cast<unsigned>(com), request.preview);
                        continue;
                    }
                    auto& channel = channels[request.preview ? 1 : 0];
                    if (request.repeat == RepeatMode::Stop && channel.device == request.device &&
                        std::erase_if(channel.voices, [&](const auto& voice) { return voice.volume == request.volume; })) {
                        continue;
                    }
                    std::error_code error;
                    const auto modified = std::filesystem::last_write_time(request.path, error);
                    if (error) {
                        Report(0, request.preview);
                        continue;
                    }
                    const auto found = std::ranges::find_if(cache, [&](const auto& item) {
                        return item.path == request.path && item.modified == modified;
                    });
                    auto clip = found == cache.end() ? ReadWav(request.path) : found->clip;
                    if (!clip) {
                        Report(0, request.preview);
                        continue;
                    }
                    if (found == cache.end()) {
                        cache[nextCache] = {request.path, modified, clip};
                        nextCache = (nextCache + 1) % cache.size();
                    }
                    if (request.preview || channel.device != request.device) {
                        channel.Stop();
                        channel.device = request.device;
                    }
                    if (!channel.stream.client) {
                        ResetEvent(channel.ready);
                        const auto hr = channel.stream.Open(channel.device, channel.ready);
                        if (FAILED(hr)) {
                            Report(static_cast<unsigned>(hr), request.preview);
                            channel.Stop();
                            continue;
                        }
                    }
                    if (channel.voices.size() == maxVoices) channel.voices.erase(channel.voices.begin());
                    channel.voices.push_back({std::move(clip), request.volume, request.path});
                }
            } else if (event >= WAIT_OBJECT_0 + count) {
                Report(static_cast<unsigned>(HRESULT_FROM_WIN32(GetLastError())));
                break;
            }

            for (size_t lane = 0; lane < channels.size(); ++lane) {
                auto& channel = channels[lane];
                // An empty voice list can still have audible samples in the endpoint buffer.
                if (!channel.voices.empty() || !channel.stream.started) {
                    const auto total = channel.voices.size();
                    const auto* latest = total ? &channel.voices.back() : nullptr;
                    const auto identity = latest ? latest->volume.get() : nullptr;
                    if (channel.reportedCount != total || channel.reportedClip != identity) {
                        Playing state = latest ? Playing{latest->volume, latest->path, total} : Playing{};
                        {
                            std::lock_guard lock(mutex_);
                            playing_[lane] = std::move(state);
                        }
                        channel.reportedCount = total;
                        channel.reportedClip = identity;
                        PostMessageW(window_, playbackChangedMessage, lane, 0);
                    }
                }
                if (!channel.stream.client || (event != WAIT_OBJECT_0 && active[event - WAIT_OBJECT_0] != &channel)) continue;
                auto hr = channel.stream.Fill(channel.voices);
                if (SUCCEEDED(hr) && channel.stream.client && !channel.stream.started) {
                    hr = channel.stream.client->Start();
                    channel.stream.started = SUCCEEDED(hr);
                }
                if (FAILED(hr)) {
                    Report(static_cast<unsigned>(hr), &channel == &channels[1]);
                    channel.Stop();
                }
                if (!channel.stream.started && channel.reportedCount) {
                    {
                        std::lock_guard lock(mutex_);
                        playing_[lane] = {};
                    }
                    channel.reportedCount = 0;
                    channel.reportedClip = nullptr;
                    PostMessageW(window_, playbackChangedMessage, lane, 0);
                }
            }
        }
    }
    if (SUCCEEDED(com)) CoUninitialize();
}
