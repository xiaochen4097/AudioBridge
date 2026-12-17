#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace audiobridge {

struct FormatDescriptor {
    uint32_t fourCC;                // Big-endian Premiere filetype FourCC (e.g. 'FLAC' = 0x464C4143)
    const char* formatName;         // Long display name (max 255 chars)
    const char* formatShortName;    // Menu short name (max 31 chars)
    std::vector<const char*> extensions; // Lowercase extensions without leading dot
};

// Returns all audio formats registered by AudioBridge.
const std::vector<FormatDescriptor>& getSupportedFormats();

// Looks up a format descriptor by FourCC; returns nullptr if not found.
const FormatDescriptor* findFormatByFourCC(uint32_t fourCC);

// Looks up a format descriptor by file extension (with or without leading dot, case-insensitive).
const FormatDescriptor* findFormatByExtension(std::string_view ext);

// Extracts the lowercase file extension (without dot) from a UTF-8 or UTF-16 path.
std::string extractExtensionLower(std::string_view utf8Path);
std::string extractExtensionLower(std::wstring_view utf16Path);

// Writes Premiere's double-null-terminated PlatformExtension list (e.g. "ogg\0oga\0\0").
// Returns the total number of bytes written (including the terminating double null).
size_t writePlatformExtensions(const FormatDescriptor& fmt, char* dst, size_t dstSize);

// UTF-16 <-> UTF-8 conversion helpers (Windows-native CP_UTF8).
std::string utf16ToUtf8(std::wstring_view wide);
std::wstring utf8ToUtf16(std::string_view utf8);

} // namespace audiobridge
