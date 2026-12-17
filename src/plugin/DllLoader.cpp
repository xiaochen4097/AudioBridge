#include "DllLoader.h"
#include "FfmpegDllNames.h"
#include "core/FormatRegistry.h"

#include <mutex>
#include <vector>

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>

namespace audiobridge {

namespace {

// Dummy symbol whose address identifies this module via GetModuleHandleExW.
void moduleAnchor() {}

bool fileExistsW(const std::wstring& path) {
    const DWORD attrs = GetFileAttributesW(path.c_str());
    return attrs != INVALID_FILE_ATTRIBUTES && (attrs & FILE_ATTRIBUTE_DIRECTORY) == 0;
}

} // namespace

std::wstring getPluginDirectory() {
    HMODULE hMod = nullptr;
    if (!GetModuleHandleExW(
            GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
            reinterpret_cast<LPCWSTR>(&moduleAnchor),
            &hMod) || !hMod) {
        return {};
    }

    std::wstring path(MAX_PATH, L'\0');
    for (;;) {
        const DWORD len = GetModuleFileNameW(hMod, path.data(), static_cast<DWORD>(path.size()));
        if (len == 0) {
            return {};
        }
        if (len < path.size()) {
            path.resize(len);
            break;
        }
        path.resize(path.size() * 2);
    }

    const size_t slash = path.find_last_of(L"\\/");
    if (slash == std::wstring::npos) {
        return {};
    }
    return path.substr(0, slash);
}

bool ensureFfmpegLoaded(std::string* outError) {
    static std::once_flag initOnce;
    static bool loadSucceeded = false;
    static std::string loadError;

    std::call_once(initOnce, []() {
        const std::wstring pluginDir = getPluginDirectory();
        if (pluginDir.empty()) {
            loadError = "Unable to resolve AudioBridge plugin directory.";
            loadSucceeded = false;
            return;
        }

        const std::wstring ffmpegSubdir = pluginDir + L"\\ffmpeg";
        const std::vector<std::wstring> searchDirs = {ffmpegSubdir, pluginDir};

        // Load in strict dependency order so each dependent DLL finds already-loaded modules
        // in the current process without touching global PATH or colliding with other plugins.
        const wchar_t* dllOrder[] = {
            AUDIOBRIDGE_AVUTIL_DLL,
            AUDIOBRIDGE_SWRESAMPLE_DLL,
            AUDIOBRIDGE_AVCODEC_DLL,
            AUDIOBRIDGE_AVFORMAT_DLL
        };

        for (const wchar_t* dllName : dllOrder) {
            // If already loaded into this process by a prior path, keep it
            if (GetModuleHandleW(dllName) != nullptr) {
                continue;
            }

            HMODULE loaded = nullptr;
            DWORD lastErr = 0;

            for (const auto& dir : searchDirs) {
                const std::wstring fullPath = dir + L"\\" + dllName;
                if (!fileExistsW(fullPath)) {
                    continue;
                }
                loaded = LoadLibraryExW(
                    fullPath.c_str(),
                    nullptr,
                    LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_DEFAULT_DIRS);
                if (loaded) {
                    break;
                }
                lastErr = GetLastError();
            }

            if (!loaded) {
                // Final fallback to standard system search path
                loaded = LoadLibraryW(dllName);
                if (!loaded) {
                    lastErr = GetLastError();
                    loadError = "Failed to load FFmpeg dependency '" + utf16ToUtf8(dllName) +
                                "' from '" + utf16ToUtf8(ffmpegSubdir) +
                                "' (Win32 error " + std::to_string(lastErr) + ").";
                    loadSucceeded = false;
                    return;
                }
            }
        }

        loadSucceeded = true;
    });

    if (!loadSucceeded && outError) {
        *outError = loadError;
    }
    return loadSucceeded;
}

} // namespace audiobridge
