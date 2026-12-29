#pragma once

#include <filesystem>
#include <functional>
#include <string>
#include <stop_token>

namespace vsm {

// Ensures ffmpeg.exe and ffprobe.exe are verified in the supplied tools folder.
// Installs missing or invalid tools from the pinned archive, or directly
// from the executable in local offline builds. Returns true on success.
//
// The `onStatus` callback is invoked with progress messages suitable for UI display.
[[nodiscard]] bool ensureFFmpeg(
    const std::filesystem::path& toolsDirectory,
    const std::function<void(const std::string&)>& onStatus = nullptr,
    std::stop_token stop = {});

}
