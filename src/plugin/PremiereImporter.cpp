#include "PremiereImporter.h"
#include "DllLoader.h"
#include "core/AudioDecoder.h"
#include "core/FormatRegistry.h"

#include <algorithm>
#include <cstring>
#include <memory>
#include <string>

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>

namespace {

// C++20 field-name compatibility helpers for subtle casing variations across Premiere SDK versions.
template <typename Rec>
auto& privateDataRef(Rec& rec) {
    if constexpr (requires { rec.privateData; }) {
        return rec.privateData;
    } else if constexpr (requires { rec.privatedata; }) {
        return rec.privatedata;
    } else if constexpr (requires { rec.inPrivateData; }) {
        return rec.inPrivateData;
    } else {
        return rec.inPrivatedata;
    }
}

template <typename Rec>
auto& fourCCRef(Rec& rec) {
    if constexpr (requires { rec.fourCC; }) {
        return rec.fourCC;
    } else {
        return rec.fourcc;
    }
}

struct ImporterInstance {
    csSDK_int32 importerID = 0;
    csSDK_int32 fileType = 0;
    std::wstring filePath;
    HANDLE fileHandle = INVALID_HANDLE_VALUE;
    std::unique_ptr<audiobridge::AudioDecoder> decoder;

    // Preserved across imQuietFile -> imOpenFile8 cycles
    audiobridge::AudioStreamInfo cachedInfo;
    std::string cachedXmp;
    std::string cachedAnalysis;
    bool hasCachedInfo = false;
};

using InstanceHandle = ImporterInstance**;

class ScopedHandleLock {
public:
    ScopedHandleLock(imStdParms* stdParms, void* rawHandle)
        : stdParms_(stdParms), handle_(reinterpret_cast<InstanceHandle>(rawHandle)) {
        if (stdParms_ && stdParms_->piSuites && stdParms_->piSuites->memFuncs && handle_) {
            stdParms_->piSuites->memFuncs->lockHandle(reinterpret_cast<char**>(handle_));
            locked_ = true;
            instance_ = *handle_;
        }
    }

    ~ScopedHandleLock() {
        if (locked_ && stdParms_ && stdParms_->piSuites && stdParms_->piSuites->memFuncs && handle_) {
            stdParms_->piSuites->memFuncs->unlockHandle(reinterpret_cast<char**>(handle_));
        }
    }

    ScopedHandleLock(const ScopedHandleLock&) = delete;
    ScopedHandleLock& operator=(const ScopedHandleLock&) = delete;

    ImporterInstance* get() const noexcept { return instance_; }

private:
    imStdParms* stdParms_ = nullptr;
    InstanceHandle handle_ = nullptr;
    ImporterInstance* instance_ = nullptr;
    bool locked_ = false;
};

prMALError mapOpenStatusToPremiereError(audiobridge::OpenStatus status) {
    switch (status) {
        case audiobridge::OpenStatus::Ok:                     return malNoError;
        case audiobridge::OpenStatus::FileOpenFailed:         return imFileOpenFailed;
        case audiobridge::OpenStatus::BadHeader:              return imBadHeader;
        case audiobridge::OpenStatus::NoAudioStream:          return imFileHasNoImportableStreams;
        case audiobridge::OpenStatus::UnsupportedCodec:       return imUnsupportedCompression;
        case audiobridge::OpenStatus::UnsupportedAudioFormat: return imUnsupportedAudioFormat;
        case audiobridge::OpenStatus::DecodeError:            return imDecompressionError;
    }
    return imBadFile;
}

PrAudioSampleType mapSampleKind(audiobridge::SourceSampleKind kind) {
    switch (kind) {
        case audiobridge::SourceSampleKind::Int8:       return kPrAudioSampleType_8BitInt;
        case audiobridge::SourceSampleKind::Int16:      return kPrAudioSampleType_16BitInt;
        case audiobridge::SourceSampleKind::Int24:      return kPrAudioSampleType_24BitInt;
        case audiobridge::SourceSampleKind::Int32:      return kPrAudioSampleType_32BitInt;
        case audiobridge::SourceSampleKind::Float32:    return kPrAudioSampleType_32BitFloat;
        case audiobridge::SourceSampleKind::Float64:    return kPrAudioSampleType_64BitFloat;
        case audiobridge::SourceSampleKind::Compressed: return kPrAudioSampleType_Compressed;
    }
    return kPrAudioSampleType_Compressed;
}

PrAudioChannelLabel mapChannelRole(audiobridge::ChannelRole role) {
    switch (role) {
        case audiobridge::ChannelRole::FrontLeft:          return kPrAudioChannelLabel_FrontLeft;
        case audiobridge::ChannelRole::FrontRight:         return kPrAudioChannelLabel_FrontRight;
        case audiobridge::ChannelRole::FrontCenter:        return kPrAudioChannelLabel_FrontCenter;
        case audiobridge::ChannelRole::LowFrequency:       return kPrAudioChannelLabel_LowFrequency;
        case audiobridge::ChannelRole::BackLeft:           return kPrAudioChannelLabel_BackLeft;
        case audiobridge::ChannelRole::BackRight:          return kPrAudioChannelLabel_BackRight;
        case audiobridge::ChannelRole::FrontLeftOfCenter:  return kPrAudioChannelLabel_FrontLeftOfCenter;
        case audiobridge::ChannelRole::FrontRightOfCenter: return kPrAudioChannelLabel_FrontRightOfCenter;
        case audiobridge::ChannelRole::BackCenter:         return kPrAudioChannelLabel_BackCenter;
        case audiobridge::ChannelRole::SideLeft:           return kPrAudioChannelLabel_SideLeft;
        case audiobridge::ChannelRole::SideRight:          return kPrAudioChannelLabel_SideRight;
        case audiobridge::ChannelRole::Discrete:           return kPrAudioChannelLabel_Discrete;
    }
    return kPrAudioChannelLabel_Discrete;
}

prMALError openDecoderOnInstance(ImporterInstance* inst, const wchar_t* widePath, HANDLE& outHandle) {
    outHandle = INVALID_HANDLE_VALUE;
    if (!inst || !widePath || widePath[0] == L'\0') {
        return imFileOpenFailed;
    }

    if (!audiobridge::ensureFfmpegLoaded()) {
        return imMissingComponent;
    }

    // Close any prior handle/decoder if reopening
    if (inst->decoder) {
        inst->decoder->close();
        inst->decoder.reset();
    }
    if (inst->fileHandle != INVALID_HANDLE_VALUE && inst->fileHandle != nullptr) {
        CloseHandle(inst->fileHandle);
        inst->fileHandle = INVALID_HANDLE_VALUE;
    }

    DWORD winErr = 0;
    HANDLE h = audiobridge::WinHandleIO::openReadOnlyHandle(widePath, &winErr);
    if (h == INVALID_HANDLE_VALUE) {
        return (winErr == ERROR_SHARING_VIOLATION) ? imFileShareViolation : imFileOpenFailed;
    }

    auto dec = std::make_unique<audiobridge::AudioDecoder>();
    const audiobridge::OpenStatus status = dec->openFromHandle(h, widePath, /*takeHandleOwnership=*/false);
    if (status != audiobridge::OpenStatus::Ok) {
        dec->close();
        CloseHandle(h);
        return mapOpenStatusToPremiereError(status);
    }

    inst->filePath = widePath;
    inst->fileHandle = h;
    inst->cachedInfo = dec->streamInfo();
    inst->cachedXmp = dec->xmpPacket();
    inst->cachedAnalysis = dec->analysisReport();
    inst->hasCachedInfo = true;
    inst->decoder = std::move(dec);
    outHandle = h;
    return malNoError;
}

prMALError handleInit(imStdParms* /*stdParms*/, imImportInfoRec* importInfo) {
    if (!importInfo) {
        return imOtherErr;
    }

    // Verify FFmpeg runtime DLLs are available in <plugin_dir>\ffmpeg\ before advertising formats
    if (!audiobridge::ensureFfmpegLoaded()) {
        return imMissingComponent;
    }

    // Note: in Premiere Pro CS4+ (PrSDKImport.h), canOpen was removed (renamed unused1);
    // all file importers handle imOpenFile8/imQuietFile/imCloseFile automatically.
    importInfo->canSave                   = kPrFalse;
    importInfo->canDelete                 = kPrFalse;
    importInfo->noFile                    = kPrFalse;
    importInfo->hasSetup                  = kPrFalse;
    importInfo->setupOnDblClk             = kPrFalse;
    importInfo->dontCache                 = kPrFalse;
    importInfo->keepLoaded                = kPrFalse;
    importInfo->priority                  = 0;
    importInfo->canCalcSizes              = kPrFalse;
    importInfo->canTrim                   = kPrFalse;
    importInfo->avoidAudioConform         = kPrTrue;
    importInfo->canCopy                   = kPrFalse;
    importInfo->canSupplyMetadataClipName = kPrFalse;
    importInfo->canProvidePeakAudio       = kPrFalse;

    return imIsCacheable;
}

prMALError handleGetIndFormat(imStdParms* /*stdParms*/, csSDK_size_t index, imIndFormatRec* indFormatRec) {
    if (!indFormatRec) {
        return imOtherErr;
    }

    const auto& formats = audiobridge::getSupportedFormats();
    if (index >= formats.size()) {
        return imBadFormatIndex;
    }

    const auto& fmt = formats[index];
    indFormatRec->filetype         = static_cast<csSDK_int32>(fmt.fourCC);
    indFormatRec->flags            = xfCanImport | xfIsSound;
    indFormatRec->canWriteTimecode = kPrFalse;
    indFormatRec->canWriteMetaData = kPrFalse;

    std::memset(indFormatRec->FormatName, 0, sizeof(indFormatRec->FormatName));
    std::memset(indFormatRec->FormatShortName, 0, sizeof(indFormatRec->FormatShortName));
    strcpy_s(indFormatRec->FormatName, sizeof(indFormatRec->FormatName), fmt.formatName);
    strcpy_s(indFormatRec->FormatShortName, sizeof(indFormatRec->FormatShortName), fmt.formatShortName);
    audiobridge::writePlatformExtensions(fmt, indFormatRec->PlatformExtension, sizeof(indFormatRec->PlatformExtension));

    return malNoError;
}

prMALError handleOpenFile8(imStdParms* stdParms, imFileRef* fileRefOut, imFileOpenRec8* openRec) {
    if (!stdParms || !fileRefOut || !openRec) {
        return imOtherErr;
    }

    openRec->fileinfo.fileref = *fileRefOut = reinterpret_cast<imFileRef>(imInvalidHandleValue);

    auto& privField = privateDataRef(*openRec);
    bool newlyAllocated = false;
    InstanceHandle handle = reinterpret_cast<InstanceHandle>(privField);
    ImporterInstance* inst = nullptr;

    if (!handle) {
        handle = reinterpret_cast<InstanceHandle>(
            stdParms->piSuites->memFuncs->newHandle(sizeof(ImporterInstance*)));
        if (!handle) {
            return imMemErr;
        }
        stdParms->piSuites->memFuncs->lockHandle(reinterpret_cast<char**>(handle));
        inst = new (std::nothrow) ImporterInstance();
        if (!inst) {
            stdParms->piSuites->memFuncs->unlockHandle(reinterpret_cast<char**>(handle));
            stdParms->piSuites->memFuncs->disposeHandle(reinterpret_cast<PrMemoryHandle>(handle));
            return imMemErr;
        }
        *handle = inst;
        inst->importerID = openRec->inImporterID;
        inst->fileType = openRec->fileinfo.filetype;
        privField = reinterpret_cast<void*>(handle);
        newlyAllocated = true;
    } else {
        stdParms->piSuites->memFuncs->lockHandle(reinterpret_cast<char**>(handle));
        inst = *handle;
    }

    const auto* widePath = reinterpret_cast<const wchar_t*>(openRec->fileinfo.filepath);
    HANDLE openedHandle = INVALID_HANDLE_VALUE;
    const prMALError result = openDecoderOnInstance(inst, widePath, openedHandle);

    if (result == malNoError) {
        inst->fileType = openRec->fileinfo.filetype;
        openRec->fileinfo.fileref = *fileRefOut = reinterpret_cast<imFileRef>(openedHandle);
        // Report approximate open decoder working memory (~256 KB) to Premiere's Memory Manager
        openRec->outExtraMemoryUsage = 256 * 1024;
        stdParms->piSuites->memFuncs->unlockHandle(reinterpret_cast<char**>(handle));
    } else {
        stdParms->piSuites->memFuncs->unlockHandle(reinterpret_cast<char**>(handle));
        if (newlyAllocated) {
            delete inst;
            stdParms->piSuites->memFuncs->disposeHandle(reinterpret_cast<PrMemoryHandle>(handle));
            privField = nullptr;
        }
    }

    return result;
}

prMALError handleQuietFile(imStdParms* stdParms, imFileRef* fileRef, void* privateData) {
    if (privateData) {
        ScopedHandleLock lock(stdParms, privateData);
        ImporterInstance* inst = lock.get();
        if (inst) {
            if (inst->decoder) {
                inst->decoder->close();
                inst->decoder.reset();
            }
            if (inst->fileHandle != INVALID_HANDLE_VALUE && inst->fileHandle != nullptr) {
                CloseHandle(inst->fileHandle);
                inst->fileHandle = INVALID_HANDLE_VALUE;
            }
        }
    }

    if (fileRef) {
        *fileRef = reinterpret_cast<imFileRef>(imInvalidHandleValue);
    }
    return malNoError;
}

prMALError handleCloseFile(imStdParms* stdParms, imFileRef* fileRef, void* privateData) {
    handleQuietFile(stdParms, fileRef, privateData);

    if (privateData && stdParms && stdParms->piSuites && stdParms->piSuites->memFuncs) {
        auto handle = reinterpret_cast<InstanceHandle>(privateData);
        stdParms->piSuites->memFuncs->lockHandle(reinterpret_cast<char**>(handle));
        ImporterInstance* inst = *handle;
        *handle = nullptr;
        stdParms->piSuites->memFuncs->unlockHandle(reinterpret_cast<char**>(handle));
        delete inst;
        stdParms->piSuites->memFuncs->disposeHandle(reinterpret_cast<PrMemoryHandle>(handle));
    }

    return malNoError;
}

prMALError handleGetInfo8(imStdParms* stdParms, imFileAccessRec8* fileAccess, imFileInfoRec8* fileInfo) {
    if (!stdParms || !fileInfo) {
        return imOtherErr;
    }

    // Single primary audio stream per file for consistent behavior across PrPro, AE, and AME
    if (fileInfo->streamIdx > 0) {
        return imBadStreamIndex;
    }

    fileInfo->hasVideo          = kPrFalse;
    fileInfo->hasAudio          = kPrFalse;
    fileInfo->hasDataRate       = kPrFalse;
    fileInfo->streamsAsComp     = kPrFalse;
    fileInfo->alwaysUnquiet     = kPrFalse;
    fileInfo->canProvidePeakData = kPrFalse;
    fileInfo->mayBeGrowing      = kPrFalse;

    auto& privField = privateDataRef(*fileInfo);
    if (!privField) {
        // Fallback if a host ever queries imGetInfo8 before imOpenFile8
        if (!fileAccess || !fileAccess->filepath) {
            return imBadFile;
        }
        if (!audiobridge::ensureFfmpegLoaded()) {
            return imMissingComponent;
        }
        audiobridge::AudioDecoder probe;
        const auto st = probe.openFromPath(reinterpret_cast<const wchar_t*>(fileAccess->filepath));
        if (st != audiobridge::OpenStatus::Ok) {
            return mapOpenStatusToPremiereError(st);
        }
        const auto& info = probe.streamInfo();
        fileInfo->hasAudio            = kPrTrue;
        fileInfo->audInfo.numChannels = info.numChannels;
        fileInfo->audInfo.sampleRate  = static_cast<float>(info.sampleRate);
        fileInfo->audInfo.sampleType  = mapSampleKind(info.sourceSampleKind);
        fileInfo->audDuration         = static_cast<PrAudioSample>(info.totalSamples);
        fileInfo->accessModes         = kRandomAccessImport;
        return malNoError;
    }

    ScopedHandleLock lock(stdParms, privField);
    ImporterInstance* inst = lock.get();
    if (!inst || !inst->hasCachedInfo) {
        return imBadFile;
    }

    const auto& info = inst->cachedInfo;
    if (info.numChannels <= 0 || info.sampleRate <= 0 || info.totalSamples <= 0) {
        return imFileHasNoImportableStreams;
    }

    fileInfo->hasAudio            = kPrTrue;
    fileInfo->audInfo.numChannels = info.numChannels;
    fileInfo->audInfo.sampleRate  = static_cast<float>(info.sampleRate);
    fileInfo->audInfo.sampleType  = mapSampleKind(info.sourceSampleKind);
    fileInfo->audDuration         = static_cast<PrAudioSample>(info.totalSamples);
    fileInfo->accessModes         = kRandomAccessImport;

    return malNoError;
}

prMALError handleGetAudioChannelLayout(
    imStdParms* stdParms,
    imFileRef /*fileRef*/,
    imGetAudioChannelLayoutRec* layoutRec) {
    if (!stdParms || !layoutRec) {
        return imOtherErr;
    }

    void* priv = privateDataRef(*layoutRec);
    if (!priv) {
        return imUnsupported;
    }

    ScopedHandleLock lock(stdParms, priv);
    ImporterInstance* inst = lock.get();
    if (!inst || !inst->hasCachedInfo) {
        return imUnsupported;
    }

    const auto& roles = inst->cachedInfo.channelRoles;
    const size_t maxLabels = std::size(layoutRec->outChannelLabels);
    const size_t count = std::min<size_t>(roles.size(), maxLabels);
    for (size_t i = 0; i < count; ++i) {
        layoutRec->outChannelLabels[i] = mapChannelRole(roles[i]);
    }
    return malNoError;
}

prMALError handleImportAudio7(
    imStdParms* stdParms,
    imFileRef /*fileRef*/,
    imImportAudioRec7* audioRec) {
    if (!stdParms || !audioRec || !audioRec->buffer) {
        return imOtherErr;
    }

    void* priv = privateDataRef(*audioRec);
    if (!priv) {
        return imOtherErr;
    }

    ScopedHandleLock lock(stdParms, priv);
    ImporterInstance* inst = lock.get();
    if (!inst) {
        return imOtherErr;
    }

    // Auto-reopen defensively if called while quieted
    if (!inst->decoder || !inst->decoder->isOpen()) {
        HANDLE reopened = INVALID_HANDLE_VALUE;
        const prMALError reopenErr = openDecoderOnInstance(inst, inst->filePath.c_str(), reopened);
        if (reopenErr != malNoError) {
            return reopenErr;
        }
    }

    const int64_t readCount = inst->decoder->readSamples(
        static_cast<int64_t>(audioRec->position),
        static_cast<uint32_t>(audioRec->size),
        audioRec->buffer);

    return (readCount >= 0) ? malNoError : imDecompressionError;
}

prMALError handleGetMetaData(
    imStdParms* stdParms,
    imFileRef /*fileRef*/,
    imMetaDataRec* metaRec) {
    if (!stdParms || !metaRec) {
        return imOtherErr;
    }

    constexpr csSDK_int32 kFourCC_XMP  = 0x584D5020; // 'XMP '
    constexpr csSDK_int32 kFourCC_XMPM = 0x584D504D; // 'XMPM'
    const csSDK_int32 reqFourCC = fourCCRef(*metaRec);
    if (reqFourCC != kFourCC_XMP && reqFourCC != kFourCC_XMPM) {
        return imNotFoundErr;
    }

    void* priv = privateDataRef(*metaRec);
    if (!priv) {
        return imNotFoundErr;
    }

    ScopedHandleLock lock(stdParms, priv);
    ImporterInstance* inst = lock.get();
    if (!inst || !inst->hasCachedInfo || inst->cachedXmp.empty()) {
        return imNotFoundErr;
    }

    const csSDK_uint32 xmpBytes = static_cast<csSDK_uint32>(inst->cachedXmp.size());
    if (metaRec->buffer == nullptr) {
        metaRec->buffersize = xmpBytes;
        return malNoError;
    }

    if (metaRec->buffersize < xmpBytes) {
        metaRec->buffersize = xmpBytes;
        return imMemErr;
    }

    std::memcpy(metaRec->buffer, inst->cachedXmp.data(), xmpBytes);
    metaRec->buffersize = xmpBytes;
    return malNoError;
}

prMALError handleAnalysis(
    imStdParms* stdParms,
    imFileRef /*fileRef*/,
    imAnalysisRec* analysisRec) {
    if (!stdParms || !analysisRec) {
        return imOtherErr;
    }

    void* priv = privateDataRef(*analysisRec);
    if (!priv) {
        return imUnsupported;
    }

    ScopedHandleLock lock(stdParms, priv);
    ImporterInstance* inst = lock.get();
    if (!inst || !inst->hasCachedInfo || inst->cachedAnalysis.empty()) {
        return imUnsupported;
    }

    const csSDK_int32 requiredSize = static_cast<csSDK_int32>(inst->cachedAnalysis.size() + 1);
    if (analysisRec->buffer == nullptr || analysisRec->buffersize < requiredSize) {
        analysisRec->buffersize = requiredSize;
        return malNoError;
    }

    std::memcpy(analysisRec->buffer, inst->cachedAnalysis.c_str(), static_cast<size_t>(requiredSize));
    return malNoError;
}

prMALError handleGetPeakAudio(
    imStdParms* stdParms,
    imFileRef /*fileRef*/,
    imPeakAudioRec* peakRec) {
    if (!stdParms || !peakRec) {
        return imOtherErr;
    }

    void* priv = privateDataRef(*peakRec);
    if (!priv) {
        return imUnsupported;
    }

    ScopedHandleLock lock(stdParms, priv);
    ImporterInstance* inst = lock.get();
    if (!inst) {
        return imUnsupported;
    }

    if (!inst->decoder || !inst->decoder->isOpen()) {
        HANDLE reopened = INVALID_HANDLE_VALUE;
        const prMALError reopenErr = openDecoderOnInstance(inst, inst->filePath.c_str(), reopened);
        if (reopenErr != malNoError) {
            return reopenErr;
        }
    }

    const bool ok = inst->decoder->computePeaks(
        static_cast<int64_t>(peakRec->inPosition),
        peakRec->inSampleRate,
        static_cast<uint32_t>(peakRec->inNumSampleFrames),
        peakRec->outMinima,
        peakRec->outMaxima);

    return ok ? malNoError : imDecompressionError;
}

} // namespace

PREMPLUGENTRY DllExport xImportEntry(
    csSDK_int32 selector,
    imStdParms* stdParms,
    void* param1,
    void* param2) {
    try {
        switch (selector) {
            case imInit:
                return handleInit(stdParms, reinterpret_cast<imImportInfoRec*>(param1));

            case imShutdown:
                return malNoError;

            case imGetSupports8:
                return malSupports8;

            case imGetIndFormat:
                return handleGetIndFormat(
                    stdParms,
                    reinterpret_cast<csSDK_size_t>(param1),
                    reinterpret_cast<imIndFormatRec*>(param2));

            case imOpenFile8:
                return handleOpenFile8(
                    stdParms,
                    reinterpret_cast<imFileRef*>(param1),
                    reinterpret_cast<imFileOpenRec8*>(param2));

            case imQuietFile:
                return handleQuietFile(
                    stdParms,
                    reinterpret_cast<imFileRef*>(param1),
                    param2);

            case imCloseFile:
                return handleCloseFile(
                    stdParms,
                    reinterpret_cast<imFileRef*>(param1),
                    param2);

            case imGetInfo8:
                return handleGetInfo8(
                    stdParms,
                    reinterpret_cast<imFileAccessRec8*>(param1),
                    reinterpret_cast<imFileInfoRec8*>(param2));

            case imGetInfo9: {
                auto* info9 = reinterpret_cast<imFileInfoRec9*>(param2);
                if (!info9) {
                    return imOtherErr;
                }
                info9->systemStateFlagMask = 0;
                info9->systemStateFlagsCurrent = 0;
                info9->systemStateSubtypeVersion = 0;
                return handleGetInfo8(
                    stdParms,
                    reinterpret_cast<imFileAccessRec8*>(param1),
                    &info9->info);
            }

            case imGetAudioChannelLayout:
                return handleGetAudioChannelLayout(
                    stdParms,
                    reinterpret_cast<imFileRef>(param1),
                    reinterpret_cast<imGetAudioChannelLayoutRec*>(param2));

            case imImportAudio7:
                return handleImportAudio7(
                    stdParms,
                    reinterpret_cast<imFileRef>(param1),
                    reinterpret_cast<imImportAudioRec7*>(param2));

            case imGetMetaData:
                return handleGetMetaData(
                    stdParms,
                    reinterpret_cast<imFileRef>(param1),
                    reinterpret_cast<imMetaDataRec*>(param2));

            case imAnalysis:
                return handleAnalysis(
                    stdParms,
                    reinterpret_cast<imFileRef>(param1),
                    reinterpret_cast<imAnalysisRec*>(param2));

            case imGetPeakAudio:
                return handleGetPeakAudio(
                    stdParms,
                    reinterpret_cast<imFileRef>(param1),
                    reinterpret_cast<imPeakAudioRec*>(param2));

            case imCreateAsyncImporter:
            case imSetMetaData:
            default:
                return imUnsupported;
        }
    } catch (...) {
        return imOtherErr;
    }
}
