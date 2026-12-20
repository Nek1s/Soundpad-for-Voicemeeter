#include "import.h"
#include "audio.h"

#include <mfapi.h>
#include <mfidl.h>
#include <mfreadwrite.h>
#include <shobjidl.h>
#include <wrl/client.h>

#include <bit>
#include <cstdint>
#include <cwchar>
#include <fstream>
#include <memory>

using Microsoft::WRL::ComPtr;

namespace {
template <typename Function>
Function Resolve(HMODULE module, const char* name) {
    return module ? std::bit_cast<Function>(GetProcAddress(module, name)) : nullptr;
}

struct WaveHeader {
    uint32_t riff = 0x46464952; // RIFF
    uint32_t riffSize = 0;
    uint32_t wave = 0x45564157; // WAVE
    uint32_t reserve = 0x4b4e554a; // JUNK, replaced by ds64 for RF64
    uint32_t reserveSize = 28;
    uint32_t sizes[7]{};
    uint32_t format = 0x20746d66; // fmt
    uint32_t formatSize = 16;
    uint16_t pcm = WAVE_FORMAT_PCM;
    uint16_t channels = 0;
    uint32_t rate = 0;
    uint32_t byteRate = 0;
    uint16_t alignment = 0;
    uint16_t bits = 16;
    uint32_t data = 0x61746164; // data
    uint32_t dataSize = 0;

    void SetSize(uint64_t bytes) {
        const uint64_t total = bytes + sizeof(WaveHeader) - 8;
        if (total <= UINT32_MAX) {
            riffSize = static_cast<uint32_t>(total);
            dataSize = static_cast<uint32_t>(bytes);
            return;
        }
        riff = 0x34364652; // RF64
        reserve = 0x34367364; // ds64
        riffSize = dataSize = UINT32_MAX;
        const uint64_t frames = bytes / alignment;
        sizes[0] = static_cast<uint32_t>(total);
        sizes[1] = static_cast<uint32_t>(total >> 32);
        sizes[2] = static_cast<uint32_t>(bytes);
        sizes[3] = static_cast<uint32_t>(bytes >> 32);
        sizes[4] = static_cast<uint32_t>(frames);
        sizes[5] = static_cast<uint32_t>(frames >> 32);
    }
};
static_assert(sizeof(WaveHeader) == 80);

bool ReadPcmFormat(IMFSourceReader& reader, WaveHeader& wave) {
    ComPtr<IMFMediaType> type;
    if (FAILED(reader.GetCurrentMediaType(MF_SOURCE_READER_FIRST_AUDIO_STREAM, &type))) return false;

    GUID subtype{};
    UINT32 channels = 0, rate = 0, bits = 0;
    if (FAILED(type->GetGUID(MF_MT_SUBTYPE, &subtype)) || subtype != MFAudioFormat_PCM ||
        FAILED(type->GetUINT32(MF_MT_AUDIO_NUM_CHANNELS, &channels)) ||
        FAILED(type->GetUINT32(MF_MT_AUDIO_SAMPLES_PER_SECOND, &rate)) ||
        FAILED(type->GetUINT32(MF_MT_AUDIO_BITS_PER_SAMPLE, &bits)) ||
        (channels != 1 && channels != 2) || rate < 8000 || rate > 96000 || bits != 16) return false;

    wave.channels = static_cast<uint16_t>(channels);
    wave.rate = rate;
    wave.alignment = static_cast<uint16_t>(channels * 2);
    wave.byteRate = wave.rate * wave.alignment;
    return true;
}

class Converter {
public:
    Converter() {
        if (FAILED(com_)) return;
        platform_ = LoadLibraryExW(L"mfplat.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
        readerLibrary_ = LoadLibraryExW(L"mfreadwrite.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
        const auto startup = Resolve<decltype(&MFStartup)>(platform_, "MFStartup");
        shutdown_ = Resolve<decltype(&MFShutdown)>(platform_, "MFShutdown");
        createType_ = Resolve<decltype(&MFCreateMediaType)>(platform_, "MFCreateMediaType");
        createReader_ = Resolve<decltype(&MFCreateSourceReaderFromURL)>(
            readerLibrary_, "MFCreateSourceReaderFromURL");
        started_ = startup && shutdown_ && createType_ && createReader_ && SUCCEEDED(startup(MF_VERSION, MFSTARTUP_FULL));
    }

    ~Converter() {
        if (started_) shutdown_();
        if (readerLibrary_) FreeLibrary(readerLibrary_);
        if (platform_) FreeLibrary(platform_);
        if (SUCCEEDED(com_)) CoUninitialize();
    }

    bool ToWave(const std::filesystem::path& source, const wchar_t* destination, std::stop_token stop) {
        if (!started_) return false;
        ComPtr<IMFSourceReader> reader;
        ComPtr<IMFMediaType> requested;
        if (FAILED(createReader_(source.c_str(), nullptr, &reader)) ||
            FAILED(reader->SetStreamSelection(MF_SOURCE_READER_ALL_STREAMS, FALSE)) ||
            FAILED(reader->SetStreamSelection(MF_SOURCE_READER_FIRST_AUDIO_STREAM, TRUE)) ||
            FAILED(createType_(&requested)) ||
            FAILED(requested->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Audio)) ||
            FAILED(requested->SetGUID(MF_MT_SUBTYPE, MFAudioFormat_PCM)) ||
            FAILED(requested->SetUINT32(MF_MT_AUDIO_BITS_PER_SAMPLE, 16)) ||
            FAILED(reader->SetCurrentMediaType(MF_SOURCE_READER_FIRST_AUDIO_STREAM, nullptr, requested.Get()))) {
            return false;
        }

        WaveHeader wave;
        if (!ReadPcmFormat(*reader.Get(), wave)) return false;
        std::ofstream output(std::filesystem::path(destination), std::ios::binary | std::ios::trunc);
        if (!output.write(reinterpret_cast<const char*>(&wave), sizeof(wave))) return false;

        uint64_t bytes = 0;
        while (!stop.stop_requested()) {
            DWORD flags = 0;
            ComPtr<IMFSample> sample;
            if (FAILED(reader->ReadSample(MF_SOURCE_READER_FIRST_AUDIO_STREAM, 0, nullptr, &flags, nullptr, &sample)) ||
                flags & MF_SOURCE_READERF_ERROR) return false;
            if (flags & MF_SOURCE_READERF_CURRENTMEDIATYPECHANGED) {
                WaveHeader updated;
                if (!ReadPcmFormat(*reader.Get(), updated) || updated.channels != wave.channels || updated.rate != wave.rate)
                    return false;
            }
            if (sample) {
                ComPtr<IMFMediaBuffer> buffer;
                if (FAILED(sample->ConvertToContiguousBuffer(&buffer))) return false;
                BYTE* pcm = nullptr;
                DWORD length = 0;
                if (FAILED(buffer->Lock(&pcm, nullptr, &length))) return false;
                const bool ok = length % wave.alignment == 0 &&
                    bool(output.write(reinterpret_cast<const char*>(pcm), length));
                buffer->Unlock();
                if (!ok) return false;
                bytes += length;
            }
            if (flags & MF_SOURCE_READERF_ENDOFSTREAM) break;
        }

        if (!bytes || stop.stop_requested()) return false;
        wave.SetSize(bytes);
        output.seekp(0);
        output.write(reinterpret_cast<const char*>(&wave), sizeof(wave));
        output.close();
        return bool(output);
    }

private:
    HRESULT com_ = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    HMODULE platform_ = nullptr;
    HMODULE readerLibrary_ = nullptr;
    decltype(&MFShutdown) shutdown_ = nullptr;
    decltype(&MFCreateMediaType) createType_ = nullptr;
    decltype(&MFCreateSourceReaderFromURL) createReader_ = nullptr;
    bool started_ = false;
};

struct TemporaryFile {
    wchar_t name[MAX_PATH]{};
    bool created = false;

    ~TemporaryFile() {
        if (created && !DeleteFileW(name) && GetLastError() == ERROR_ACCESS_DENIED &&
            SetFileAttributesW(name, FILE_ATTRIBUTE_NORMAL)) DeleteFileW(name);
    }

    bool Create(const std::filesystem::path& folder) {
        created = GetTempFileNameW(folder.c_str(), L"VMS", 0, name) != 0;
        return created;
    }
};

DWORD CALLBACK CopyProgress(LARGE_INTEGER, LARGE_INTEGER, LARGE_INTEGER, LARGE_INTEGER, DWORD, DWORD,
                            HANDLE, HANDLE, LPVOID context) {
    return static_cast<const std::stop_token*>(context)->stop_requested() ? PROGRESS_CANCEL : PROGRESS_CONTINUE;
}
}

std::optional<std::vector<std::filesystem::path>> PickSoundFiles(HWND owner, bool english) {
    ComPtr<IFileOpenDialog> dialog;
    auto hr = CoCreateInstance(__uuidof(FileOpenDialog), nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&dialog));
    DWORD options = 0;
    if (SUCCEEDED(hr)) hr = dialog->GetOptions(&options);
    if (SUCCEEDED(hr)) hr = dialog->SetOptions(options | FOS_FORCEFILESYSTEM | FOS_ALLOWMULTISELECT | FOS_FILEMUSTEXIST);
    const COMDLG_FILTERSPEC audio{
        english ? L"Sounds and MP4 (WAV, MP3, M4A, AAC, FLAC, WMA, MP4)"
                : L"Звуки и MP4 (WAV, MP3, M4A, AAC, FLAC, WMA, MP4)",
        L"*.wav;*.mp3;*.m4a;*.aac;*.flac;*.wma;*.mp4"
    };
    if (SUCCEEDED(hr)) hr = dialog->SetFileTypes(1, &audio);
    if (SUCCEEDED(hr)) hr = dialog->SetTitle(english ? L"Add sounds" : L"Добавить звуки");
    if (SUCCEEDED(hr)) hr = dialog->Show(owner);
    if (hr == HRESULT_FROM_WIN32(ERROR_CANCELLED)) return std::nullopt;

    std::vector<std::filesystem::path> files;
    ComPtr<IShellItemArray> items;
    if (SUCCEEDED(hr)) hr = dialog->GetResults(&items);
    DWORD count = 0;
    if (SUCCEEDED(hr)) hr = items->GetCount(&count);
    if (FAILED(hr)) return files;

    for (DWORD i = 0; i < count; ++i) {
        ComPtr<IShellItem> item;
        PWSTR name = nullptr;
        if (SUCCEEDED(items->GetItemAt(i, &item)) && SUCCEEDED(item->GetDisplayName(SIGDN_FILESYSPATH, &name))) {
            files.emplace_back(name);
            CoTaskMemFree(name);
        }
    }
    return files;
}

ImportResult ImportSounds(const std::vector<std::filesystem::path>& files, const std::filesystem::path& folder,
                          std::stop_token stop) {
    ImportResult result;
    std::unique_ptr<Converter> converter;
    for (const auto& source : files) {
        if (stop.stop_requested()) break;
        auto destination = folder / source.filename();
        destination.replace_extension(L".wav");
        std::error_code error;
        if (std::filesystem::exists(destination, error)) {
            ++result.duplicates;
            continue;
        }
        TemporaryFile temporary;
        if (error || !temporary.Create(folder)) {
            ++result.failed;
            continue;
        }

        bool ready;
        if (_wcsicmp(source.extension().c_str(), L".wav") == 0) {
            ready = WavDuration(source) && CopyFileExW(source.c_str(), temporary.name, CopyProgress, &stop, nullptr, 0);
        } else {
            if (!converter) converter = std::make_unique<Converter>();
            ready = converter->ToWave(source, temporary.name, stop);
        }
        if (stop.stop_requested()) break;
        if (ready && MoveFileExW(temporary.name, destination.c_str(), MOVEFILE_WRITE_THROUGH)) {
            temporary.created = false;
            ++result.added;
        } else if (ready && std::filesystem::exists(destination, error)) {
            ++result.duplicates;
        } else {
            ++result.failed;
        }
    }
    return result;
}
