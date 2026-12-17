#include "FormatRegistry.h"

#include <algorithm>
#include <cctype>
#include <cstring>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#endif

namespace audiobridge {

namespace {

constexpr uint32_t makeFourCC(char a, char b, char c, char d) {
    return (static_cast<uint32_t>(static_cast<uint8_t>(a)) << 24) |
           (static_cast<uint32_t>(static_cast<uint8_t>(b)) << 16) |
           (static_cast<uint32_t>(static_cast<uint8_t>(c)) << 8)  |
           (static_cast<uint32_t>(static_cast<uint8_t>(d)));
}

std::string toLowerAscii(std::string_view s) {
    std::string out;
    out.reserve(s.size());
    for (char ch : s) {
        out.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(ch))));
    }
    return out;
}

} // namespace

const std::vector<FormatDescriptor>& getSupportedFormats() {
    static const std::vector<FormatDescriptor> kFormats = {
        {
            makeFourCC('F', 'L', 'A', 'C'),
            "FLAC Lossless Audio (AudioBridge)",
            "FLAC",
            {"flac"}
        },
        {
            makeFourCC('W', 'V', 'P', 'K'),
            "WavPack Lossless Audio (AudioBridge)",
            "WavPack",
            {"wv"}
        },
        {
            makeFourCC('M', 'A', 'C', 'A'),
            "Monkey's Audio APE (AudioBridge)",
            "APE",
            {"ape"}
        },
        {
            makeFourCC('T', 'T', 'A', 'A'),
            "True Audio TTA (AudioBridge)",
            "TTA",
            {"tta"}
        },
        {
            makeFourCC('T', 'A', 'K', 'A'),
            "Tom's Lossless Audio TAK (AudioBridge)",
            "TAK",
            {"tak"}
        },
        {
            makeFourCC('O', 'G', 'G', 'V'),
            "Ogg Audio Vorbis/FLAC/Opus (AudioBridge)",
            "Ogg Audio",
            {"ogg", "oga"}
        },
        {
            makeFourCC('O', 'P', 'U', 'S'),
            "Opus Audio (AudioBridge)",
            "Opus",
            {"opus"}
        },
        {
            makeFourCC('M', 'K', 'A', 'A'),
            "Matroska Audio MKA (AudioBridge)",
            "Matroska Audio",
            {"mka"}
        },
        {
            makeFourCC('W', 'E', 'B', 'A'),
            "WebM Audio (AudioBridge)",
            "WebM Audio",
            {"weba"}
        },
    };
    return kFormats;
}

const FormatDescriptor* findFormatByFourCC(uint32_t fourCC) {
    for (const auto& fmt : getSupportedFormats()) {
        if (fmt.fourCC == fourCC) {
            return &fmt;
        }
    }
    return nullptr;
}

const FormatDescriptor* findFormatByExtension(std::string_view ext) {
    if (!ext.empty() && ext.front() == '.') {
        ext.remove_prefix(1);
    }
    const std::string lower = toLowerAscii(ext);
    if (lower.empty()) {
        return nullptr;
    }
    for (const auto& fmt : getSupportedFormats()) {
        for (const char* candidate : fmt.extensions) {
            if (lower == candidate) {
                return &fmt;
            }
        }
    }
    return nullptr;
}

std::string extractExtensionLower(std::string_view utf8Path) {
    const size_t slashPos = utf8Path.find_last_of("/\\");
    const size_t dotPos = utf8Path.find_last_of('.');
    if (dotPos == std::string_view::npos) {
        return {};
    }
    if (slashPos != std::string_view::npos && dotPos < slashPos) {
        return {};
    }
    if (dotPos + 1 >= utf8Path.size()) {
        return {};
    }
    return toLowerAscii(utf8Path.substr(dotPos + 1));
}

std::string extractExtensionLower(std::wstring_view utf16Path) {
    return extractExtensionLower(utf16ToUtf8(utf16Path));
}

size_t writePlatformExtensions(const FormatDescriptor& fmt, char* dst, size_t dstSize) {
    if (!dst || dstSize < 2) {
        return 0;
    }
    std::memset(dst, 0, dstSize);
    size_t offset = 0;
    for (const char* ext : fmt.extensions) {
        if (!ext || ext[0] == '\0') {
            continue;
        }
        const size_t len = std::strlen(ext);
        // Need room for ext + '\0' + final terminating '\0'
        if (offset + len + 2 > dstSize) {
            break;
        }
        std::memcpy(dst + offset, ext, len);
        offset += len;
        dst[offset++] = '\0';
    }
    // Final terminating null (already zeroed by memset, write explicitly for clarity)
    dst[offset++] = '\0';
    return offset;
}

std::string utf16ToUtf8(std::wstring_view wide) {
    if (wide.empty()) {
        return {};
    }
#ifdef _WIN32
    const int needed = WideCharToMultiByte(
        CP_UTF8,
        0,
        wide.data(),
        static_cast<int>(wide.size()),
        nullptr,
        0,
        nullptr,
        nullptr);
    if (needed <= 0) {
        return {};
    }
    std::string out(static_cast<size_t>(needed), '\0');
    WideCharToMultiByte(
        CP_UTF8,
        0,
        wide.data(),
        static_cast<int>(wide.size()),
        out.data(),
        needed,
        nullptr,
        nullptr);
    return out;
#else
    std::string out;
    out.reserve(wide.size());
    for (wchar_t wc : wide) {
        out.push_back(static_cast<char>(wc & 0x7F));
    }
    return out;
#endif
}

std::wstring utf8ToUtf16(std::string_view utf8) {
    if (utf8.empty()) {
        return {};
    }
#ifdef _WIN32
    const int needed = MultiByteToWideChar(
        CP_UTF8,
        0,
        utf8.data(),
        static_cast<int>(utf8.size()),
        nullptr,
        0);
    if (needed <= 0) {
        return {};
    }
    std::wstring out(static_cast<size_t>(needed), L'\0');
    MultiByteToWideChar(
        CP_UTF8,
        0,
        utf8.data(),
        static_cast<int>(utf8.size()),
        out.data(),
        needed);
    return out;
#else
    std::wstring out;
    out.reserve(utf8.size());
    for (char c : utf8) {
        out.push_back(static_cast<wchar_t>(static_cast<unsigned char>(c)));
    }
    return out;
#endif
}

} // namespace audiobridge
