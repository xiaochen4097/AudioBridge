#pragma once

#include <string>

namespace audiobridge {

// Preloads the delay-loaded FFmpeg DLLs from "<plugin_dir>\ffmpeg\" (or "<plugin_dir>\")
// in dependency order before any FFmpeg symbol is invoked.
// Safe to call multiple times (runs once via std::call_once).
bool ensureFfmpegLoaded(std::string* outError = nullptr);

// Returns the directory containing this .prm plugin module (UTF-16, no trailing slash).
std::wstring getPluginDirectory();

} // namespace audiobridge
