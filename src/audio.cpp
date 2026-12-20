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
#include <memory>
#include <utility>

using Microsoft::WRL::ComPtr;

namespace {
constexpr unsigned sampleRate = 48000;
constexpr size_t maxVoices = 8;
constexpr size_t maxCachedSamples = (1024 * 1024) / sizeof(int16_t);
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

uint64_t Read64(const char* bytes) {
    return Read32(bytes) | (uint64_t(Read32(bytes + 4)) << 32);
}

class WaveFile {
public:
    explicit WaveFile(const std::filesystem::path& path)
        : handle_(CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                              nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr)) {}

    ~WaveFile() { if (handle_ != INVALID_HANDLE_VALUE) CloseHandle(handle_); }
    WaveFile(const WaveFile&) = delete;
    WaveFile& operator=(const WaveFile&) = delete;

    uint64_t Size() const {
        LARGE_INTEGER size{};
        return GetFileSizeEx(handle_, &size) ? static_cast<uint64_t>(size.QuadPart) : 0;
    }

    bool ReadAt(uint64_t offset, char* buffer, DWORD bytes) const {
        LARGE_INTEGER position{};
        position.QuadPart = static_cast<LONGLONG>(offset);
        DWORD read = 0;
        return SetFilePointerEx(handle_, position, nullptr, FILE_BEGIN) &&
               ReadFile(handle_, buffer, bytes, &read, nullptr) && read == bytes;
    }

private:
    HANDLE handle_;
};

struct WaveInfo {
    uint64_t dataOffset = 0;
    uint64_t frames = 0;
    unsigned rate = 0;
    unsigned channels = 0;

    unsigned Stride() const { return channels * sizeof(int16_t); }
};

WaveInfo ReadWaveInfo(const WaveFile& file) {
    const auto fileSize = file.Size();
    char header[16]{};
    if (fileSize < 12 || !file.ReadAt(0, header, 12) || std::memcmp(header + 8, "WAVE", 4)) return {};
    const bool rf64 = std::memcmp(header, "RF64", 4) == 0;
    if (!rf64 && std::memcmp(header, "RIFF", 4)) return {};

    uint64_t riffSize = Read32(header + 4);
    uint64_t offset = 12;
    uint64_t extendedDataSize = 0;
    if (rf64) {
        char sizes[28]{};
        if (!file.ReadAt(offset, header, 8) || std::memcmp(header, "ds64", 4)) return {};
        const uint64_t length = Read32(header + 4);
        if (length < sizeof(sizes) || !file.ReadAt(offset + 8, sizes, sizeof(sizes))) return {};
        if (riffSize == UINT32_MAX) riffSize = Read64(sizes);
        extendedDataSize = Read64(sizes + 8);
        offset += 8 + length + (length & 1);
    }
    if (riffSize > fileSize - 8 || riffSize + 8 < offset) return {};
    const uint64_t end = riffSize + 8;

    WaveInfo info;
    uint64_t dataSize = 0;
    while (end - offset >= 8) {
        if (!file.ReadAt(offset, header, 8)) return {};
        uint64_t length = Read32(header + 4);
        const bool data = std::memcmp(header, "data", 4) == 0;
        if (rf64 && length == UINT32_MAX) {
            if (!data) return {};
            length = extendedDataSize;
        }
        const uint64_t available = end - offset - 8;
        if (length > available || (length & 1 && length == available)) return {};
        if (!info.rate && length >= 16 && std::memcmp(header, "fmt ", 4) == 0) {
            if (!file.ReadAt(offset + 8, header, sizeof(header)) ||
                Read16(header) != WAVE_FORMAT_PCM || Read16(header + 14) != 16) return {};
            info.channels = Read16(header + 2);
            info.rate = Read32(header + 4);
            if ((info.channels != 1 && info.channels != 2) || info.rate < 8000 || info.rate > 96000 ||
                Read16(header + 12) != info.Stride()) return {};
        }
        if (data && !info.dataOffset) {
            info.dataOffset = offset + 8;
            dataSize = length;
        }
        if (info.rate && info.dataOffset) {
            if (dataSize % info.Stride() != 0) return {};
            info.frames = dataSize / info.Stride();
            return info;
        }
        offset += 8 + length + (length & 1);
    }
    return {};
}

class WaveReader {
public:
    explicit WaveReader(const std::filesystem::path& path)
        : file_(path), info_(ReadWaveInfo(file_)) {}

    unsigned Channels() const { return info_.channels; }

    uint64_t Frames() const {
        if (!info_.frames) return 0;
        const uint64_t seconds = info_.frames / info_.rate;
        const uint64_t tail = ((info_.frames % info_.rate) * sampleRate + info_.rate - 1) / info_.rate;
        return seconds <= (UINT64_MAX - tail) / sampleRate ? seconds * sampleRate + tail : 0;
    }

    bool Read(int16_t* output, size_t frames) {
        const auto stride = info_.Stride();
        if (buffer_.empty()) buffer_.resize(std::min<uint64_t>(64 * 1024, info_.frames * stride));
        while (frames) {
            const uint64_t next = std::min(inputFrame_ + (phase_ != 0), info_.frames - 1);
            if (next >= bufferEnd_) {
                const uint64_t count = std::min<uint64_t>(info_.frames - inputFrame_, buffer_.size() / stride);
                if (!file_.ReadAt(info_.dataOffset + inputFrame_ * stride, buffer_.data(),
                                  static_cast<DWORD>(count * stride)))
                    return false;
                bufferStart_ = inputFrame_;
                bufferEnd_ = bufferStart_ + count;
            }
            if (info_.rate == sampleRate) {
                const auto count = static_cast<size_t>(std::min<uint64_t>(frames, bufferEnd_ - inputFrame_));
                std::memcpy(output, buffer_.data() + (inputFrame_ - bufferStart_) * stride, count * stride);
                output += count * info_.channels;
                inputFrame_ += count;
                frames -= count;
                continue;
            }
            const auto* first = buffer_.data() + (inputFrame_ - bufferStart_) * stride;
            const auto* last = buffer_.data() + (next - bufferStart_) * stride;
            const float fraction = float(phase_) / sampleRate;
            for (unsigned channel = 0; channel < info_.channels; ++channel) {
                const auto a = static_cast<int16_t>(Read16(first + channel * sizeof(int16_t)));
                const auto b = static_cast<int16_t>(Read16(last + channel * sizeof(int16_t)));
                *output++ = static_cast<int16_t>(a + (b - a) * fraction);
            }
            phase_ += info_.rate;
            inputFrame_ += phase_ / sampleRate;
            phase_ %= sampleRate;
            --frames;
        }
        return true;
    }

private:
    WaveFile file_;
    WaveInfo info_;
    std::vector<char> buffer_;
    uint64_t bufferStart_ = 0;
    uint64_t bufferEnd_ = 0;
    uint64_t inputFrame_ = 0;
    unsigned phase_ = 0;
};

struct Voice {
    std::shared_ptr<const Clip> clip;
    std::unique_ptr<WaveReader> reader;
    ClipVolume volume;
    std::filesystem::path path;
    uint64_t sequence;
    uint64_t frame = 0;

    uint64_t Remaining() const { return (clip ? clip->Frames() : reader->Frames()) - frame; }

    bool Mix(float* output, size_t count, std::array<int16_t, 4096>& scratch) {
        const unsigned channels = clip ? clip->channels : reader->Channels();
        const float scale = volume->load(std::memory_order_relaxed) / (100.0f * 32768.0f);
        while (count) {
            const auto block = std::min(count, scratch.size() / channels);
            const int16_t* input;
            if (clip) {
                input = clip->samples.data() + frame * channels;
            } else {
                if (!reader->Read(scratch.data(), block)) {
                    frame += Remaining();
                    return false;
                }
                input = scratch.data();
            }
            for (size_t i = 0; i < block; ++i, input += channels, output += 2) {
                output[0] += input[0] * scale;
                output[1] += input[channels - 1] * scale;
            }
            frame += block;
            count -= block;
        }
        return true;
    }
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
            mixBuffer = std::make_unique<float[]>(size_t(targetPadding) * 2);
        }
        return hr;
    }

    HRESULT Fill(std::vector<Voice>& voices, bool& readFailed, uint64_t& elapsed) {
        UINT32 padding = 0;
        auto hr = client->GetCurrentPadding(&padding);
        if (FAILED(hr)) return hr;
        if (voices.empty()) {
            if (!padding) Close();
            return S_OK;
        }

        const auto submitted = voices.back().frame;
        elapsed = submitted > padding ? (submitted - padding) / sampleRate : 0;
        uint64_t remaining = 0;
        for (const auto& voice : voices) {
            remaining = std::max(remaining, voice.Remaining());
        }
        if (padding >= targetPadding) return S_OK;
        const auto frames = static_cast<UINT32>(std::min<uint64_t>(remaining, targetPadding - padding));
        if (frames == 0) return S_OK;

        auto* output = mixBuffer.get();
        const size_t samples = size_t(frames) * 2;
        std::fill_n(output, samples, 0.0f);
        std::array<int16_t, 4096> scratch;
        for (auto& voice : voices) {
            const auto count = static_cast<size_t>(std::min<uint64_t>(frames, voice.Remaining()));
            if (!voice.Mix(output, count, scratch)) readFailed = true;
        }
        for (size_t i = 0; i < samples; ++i) output[i] = std::clamp(output[i], -1.0f, 1.0f);
        BYTE* buffer = nullptr;
        hr = render->GetBuffer(frames, &buffer);
        if (FAILED(hr)) return hr;
        std::memcpy(buffer, output, samples * sizeof(float));
        std::erase_if(voices, [](const auto& voice) { return voice.Remaining() == 0; });
        return render->ReleaseBuffer(frames, 0);
    }

    void Close() {
        if (client && started) client->Stop();
        started = false;
        mixBuffer.reset();
        render.Reset();
        client.Reset();
    }

    ComPtr<IAudioClient> client;
    bool started = false;

private:
    ComPtr<IAudioRenderClient> render;
    std::unique_ptr<float[]> mixBuffer;
    UINT32 targetPadding = 0;
};
}

uint64_t WavDuration(const std::filesystem::path& path) {
    const auto info = ReadWaveInfo(WaveFile(path));
    if (!info.frames) return 0;
    return std::max<uint64_t>(1, (info.frames + info.rate / 2) / info.rate);
}

std::optional<unsigned> NormalizedVolume(const std::filesystem::path& path, std::stop_token stop) {
    WaveReader reader(path);
    auto remaining = reader.Frames();
    if (!remaining) return std::nullopt;

    constexpr double targetRms = 0.1;       // -20 dBFS
    constexpr double peakCeiling = 0.89125; // -1 dBFS
    constexpr double silence = 0.0031623;  // -50 dBFS
    constexpr size_t blockFrames = sampleRate / 50;
    std::array<int16_t, blockFrames * 2> samples;
    double activeEnergy = 0;
    double activeSamples = 0;
    double peak = 0;
    while (remaining) {
        const auto frames = static_cast<size_t>(std::min<uint64_t>(remaining, blockFrames));
        if (stop.stop_requested() || !reader.Read(samples.data(), frames)) return std::nullopt;
        remaining -= frames;
        const size_t count = frames * reader.Channels();
        double energy = 0;
        for (size_t i = 0; i < count; ++i) {
            const double value = samples[i] / 32768.0;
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

std::array<std::optional<uint64_t>, 2> Player::Positions() {
    std::lock_guard lock(mutex_);
    std::array<std::optional<uint64_t>, 2> result{};
    for (size_t lane = 0; lane < playing_.size(); ++lane) {
        if (playing_[lane].count) result[lane] = playing_[lane].elapsed;
    }
    return result;
}

void Player::ShowPositions(bool visible) {
    showPositions_.store(visible, std::memory_order_relaxed);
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
            uint64_t reportedVoice = 0;
            uint64_t reportedSeconds = 0;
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
        uint64_t nextVoice = 0;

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
                    std::shared_ptr<const Clip> clip;
                    std::unique_ptr<WaveReader> reader;
                    if (found != cache.end()) {
                        clip = found->clip;
                    } else {
                        reader = std::make_unique<WaveReader>(request.path);
                        const auto frames = reader->Frames();
                        const auto count = reader->Channels();
                        if (!frames) {
                            Report(0, request.preview);
                            continue;
                        }
                        if (frames <= maxCachedSamples / count) {
                            auto decoded = std::make_shared<Clip>(Clip{count, std::vector<int16_t>(frames * count)});
                            if (!reader->Read(decoded->samples.data(), static_cast<size_t>(frames))) {
                                Report(0, request.preview);
                                continue;
                            }
                            reader.reset();
                            clip = std::move(decoded);
                            cache[nextCache] = {request.path, modified, clip};
                            nextCache = (nextCache + 1) % cache.size();
                        }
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
                    channel.voices.push_back({std::move(clip), std::move(reader), request.volume, request.path, ++nextVoice});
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
                    const auto identity = latest ? latest->sequence : 0;
                    if (channel.reportedCount != total || channel.reportedVoice != identity) {
                        if (channel.reportedVoice != identity) {
                            channel.reportedSeconds = latest ? latest->frame / sampleRate : 0;
                        }
                        Playing state = latest
                            ? Playing{latest->volume, latest->path, total, channel.reportedSeconds} : Playing{};
                        {
                            std::lock_guard lock(mutex_);
                            playing_[lane] = std::move(state);
                        }
                        channel.reportedCount = total;
                        channel.reportedVoice = identity;
                        PostMessageW(window_, playbackChangedMessage, lane, 0);
                    }
                }
                if (!channel.stream.client || (event != WAIT_OBJECT_0 && active[event - WAIT_OBJECT_0] != &channel)) continue;
                bool readFailed = false;
                auto elapsed = channel.reportedSeconds;
                auto hr = channel.stream.Fill(channel.voices, readFailed, elapsed);
                if (readFailed) Report(0, lane == 1);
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
                    channel.reportedVoice = 0;
                    channel.reportedSeconds = 0;
                    PostMessageW(window_, playbackChangedMessage, lane, 0);
                } else if (elapsed != channel.reportedSeconds) {
                    channel.reportedSeconds = elapsed;
                    {
                        std::lock_guard lock(mutex_);
                        playing_[lane].elapsed = elapsed;
                    }
                    if (showPositions_.load(std::memory_order_relaxed)) {
                        PostMessageW(window_, playbackProgressMessage, lane, 0);
                    }
                }
            }
        }
    }
    if (SUCCEEDED(com)) CoUninitialize();
}
