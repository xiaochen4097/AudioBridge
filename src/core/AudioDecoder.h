#pragma once

#include "MetadataExtractor.h"
#include "WinHandleIO.h"

#include <cstdint>
#include <mutex>
#include <string>
#include <vector>

struct AVCodecContext;
struct AVFormatContext;
struct AVFrame;
struct AVPacket;
struct SwrContext;

namespace audiobridge {

constexpr int kMaxSupportedAudioChannels = 32;

enum class SourceSampleKind {
    Int8,
    Int16,
    Int24,
    Int32,
    Float32,
    Float64,
    Compressed
};

enum class ChannelRole {
    Discrete,
    FrontLeft,
    FrontRight,
    FrontCenter,
    LowFrequency,
    BackLeft,
    BackRight,
    FrontLeftOfCenter,
    FrontRightOfCenter,
    BackCenter,
    SideLeft,
    SideRight
};

struct AudioStreamInfo {
    std::string containerName;
    std::string codecName;
    std::string codecLongName;
    int sampleRate = 0;
    int numChannels = 0;
    int sourceBitsPerSample = 0;
    SourceSampleKind sourceSampleKind = SourceSampleKind::Compressed;
    int64_t totalSamples = 0;
    int64_t bitRate = 0;
    int64_t fileSizeBytes = 0;
    std::string channelLayoutDesc;
    std::vector<ChannelRole> channelRoles; // size == numChannels, matching FFmpeg/Premiere SMPTE order
};

enum class OpenStatus {
    Ok,
    FileOpenFailed,
    BadHeader,
    NoAudioStream,
    UnsupportedCodec,
    UnsupportedAudioFormat,
    DecodeError
};

// Thread-safe FFmpeg audio decoder providing 32-bit float planar samples,
// sample-accurate seeking, contiguous buffered streaming, multi-channel mapping,
// peak computation, and metadata/XMP extraction.
class AudioDecoder {
public:
    AudioDecoder();
    ~AudioDecoder();

    AudioDecoder(const AudioDecoder&) = delete;
    AudioDecoder& operator=(const AudioDecoder&) = delete;

    // Opens audio from an existing Windows HANDLE (e.g. owned by Premiere imOpenFile8).
    // Does not close fileHandle unless takeHandleOwnership == true.
    OpenStatus openFromHandle(
        HANDLE fileHandle,
        const wchar_t* widePathHint,
        bool takeHandleOwnership = false);

    // Convenience: opens directly from a UTF-16 Windows file path (owns handle).
    OpenStatus openFromPath(const wchar_t* widePath);

    // Releases FFmpeg contexts and I/O (safe to call on imQuietFile / imCloseFile).
    void close();

    bool isOpen() const noexcept { return fmtCtx_ != nullptr && codecCtx_ != nullptr; }

    const AudioStreamInfo& streamInfo() const noexcept { return info_; }
    const AudioMetadata& metadata() const noexcept { return metadata_; }
    const std::string& xmpPacket() const noexcept { return xmpPacket_; }
    const std::string& analysisReport() const noexcept { return analysisReport_; }
    const std::string& lastError() const noexcept { return lastError_; }

    // Reads `numSamples` frames into uninterleaved 32-bit float buffers:
    //   outBuffers[ch][0 .. numSamples-1], for ch in [0 .. numChannels-1].
    //
    // - If `startSample < 0`: sequential read continuing from the previous read's end.
    // - If `startSample >= 0`: sample-accurate read starting at `startSample`.
    // - Any samples requested past EOF are cleanly zero-filled (0.0f).
    // - Non-finite decoded floats (NaN/Inf) are sanitized to 0.0f.
    // - Returns the number of actual audio samples read before EOF (<= numSamples),
    //   or -1 on fatal decode error.
    int64_t readSamples(int64_t startSample, uint32_t numSamples, float* const* outBuffers);

    // Computes min/max peak values per channel for `numPeakFrames` buckets at `peakSampleRate`
    // starting from `startSample` (in native audio sample frames).
    bool computePeaks(
        int64_t startSample,
        float peakSampleRate,
        uint32_t numPeakFrames,
        float* const* outMinima,
        float* const* outMaxima);

private:
    OpenStatus openInternal(const wchar_t* widePathHint);
    void buildChannelLayoutMapping();
    void computeExactDuration();
    int64_t ptsToLogicalSample(int64_t pts) const;
    int64_t logicalSampleToStreamTs(int64_t sample) const;

    bool seekToSample(int64_t targetSample);
    bool decodeNextFrameToFifo(bool& outHitEof);
    void appendFrameToFifo(const AVFrame* frame, int64_t frameStartSample);
    void clearFifo(int64_t newStartSample);
    void compactFifoIfNeeded();

    mutable std::mutex mutex_;

    WinHandleIO io_;
    AVFormatContext* fmtCtx_ = nullptr;
    AVCodecContext* codecCtx_ = nullptr;
    SwrContext* swrCtx_ = nullptr;
    AVPacket* packet_ = nullptr;
    AVFrame* frame_ = nullptr;

    int audioStreamIdx_ = -1;
    int64_t firstFrameBaseSample_ = 0;
    int64_t midStreamPtsBias_ = 0;
    int64_t streamSampleCursor_ = 0;
    int64_t ptsJitterTolerance_ = 2;
    bool hasBaseSample_ = false;
    bool hasStreamCursor_ = false;
    bool expectInitialPaddingAfterZeroSeek_ = false;
    bool demuxerEof_ = false;
    bool decoderEof_ = false;

    // Channel swizzle map: outputChannel[outCh] = ffmpegDecodedChannel[channelSwizzle_[outCh]]
    std::vector<int> channelSwizzle_;

    // Planar residual FIFO buffer: fifo_[outCh] holds decoded float samples
    std::vector<std::vector<float>> fifo_;
    int64_t fifoBaseSample_ = 0; // Logical sample index of fifo_[ch][0]
    size_t fifoReadPos_ = 0;     // Offset into fifo_[ch] of next unread sample
    int64_t nextExpectedSample_ = 0;

    // Scratch planar float buffer for SwrContext conversion
    std::vector<std::vector<float>> swrScratch_;

    AudioStreamInfo info_;
    AudioMetadata metadata_;
    std::string xmpPacket_;
    std::string analysisReport_;
    std::string lastError_;
};

} // namespace audiobridge
