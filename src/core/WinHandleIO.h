#pragma once

#include <cstdint>
#include <string>
#include <string_view>

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>

struct AVIOContext;

namespace audiobridge {

// Bridges an open Windows file HANDLE to an FFmpeg AVIOContext for zero-copy,
// Unicode-safe, share-friendly custom I/O.
class WinHandleIO {
public:
    WinHandleIO() = default;
    ~WinHandleIO();

    WinHandleIO(const WinHandleIO&) = delete;
    WinHandleIO& operator=(const WinHandleIO&) = delete;
    WinHandleIO(WinHandleIO&& other) noexcept;
    WinHandleIO& operator=(WinHandleIO&& other) noexcept;

    // Opens a Windows file handle natively via CreateFileW (read-only, shared read/write/delete).
    // Returns INVALID_HANDLE_VALUE on failure.
    static HANDLE openReadOnlyHandle(const wchar_t* widePath, DWORD* outWinError = nullptr);

    // Wraps an existing HANDLE into an AVIOContext.
    // If takeOwnership is true, CloseHandle() is called when WinHandleIO is destroyed/closed.
    bool attach(HANDLE fileHandle, bool takeOwnership, size_t bufferSize = 65536);

    // Opens a file by UTF-16 path and wraps its handle (takes ownership).
    bool open(const wchar_t* widePath, DWORD* outWinError = nullptr, size_t bufferSize = 65536);

    // Releases the AVIOContext (and closes the handle if owned).
    void close();

    AVIOContext* avio() const noexcept { return avioCtx_; }
    HANDLE handle() const noexcept { return handle_; }
    int64_t fileSize() const noexcept { return fileSize_; }
    bool isOpen() const noexcept { return avioCtx_ != nullptr; }

private:
    static int readPacketCallback(void* opaque, uint8_t* buf, int bufSize);
    static int64_t seekCallback(void* opaque, int64_t offset, int whence);

    HANDLE handle_ = INVALID_HANDLE_VALUE;
    bool ownsHandle_ = false;
    int64_t fileSize_ = -1;
    AVIOContext* avioCtx_ = nullptr;
};

} // namespace audiobridge
