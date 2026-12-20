#pragma once

#include <windows.h>

#include <filesystem>
#include <optional>
#include <stop_token>
#include <vector>

struct ImportResult {
    unsigned added = 0;
    unsigned duplicates = 0;
    unsigned failed = 0;
};

std::optional<std::vector<std::filesystem::path>> PickSoundFiles(HWND owner, bool english);
ImportResult ImportSounds(const std::vector<std::filesystem::path>& files, const std::filesystem::path& folder,
                          std::stop_token stop = {});
