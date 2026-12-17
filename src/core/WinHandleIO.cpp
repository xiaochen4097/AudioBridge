#include "WinHandleIO.h"

#include <cerrno>
#include <limits>

extern "C" {
#include <libavformat/avio.h>
#include <libavutil/error.h>
#include <libavutil/mem.h>
}

namespace audiobridge {

WinHandleIO::~WinHandleIO() {
    close();
}

WinHandleIO::WinHandleIO(WinHandleIO&& other) noexcept
    : handle_(other.handle_),
      ownsHandle_(other.ownsHandle_),
      fileSize_(other.fileSize_),
      avioCtx_(other.avioCtx_) {
    other.handle_ = INVALID_HANDLE_VALUE;
    other.ownsHandle_ = false;
    other.fileSize_ = -1;
    other.avioCtx_ = nullptr;
    if (avioCtx_) {
        avioCtx_->opaque = this;
    }
}

WinHandleIO& WinHandleIO::operator=(WinHandleIO&& other) noexcept {
    if (this != &other) {
        close();
        handle_ = other.handle_;
        ownsHandle_ = other.ownsHandle_;
        fileSize_ = other.fileSize_;
        avioCtx_ = other.avioCtx_;
        other.handle_ = INVALID_HANDLE_VALUE;
        other.ownsHandle_ = false;
        other.fileSize_ = -1;
        other.avioCtx_ = nullptr;
        if (avioCtx_) {
            avioCtx_->opaque = this;
        }
    }
    return *this;
}

HANDLE WinHandleIO::openReadOnlyHandle(const wchar_t* widePath, DWORD* outWinError) {
    if (!widePath || widePath[0] == L'\0') {
        if (outWinError) *outWinError = ERROR_INVALID_PARAMETER;
        return INVALID_HANDLE_VALUE;
    }

    HANDLE h = CreateFileW(
        widePath,
        GENERIC_READ,
        FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
        nullptr,
        OPEN_EXISTING,
        FILE_ATTRIBUTE_NORMAL,
        nullptr);

    if (h == INVALID_HANDLE_VALUE && outWinError) {
        *outWinError = GetLastError();
    }
    return h;
}

bool WinHandleIO::attach(HANDLE fileHandle, bool takeOwnership, size_t bufferSize) {
    close();

    if (fileHandle == INVALID_HANDLE_VALUE || fileHandle == nullptr) {
        return false;
    }

    LARGE_INTEGER sizeLi{};
    if (!GetFileSizeEx(fileHandle, &sizeLi)) {
        if (takeOwnership) {
            CloseHandle(fileHandle);
        }
        return false;
    }

    // Rewind to beginning so FFmpeg probes from offset 0.
    LARGE_INTEGER zero{};
    if (!SetFilePointerEx(fileHandle, zero, nullptr, FILE_BEGIN)) {
        if (takeOwnership) {
            CloseHandle(fileHandle);
        }
        return false;
    }

    if (bufferSize < 4096) {
        bufferSize = 4096;
    }
    auto* avioBuffer = static_cast<uint8_t*>(av_malloc(bufferSize));
    if (!avioBuffer) {
        if (takeOwnership) {
            CloseHandle(fileHandle);
        }
        return false;
    }

    handle_ = fileHandle;
    ownsHandle_ = takeOwnership;
    fileSize_ = sizeLi.QuadPart;

    avioCtx_ = avio_alloc_context(
        avioBuffer,
        static_cast<int>(bufferSize),
        0, // read-only
        this,
        &WinHandleIO::readPacketCallback,
        nullptr,
        &WinHandleIO::seekCallback);

    if (!avioCtx_) {
        av_free(avioBuffer);
        if (ownsHandle_) {
            CloseHandle(handle_);
        }
        handle_ = INVALID_HANDLE_VALUE;
        ownsHandle_ = false;
        fileSize_ = -1;
        return false;
    }

    avioCtx_->seekable = AVIO_SEEKABLE_NORMAL;
    return true;
}

bool WinHandleIO::open(const wchar_t* widePath, DWORD* outWinError, size_t bufferSize) {
    HANDLE h = openReadOnlyHandle(widePath, outWinError);
    if (h == INVALID_HANDLE_VALUE) {
        return false;
    }
    return attach(h, true, bufferSize);
}

void WinHandleIO::close() {
    if (avioCtx_) {
        av_freep(&avioCtx_->buffer);
        avio_context_free(&avioCtx_);
    }
    if (ownsHandle_ && handle_ != INVALID_HANDLE_VALUE && handle_ != nullptr) {
        CloseHandle(handle_);
    }
    handle_ = INVALID_HANDLE_VALUE;
    ownsHandle_ = false;
    fileSize_ = -1;
}

int WinHandleIO::readPacketCallback(void* opaque, uint8_t* buf, int bufSize) {
    auto* self = static_cast<WinHandleIO*>(opaque);
    if (!self || self->handle_ == INVALID_HANDLE_VALUE || !buf || bufSize <= 0) {
        return AVERROR(EINVAL);
    }

    DWORD bytesRead = 0;
    const BOOL ok = ReadFile(
        self->handle_,
        buf,
        static_cast<DWORD>(bufSize),
        &bytesRead,
        nullptr);

    if (!ok) {
        const DWORD err = GetLastError();
        if (err == ERROR_HANDLE_EOF) {
            return AVERROR_EOF;
        }
        return AVERROR(EIO);
    }
    if (bytesRead == 0) {
        return AVERROR_EOF;
    }
    return static_cast<int>(bytesRead);
}

int64_t WinHandleIO::seekCallback(void* opaque, int64_t offset, int whence) {
    auto* self = static_cast<WinHandleIO*>(opaque);
    if (!self || self->handle_ == INVALID_HANDLE_VALUE) {
        return AVERROR(EINVAL);
    }

    if ((whence & AVSEEK_SIZE) != 0) {
        LARGE_INTEGER sizeLi{};
        if (GetFileSizeEx(self->handle_, &sizeLi)) {
            self->fileSize_ = sizeLi.QuadPart;
            return sizeLi.QuadPart;
        }
        return self->fileSize_ >= 0 ? self->fileSize_ : AVERROR(EIO);
    }

    DWORD moveMethod = FILE_BEGIN;
    switch (whence & ~AVSEEK_FORCE) {
        case SEEK_SET:
            moveMethod = FILE_BEGIN;
            break;
        case SEEK_CUR:
            moveMethod = FILE_CURRENT;
            break;
        case SEEK_END:
            moveMethod = FILE_END;
            break;
        default:
            return AVERROR(EINVAL);
    }

    LARGE_INTEGER distance{};
    distance.QuadPart = offset;
    LARGE_INTEGER newPos{};
    if (!SetFilePointerEx(self->handle_, distance, &newPos, moveMethod)) {
        return AVERROR(EIO);
    }
    return newPos.QuadPart;
}

} // namespace audiobridge
