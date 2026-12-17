#include "AudioDecoder.h"
#include "FormatRegistry.h"

#include <algorithm>
#include <cmath>
#include <cstring>

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <libavutil/channel_layout.h>
#include <libavutil/error.h>
#include <libavutil/log.h>
#include <libavutil/mathematics.h>
#include <libavutil/opt.h>
#include <libavutil/samplefmt.h>
#include <libswresample/swresample.h>
}

namespace audiobridge {

namespace {

std::string avErrorToString(int errnum) {
    char buf[AV_ERROR_MAX_STRING_SIZE] = {};
    av_strerror(errnum, buf, sizeof(buf));
    return std::string(buf);
}

ChannelRole avChannelToRole(AVChannel ch) {
    switch (ch) {
        case AV_CHAN_FRONT_LEFT:            return ChannelRole::FrontLeft;
        case AV_CHAN_FRONT_RIGHT:           return ChannelRole::FrontRight;
        case AV_CHAN_FRONT_CENTER:          return ChannelRole::FrontCenter;
        case AV_CHAN_LOW_FREQUENCY:         return ChannelRole::LowFrequency;
        case AV_CHAN_BACK_LEFT:             return ChannelRole::BackLeft;
        case AV_CHAN_BACK_RIGHT:            return ChannelRole::BackRight;
        case AV_CHAN_FRONT_LEFT_OF_CENTER:  return ChannelRole::FrontLeftOfCenter;
        case AV_CHAN_FRONT_RIGHT_OF_CENTER: return ChannelRole::FrontRightOfCenter;
        case AV_CHAN_BACK_CENTER:           return ChannelRole::BackCenter;
        case AV_CHAN_SIDE_LEFT:             return ChannelRole::SideLeft;
        case AV_CHAN_SIDE_RIGHT:            return ChannelRole::SideRight;
        default:                            return ChannelRole::Discrete;
    }
}

SourceSampleKind detectSourceSampleKind(const AVCodecParameters* par, const AVCodecContext* ctx) {
    const AVCodecID id = par->codec_id;
    const bool isLosslessOrPcm =
        id == AV_CODEC_ID_FLAC ||
        id == AV_CODEC_ID_WAVPACK ||
        id == AV_CODEC_ID_APE ||
        id == AV_CODEC_ID_TTA ||
        id == AV_CODEC_ID_TAK ||
        id == AV_CODEC_ID_ALAC ||
        (id >= AV_CODEC_ID_FIRST_AUDIO && id < AV_CODEC_ID_ADPCM_IMA_QT);

    if (!isLosslessOrPcm) {
        return SourceSampleKind::Compressed;
    }

    const int rawBits = (par->bits_per_raw_sample > 0)
                            ? par->bits_per_raw_sample
                            : (ctx && ctx->bits_per_raw_sample > 0 ? ctx->bits_per_raw_sample : par->bits_per_coded_sample);

    const AVSampleFormat fmt = ctx ? ctx->sample_fmt : static_cast<AVSampleFormat>(par->format);
    if (fmt == AV_SAMPLE_FMT_FLT || fmt == AV_SAMPLE_FMT_FLTP) {
        return SourceSampleKind::Float32;
    }
    if (fmt == AV_SAMPLE_FMT_DBL || fmt == AV_SAMPLE_FMT_DBLP) {
        return SourceSampleKind::Float64;
    }
    if (rawBits > 0) {
        if (rawBits <= 8)  return SourceSampleKind::Int8;
        if (rawBits <= 16) return SourceSampleKind::Int16;
        if (rawBits <= 24) return SourceSampleKind::Int24;
        return SourceSampleKind::Int32;
    }
    switch (fmt) {
        case AV_SAMPLE_FMT_U8:
        case AV_SAMPLE_FMT_U8P:  return SourceSampleKind::Int8;
        case AV_SAMPLE_FMT_S16:
        case AV_SAMPLE_FMT_S16P: return SourceSampleKind::Int16;
        case AV_SAMPLE_FMT_S32:
        case AV_SAMPLE_FMT_S32P: return SourceSampleKind::Int32;
        default:                 return SourceSampleKind::Compressed;
    }
}

int detectSourceBits(SourceSampleKind kind, const AVCodecParameters* par, const AVCodecContext* ctx) {
    if (kind == SourceSampleKind::Compressed) {
        return 0;
    }
    if (par->bits_per_raw_sample > 0) return par->bits_per_raw_sample;
    if (ctx && ctx->bits_per_raw_sample > 0) return ctx->bits_per_raw_sample;
    switch (kind) {
        case SourceSampleKind::Int8:    return 8;
        case SourceSampleKind::Int16:   return 16;
        case SourceSampleKind::Int24:   return 24;
        case SourceSampleKind::Int32:   return 32;
        case SourceSampleKind::Float32: return 32;
        case SourceSampleKind::Float64: return 64;
        default:                        return 0;
    }
}

inline float sanitizeSample(float v) noexcept {
    return std::isfinite(v) ? v : 0.0f;
}

} // namespace

AudioDecoder::AudioDecoder() {
    static std::once_flag logInitFlag;
    std::call_once(logInitFlag, []() {
        av_log_set_level(AV_LOG_QUIET);
    });
}

AudioDecoder::~AudioDecoder() {
    close();
}

OpenStatus AudioDecoder::openFromHandle(
    HANDLE fileHandle,
    const wchar_t* widePathHint,
    bool takeHandleOwnership) {
    std::lock_guard<std::mutex> lock(mutex_);
    close();

    if (!io_.attach(fileHandle, takeHandleOwnership)) {
        lastError_ = "Failed to attach Windows file handle to AVIOContext.";
        return OpenStatus::FileOpenFailed;
    }
    return openInternal(widePathHint);
}

OpenStatus AudioDecoder::openFromPath(const wchar_t* widePath) {
    std::lock_guard<std::mutex> lock(mutex_);
    close();

    DWORD winErr = 0;
    if (!io_.open(widePath, &winErr)) {
        lastError_ = "CreateFileW failed with Win32 error " + std::to_string(winErr);
        return OpenStatus::FileOpenFailed;
    }
    return openInternal(widePath);
}

OpenStatus AudioDecoder::openInternal(const wchar_t* widePathHint) {
    fmtCtx_ = avformat_alloc_context();
    if (!fmtCtx_) {
        lastError_ = "avformat_alloc_context failed.";
        close();
        return OpenStatus::BadHeader;
    }

    fmtCtx_->pb = io_.avio();
    fmtCtx_->flags |= AVFMT_FLAG_CUSTOM_IO;

    const std::string utf8Hint = widePathHint ? utf16ToUtf8(widePathHint) : std::string();
    const char* urlHint = utf8Hint.empty() ? nullptr : utf8Hint.c_str();

    int ret = avformat_open_input(&fmtCtx_, urlHint, nullptr, nullptr);
    if (ret < 0) {
        lastError_ = "avformat_open_input failed: " + avErrorToString(ret);
        // On failure, avformat_open_input frees fmtCtx_ (but does not free custom pb).
        fmtCtx_ = nullptr;
        io_.close();
        return OpenStatus::BadHeader;
    }

    ret = avformat_find_stream_info(fmtCtx_, nullptr);
    if (ret < 0) {
        lastError_ = "avformat_find_stream_info failed: " + avErrorToString(ret);
        close();
        return OpenStatus::BadHeader;
    }

    const AVCodec* decoder = nullptr;
    audioStreamIdx_ = av_find_best_stream(fmtCtx_, AVMEDIA_TYPE_AUDIO, -1, -1, &decoder, 0);
    if (audioStreamIdx_ < 0 || !decoder) {
        lastError_ = "No importable audio stream found.";
        close();
        return (audioStreamIdx_ == AVERROR_DECODER_NOT_FOUND)
                   ? OpenStatus::UnsupportedCodec
                   : OpenStatus::NoAudioStream;
    }

    AVStream* stream = fmtCtx_->streams[audioStreamIdx_];
    if (!stream || !stream->codecpar) {
        lastError_ = "Invalid audio stream parameters.";
        close();
        return OpenStatus::BadHeader;
    }

    codecCtx_ = avcodec_alloc_context3(decoder);
    if (!codecCtx_) {
        lastError_ = "avcodec_alloc_context3 failed.";
        close();
        return OpenStatus::DecodeError;
    }

    ret = avcodec_parameters_to_context(codecCtx_, stream->codecpar);
    if (ret < 0) {
        lastError_ = "avcodec_parameters_to_context failed: " + avErrorToString(ret);
        close();
        return OpenStatus::BadHeader;
    }

    codecCtx_->pkt_timebase = stream->time_base;
    // Keep decoding deterministic & lightweight per clip instance (Premiere may open many clips)
    codecCtx_->thread_count = 1;

    ret = avcodec_open2(codecCtx_, decoder, nullptr);
    if (ret < 0) {
        lastError_ = "avcodec_open2 failed: " + avErrorToString(ret);
        close();
        return OpenStatus::UnsupportedCodec;
    }

    if (codecCtx_->sample_rate <= 0 || codecCtx_->ch_layout.nb_channels <= 0) {
        lastError_ = "Invalid sample rate or channel count.";
        close();
        return OpenStatus::UnsupportedAudioFormat;
    }
    if (codecCtx_->ch_layout.nb_channels > kMaxSupportedAudioChannels) {
        lastError_ = "Audio channel count exceeds Premiere maximum (32).";
        close();
        return OpenStatus::UnsupportedAudioFormat;
    }

    // Ensure a valid channel layout exists even for raw/untagged streams
    if (codecCtx_->ch_layout.order == AV_CHANNEL_ORDER_UNSPEC) {
        const int nb = codecCtx_->ch_layout.nb_channels;
        av_channel_layout_uninit(&codecCtx_->ch_layout);
        av_channel_layout_default(&codecCtx_->ch_layout, nb);
    }

    // Configure libswresample to output 32-bit float planar at the native sample rate & channel layout
    ret = swr_alloc_set_opts2(
        &swrCtx_,
        &codecCtx_->ch_layout,
        AV_SAMPLE_FMT_FLTP,
        codecCtx_->sample_rate,
        &codecCtx_->ch_layout,
        codecCtx_->sample_fmt,
        codecCtx_->sample_rate,
        0,
        nullptr);
    if (ret < 0 || !swrCtx_) {
        lastError_ = "swr_alloc_set_opts2 failed: " + avErrorToString(ret);
        close();
        return OpenStatus::UnsupportedAudioFormat;
    }
    ret = swr_init(swrCtx_);
    if (ret < 0) {
        lastError_ = "swr_init failed: " + avErrorToString(ret);
        close();
        return OpenStatus::UnsupportedAudioFormat;
    }

    packet_ = av_packet_alloc();
    frame_ = av_frame_alloc();
    if (!packet_ || !frame_) {
        lastError_ = "Failed to allocate AVPacket/AVFrame.";
        close();
        return OpenStatus::DecodeError;
    }

    // Populate AudioStreamInfo
    info_ = AudioStreamInfo{};
    info_.containerName = (fmtCtx_->iformat && fmtCtx_->iformat->long_name)
                              ? fmtCtx_->iformat->long_name
                              : (fmtCtx_->iformat && fmtCtx_->iformat->name ? fmtCtx_->iformat->name : "Unknown");
    info_.codecName = decoder->name ? decoder->name : "unknown";
    info_.codecLongName = decoder->long_name ? decoder->long_name : info_.codecName;
    info_.sampleRate = codecCtx_->sample_rate;
    info_.numChannels = codecCtx_->ch_layout.nb_channels;
    info_.sourceSampleKind = detectSourceSampleKind(stream->codecpar, codecCtx_);
    info_.sourceBitsPerSample = detectSourceBits(info_.sourceSampleKind, stream->codecpar, codecCtx_);
    info_.bitRate = stream->codecpar->bit_rate > 0 ? stream->codecpar->bit_rate : fmtCtx_->bit_rate;
    info_.fileSizeBytes = io_.fileSize();

    buildChannelLayoutMapping();

    fifo_.assign(static_cast<size_t>(info_.numChannels), {});
    swrScratch_.assign(static_cast<size_t>(info_.numChannels), {});
    clearFifo(0);

    // Probe the first 1-2 audio frames to verify decodability, anchor sample #0's PTS,
    // and calibrate any coarse-timebase PTS quantization bias (e.g., Matroska/WebM 1/1000s Opus).
    const double samplesPerTick = av_q2d(stream->time_base) * static_cast<double>(info_.sampleRate);
    ptsJitterTolerance_ = std::max<int64_t>(2, static_cast<int64_t>(std::ceil(samplesPerTick)) + 2);
    hasBaseSample_ = false;
    hasStreamCursor_ = false;
    expectInitialPaddingAfterZeroSeek_ = false;
    firstFrameBaseSample_ = 0;
    midStreamPtsBias_ = 0;
    streamSampleCursor_ = 0;
    demuxerEof_ = false;
    decoderEof_ = false;

    bool hitEof = false;
    if (!decodeNextFrameToFifo(hitEof)) {
        lastError_ = "Failed to decode initial audio frame.";
        close();
        return OpenStatus::DecodeError;
    }
    if (hitEof && fifo_[0].empty()) {
        lastError_ = "Audio stream contains zero decodable samples.";
        close();
        return OpenStatus::NoAudioStream;
    }

    // For coarse-timebase containers (like Matroska/WebM 1/1000s) with initial_padding,
    // decode Frame 1 as well so decodeNextFrameToFifo calibrates midStreamPtsBias_ immediately.
    if (!hitEof && samplesPerTick > 1.0001 && stream->codecpar->initial_padding > 0) {
        decodeNextFrameToFifo(hitEof);
    }

    computeExactDuration();

    // Extract metadata, chapters, embedded CUE sheet, XMP packet, and Properties text
    metadata_ = extractMetadata(fmtCtx_, stream, info_.sampleRate, info_.totalSamples);
    xmpPacket_ = buildXmpPacket(metadata_, info_);
    analysisReport_ = buildAnalysisReport(info_, metadata_);

    return OpenStatus::Ok;
}

void AudioDecoder::close() {
    // Caller must hold mutex_ (or be in destructor)
    if (frame_) {
        av_frame_free(&frame_);
    }
    if (packet_) {
        av_packet_free(&packet_);
    }
    if (swrCtx_) {
        swr_free(&swrCtx_);
    }
    if (codecCtx_) {
        avcodec_free_context(&codecCtx_);
    }
    if (fmtCtx_) {
        // Custom AVIO is owned by io_, detach before avformat_close_input so FFmpeg doesn't touch it
        fmtCtx_->pb = nullptr;
        avformat_close_input(&fmtCtx_);
    }
    io_.close();

    audioStreamIdx_ = -1;
    hasBaseSample_ = false;
    hasStreamCursor_ = false;
    expectInitialPaddingAfterZeroSeek_ = false;
    firstFrameBaseSample_ = 0;
    midStreamPtsBias_ = 0;
    streamSampleCursor_ = 0;
    ptsJitterTolerance_ = 2;
    demuxerEof_ = false;
    decoderEof_ = false;
    fifo_.clear();
    swrScratch_.clear();
    fifoBaseSample_ = 0;
    fifoReadPos_ = 0;
    nextExpectedSample_ = 0;
}

void AudioDecoder::buildChannelLayoutMapping() {
    const int n = info_.numChannels;
    channelSwizzle_.resize(static_cast<size_t>(n));
    info_.channelRoles.resize(static_cast<size_t>(n), ChannelRole::Discrete);

    char layoutBuf[128] = {};
    if (av_channel_layout_describe(&codecCtx_->ch_layout, layoutBuf, sizeof(layoutBuf)) >= 0) {
        info_.channelLayoutDesc = layoutBuf;
    }

    // Both FFmpeg (decoded FLAC/WavPack/Opus/Vorbis/MKA) and Premiere Pro (PrSDKAudioSuite.h)
    // use SMPTE/WAVE channel order for Stereo (L, R), 5.1 (L, R, C, LFE, Ls, Rs), and 7.1
    // (L, R, C, LFE, BL, BR, SL, SR). Preserve exact native order and expose every channel's
    // semantic role via imGetAudioChannelLayout.
    for (int i = 0; i < n; ++i) {
        const AVChannel ch = av_channel_layout_channel_from_index(&codecCtx_->ch_layout, static_cast<unsigned int>(i));
        info_.channelRoles[static_cast<size_t>(i)] = avChannelToRole(ch);
        channelSwizzle_[static_cast<size_t>(i)] = i;
    }
}

void AudioDecoder::computeExactDuration() {
    const AVStream* stream = fmtCtx_->streams[audioStreamIdx_];
    const AVRational sampleRateBase{1, info_.sampleRate};

    int64_t durationSamples = 0;
    if (stream->duration != AV_NOPTS_VALUE && stream->duration > 0) {
        durationSamples = av_rescale_q(stream->duration, stream->time_base, sampleRateBase);
        // For codecs like Ogg Opus where stream->duration may include initial_padding,
        // note that FFmpeg's ogg/opus demuxer sets stream->duration to total granule samples
        // INCLUDING initial_padding while start_time is 0 and first decoded frame already
        // skipped initial_padding. Subtract initial_padding when codecpar specifies it and
        // codec is Opus (or format is ogg with initial_padding).
        if (stream->codecpar->codec_id == AV_CODEC_ID_OPUS &&
            stream->codecpar->initial_padding > 0 &&
            durationSamples > stream->codecpar->initial_padding) {
            // Check container: for Ogg Opus, stream->duration includes pre-skip only if
            // start_time == 0 and duration == total_granule; for Matroska, duration is
            // already net or approximate. Subtracting initial_padding for Ogg aligns exact length.
            const char* fmtName = (fmtCtx_->iformat && fmtCtx_->iformat->name) ? fmtCtx_->iformat->name : "";
            if (std::strstr(fmtName, "ogg") != nullptr) {
                durationSamples -= stream->codecpar->initial_padding;
            }
        }
    } else if (fmtCtx_->duration != AV_NOPTS_VALUE && fmtCtx_->duration > 0) {
        durationSamples = av_rescale_q(fmtCtx_->duration, AV_TIME_BASE_Q, sampleRateBase);
        if (stream->codecpar->codec_id == AV_CODEC_ID_OPUS &&
            stream->codecpar->initial_padding > 0 &&
            durationSamples > stream->codecpar->initial_padding) {
            durationSamples -= stream->codecpar->initial_padding;
        }
    }

    // Fallback: if container did not report duration, count samples by scanning packets
    if (durationSamples <= 0) {
        int64_t scannedSamples = static_cast<int64_t>(fifo_[0].size());
        AVPacket* scanPkt = av_packet_alloc();
        if (scanPkt) {
            while (av_read_frame(fmtCtx_, scanPkt) >= 0) {
                if (scanPkt->stream_index == audioStreamIdx_) {
                    if (scanPkt->duration > 0) {
                        scannedSamples += av_rescale_q(scanPkt->duration, stream->time_base, sampleRateBase);
                    }
                }
                av_packet_unref(scanPkt);
            }
            av_packet_free(&scanPkt);
        }
        durationSamples = scannedSamples;
        // Rewind back to start and restore initial FIFO state
        av_seek_frame(fmtCtx_, audioStreamIdx_, 0, AVSEEK_FLAG_BACKWARD);
        avcodec_flush_buffers(codecCtx_);
        demuxerEof_ = false;
        decoderEof_ = false;
        hasStreamCursor_ = false;
        expectInitialPaddingAfterZeroSeek_ = (stream->codecpar->initial_padding > 0);
        clearFifo(0);
        bool eof = false;
        decodeNextFrameToFifo(eof);
    }

    if (durationSamples < static_cast<int64_t>(fifo_[0].size())) {
        durationSamples = static_cast<int64_t>(fifo_[0].size());
    }
    info_.totalSamples = durationSamples;
}

int64_t AudioDecoder::ptsToLogicalSample(int64_t pts) const {
    const AVStream* stream = fmtCtx_->streams[audioStreamIdx_];
    const int64_t rawSample = av_rescale_q(pts, stream->time_base, AVRational{1, info_.sampleRate});
    return rawSample - firstFrameBaseSample_;
}

int64_t AudioDecoder::logicalSampleToStreamTs(int64_t sample) const {
    const AVStream* stream = fmtCtx_->streams[audioStreamIdx_];
    const int64_t rawSample = sample + firstFrameBaseSample_;
    return av_rescale_q(rawSample, AVRational{1, info_.sampleRate}, stream->time_base);
}

void AudioDecoder::clearFifo(int64_t newStartSample) {
    for (auto& chBuf : fifo_) {
        chBuf.clear();
    }
    fifoBaseSample_ = newStartSample;
    fifoReadPos_ = 0;
}

void AudioDecoder::compactFifoIfNeeded() {
    if (fifoReadPos_ == 0) return;
    const size_t total = fifo_.empty() ? 0 : fifo_[0].size();
    if (fifoReadPos_ >= total) {
        fifoBaseSample_ += static_cast<int64_t>(total);
        for (auto& chBuf : fifo_) {
            chBuf.clear();
        }
        fifoReadPos_ = 0;
        return;
    }
    // Compact when consumed prefix exceeds 32768 samples or half the buffer
    if (fifoReadPos_ >= 32768 || (fifoReadPos_ > 4096 && fifoReadPos_ * 2 >= total)) {
        const size_t remaining = total - fifoReadPos_;
        for (auto& chBuf : fifo_) {
            std::memmove(chBuf.data(), chBuf.data() + fifoReadPos_, remaining * sizeof(float));
            chBuf.resize(remaining);
        }
        fifoBaseSample_ += static_cast<int64_t>(fifoReadPos_);
        fifoReadPos_ = 0;
    }
}

void AudioDecoder::appendFrameToFifo(const AVFrame* frame, int64_t frameStartSample) {
    const int nbSamples = frame->nb_samples;
    if (nbSamples <= 0) return;

    const int nCh = info_.numChannels;
    if (fifo_[0].empty()) {
        fifoBaseSample_ = frameStartSample;
        fifoReadPos_ = 0;
    }

    // Fast path: decoded frame is already 32-bit float planar
    if (frame->format == AV_SAMPLE_FMT_FLTP) {
        for (int outCh = 0; outCh < nCh; ++outCh) {
            const int srcCh = channelSwizzle_[static_cast<size_t>(outCh)];
            const auto* srcPtr = reinterpret_cast<const float*>(frame->extended_data[srcCh]);
            auto& dst = fifo_[static_cast<size_t>(outCh)];
            const size_t oldSize = dst.size();
            dst.resize(oldSize + static_cast<size_t>(nbSamples));
            for (int i = 0; i < nbSamples; ++i) {
                dst[oldSize + static_cast<size_t>(i)] = sanitizeSample(srcPtr[i]);
            }
        }
        return;
    }

    // General path: convert via libswresample into planar 32-bit float
    std::vector<uint8_t*> outPtrs(static_cast<size_t>(nCh));
    for (int ch = 0; ch < nCh; ++ch) {
        if (swrScratch_[static_cast<size_t>(ch)].size() < static_cast<size_t>(nbSamples)) {
            swrScratch_[static_cast<size_t>(ch)].resize(static_cast<size_t>(nbSamples));
        }
        outPtrs[static_cast<size_t>(ch)] =
            reinterpret_cast<uint8_t*>(swrScratch_[static_cast<size_t>(ch)].data());
    }

    const int converted = swr_convert(
        swrCtx_,
        outPtrs.data(),
        nbSamples,
        const_cast<const uint8_t**>(frame->extended_data),
        nbSamples);

    if (converted <= 0) {
        return;
    }

    for (int outCh = 0; outCh < nCh; ++outCh) {
        const int srcCh = channelSwizzle_[static_cast<size_t>(outCh)];
        const float* srcPtr = swrScratch_[static_cast<size_t>(srcCh)].data();
        auto& dst = fifo_[static_cast<size_t>(outCh)];
        const size_t oldSize = dst.size();
        dst.resize(oldSize + static_cast<size_t>(converted));
        for (int i = 0; i < converted; ++i) {
            dst[oldSize + static_cast<size_t>(i)] = sanitizeSample(srcPtr[i]);
        }
    }
}

bool AudioDecoder::decodeNextFrameToFifo(bool& outHitEof) {
    outHitEof = false;

    while (true) {
        int ret = avcodec_receive_frame(codecCtx_, frame_);
        if (ret == 0) {
            int64_t bestPts = frame_->best_effort_timestamp;
            if (bestPts == AV_NOPTS_VALUE) {
                bestPts = frame_->pts;
            }

            int64_t frameStartSample = 0;
            const AVStream* stream = fmtCtx_->streams[audioStreamIdx_];
            if (!hasBaseSample_) {
                if (bestPts != AV_NOPTS_VALUE) {
                    firstFrameBaseSample_ = av_rescale_q(bestPts, stream->time_base, AVRational{1, info_.sampleRate});
                } else {
                    firstFrameBaseSample_ = 0;
                }
                hasBaseSample_ = true;
                frameStartSample = 0;
                streamSampleCursor_ = frame_->nb_samples;
                hasStreamCursor_ = true;
            } else if (!hasStreamCursor_) {
                // First decoded frame after a seek: anchor streamSampleCursor_ precisely.
                if (expectInitialPaddingAfterZeroSeek_) {
                    // Demuxer rewound to packet 0 without re-attaching AV_PKT_DATA_SKIP_SAMPLES;
                    // true start of this untrimmed frame is -initial_padding.
                    frameStartSample = -static_cast<int64_t>(stream->codecpar->initial_padding);
                    expectInitialPaddingAfterZeroSeek_ = false;
                } else if (bestPts != AV_NOPTS_VALUE) {
                    frameStartSample = ptsToLogicalSample(bestPts) + midStreamPtsBias_;
                } else {
                    frameStartSample = fifoBaseSample_ + static_cast<int64_t>(fifo_[0].size());
                }
                streamSampleCursor_ = frameStartSample + frame_->nb_samples;
                hasStreamCursor_ = true;
            } else {
                // Continuous decode: advance monotonically by decoded sample count unless there
                // is a genuine discontinuity larger than container timebase quantization jitter.
                frameStartSample = streamSampleCursor_;
                if (bestPts != AV_NOPTS_VALUE) {
                    const int64_t ptsSample = ptsToLogicalSample(bestPts);
                    // On initial Frame 1 (immediately after Frame 0), calibrate coarse-timebase bias
                    if (midStreamPtsBias_ == 0 &&
                        ptsJitterTolerance_ > 4 &&
                        stream->codecpar->initial_padding > 0 &&
                        streamSampleCursor_ == static_cast<int64_t>(fifo_[0].size()) &&
                        std::llabs(streamSampleCursor_ - ptsSample) <= ptsJitterTolerance_) {
                        midStreamPtsBias_ = streamSampleCursor_ - ptsSample;
                    } else if (std::llabs((ptsSample + midStreamPtsBias_) - streamSampleCursor_) > ptsJitterTolerance_) {
                        frameStartSample = ptsSample + midStreamPtsBias_;
                    }
                }
                streamSampleCursor_ = frameStartSample + frame_->nb_samples;
            }

            appendFrameToFifo(frame_, frameStartSample);
            av_frame_unref(frame_);
            return true;
        }

        if (ret == AVERROR_EOF) {
            decoderEof_ = true;
            outHitEof = true;
            return true;
        }

        if (ret != AVERROR(EAGAIN)) {
            lastError_ = "avcodec_receive_frame failed: " + avErrorToString(ret);
            return false;
        }

        // Need more packets from demuxer
        if (demuxerEof_) {
            avcodec_send_packet(codecCtx_, nullptr);
            continue;
        }

        bool sentPacket = false;
        while (!sentPacket) {
            ret = av_read_frame(fmtCtx_, packet_);
            if (ret == AVERROR_EOF) {
                demuxerEof_ = true;
                avcodec_send_packet(codecCtx_, nullptr);
                sentPacket = true;
                break;
            }
            if (ret < 0) {
                lastError_ = "av_read_frame failed: " + avErrorToString(ret);
                return false;
            }

            if (packet_->stream_index != audioStreamIdx_) {
                av_packet_unref(packet_);
                continue;
            }

            if (expectInitialPaddingAfterZeroSeek_) {
                // Check if demuxer DID attach AV_PKT_DATA_SKIP_SAMPLES on packet 0; if so,
                // FFmpeg will trim initial_padding itself and frame 0 starts at 0.
                if (av_packet_get_side_data(packet_, AV_PKT_DATA_SKIP_SAMPLES, nullptr) != nullptr) {
                    expectInitialPaddingAfterZeroSeek_ = false;
                }
            }

            ret = avcodec_send_packet(codecCtx_, packet_);
            av_packet_unref(packet_);
            if (ret < 0 && ret != AVERROR(EAGAIN)) {
                // Tolerate occasional recoverable packet errors in lossy streams
                if (ret == AVERROR_INVALIDDATA) {
                    continue;
                }
                lastError_ = "avcodec_send_packet failed: " + avErrorToString(ret);
                return false;
            }
            sentPacket = true;
        }
    }
}

bool AudioDecoder::seekToSample(int64_t targetSample) {
    if (targetSample < 0) {
        targetSample = 0;
    }

    // Use a generous preroll margin so MDCT codecs (Opus/Vorbis) converge completely and
    // Ogg containers never land on a truncated final EOS page with ambiguous start granulepos.
    const char* fmtName = (fmtCtx_->iformat && fmtCtx_->iformat->name) ? fmtCtx_->iformat->name : "";
    const bool isOgg = (std::strstr(fmtName, "ogg") != nullptr);
    const int64_t preroll = isOgg
        ? std::max<int64_t>(16384, static_cast<int64_t>(info_.sampleRate))
        : std::max<int64_t>(8192, static_cast<int64_t>(info_.sampleRate) / 4);
    const int64_t candidates[2] = {
        std::max<int64_t>(0, targetSample - preroll),
        0
    };
    const int numAttempts = (candidates[0] > 0) ? 2 : 1;

    const AVStream* stream = fmtCtx_->streams[audioStreamIdx_];

    for (int attempt = 0; attempt < numAttempts; ++attempt) {
        const int64_t seekSample = candidates[attempt];
        const int64_t seekTs = logicalSampleToStreamTs(seekSample);

        int ret = av_seek_frame(fmtCtx_, audioStreamIdx_, seekTs, AVSEEK_FLAG_BACKWARD);
        if (ret < 0 && seekSample == 0) {
            // Hard fallback for containers that prefer byte-level rewind on sample 0
            ret = avformat_seek_file(fmtCtx_, audioStreamIdx_, INT64_MIN, 0, INT64_MAX, AVSEEK_FLAG_BACKWARD);
        }
        if (ret < 0) {
            if (attempt + 1 < numAttempts) continue;
            lastError_ = "av_seek_frame failed: " + avErrorToString(ret);
            return false;
        }

        avcodec_flush_buffers(codecCtx_);
        demuxerEof_ = false;
        decoderEof_ = false;
        hasStreamCursor_ = false;
        expectInitialPaddingAfterZeroSeek_ = (seekSample == 0 && stream->codecpar->initial_padding > 0);
        clearFifo(seekSample);

        // Decode until we get the first frame after seek so we know the true landed timestamp
        bool hitEof = false;
        if (!decodeNextFrameToFifo(hitEof)) {
            return false;
        }
        if (hitEof && fifo_[0].empty()) {
            // Target is at or beyond EOF
            clearFifo(targetSample);
            return true;
        }

        const int64_t landedSample = fifoBaseSample_;
        if (landedSample > targetSample && attempt + 1 < numAttempts) {
            // Demuxer jumped past targetSample; retry from sample 0
            continue;
        }

        // Advance frame-by-frame until fifo covers targetSample
        while (!decoderEof_) {
            const int64_t fifoEnd = fifoBaseSample_ + static_cast<int64_t>(fifo_[0].size());
            if (fifoEnd > targetSample) {
                break;
            }
            // Discard frames strictly before targetSample to keep memory bounded
            clearFifo(fifoEnd);
            if (!decodeNextFrameToFifo(hitEof)) {
                return false;
            }
            if (hitEof) {
                break;
            }
        }

        // Position fifoReadPos_ exactly at targetSample
        const int64_t fifoEnd = fifoBaseSample_ + static_cast<int64_t>(fifo_[0].size());
        if (targetSample >= fifoBaseSample_ && targetSample < fifoEnd) {
            fifoReadPos_ = static_cast<size_t>(targetSample - fifoBaseSample_);
            compactFifoIfNeeded();
        } else {
            // Either landed slightly after target (rare broken container) or hit EOF
            clearFifo(targetSample);
        }
        return true;
    }

    return false;
}

int64_t AudioDecoder::readSamples(int64_t startSample, uint32_t numSamples, float* const* outBuffers) {
    std::lock_guard<std::mutex> lock(mutex_);

    if (!isOpen() || !outBuffers) {
        return -1;
    }
    const int nCh = info_.numChannels;
    if (numSamples == 0) {
        return 0;
    }
    for (int ch = 0; ch < nCh; ++ch) {
        if (!outBuffers[ch]) {
            return -1;
        }
    }

    // Negative startSample means sequential read continuing from previous end
    const int64_t targetSample = (startSample < 0) ? nextExpectedSample_ : startSample;

    const int64_t fifoCurrentSample = fifoBaseSample_ + static_cast<int64_t>(fifoReadPos_);
    const int64_t fifoEndSample = fifoBaseSample_ + static_cast<int64_t>(fifo_[0].size());

    if (targetSample >= fifoBaseSample_ && targetSample < fifoEndSample) {
        // Target is already inside our FIFO (contiguous or small backward/forward reuse!)
        fifoReadPos_ = static_cast<size_t>(targetSample - fifoBaseSample_);
    } else if (targetSample == fifoCurrentSample) {
        // Exact contiguous continuation at empty FIFO boundary
    } else if (targetSample > fifoEndSample &&
               (targetSample - fifoEndSample) <= std::max<int64_t>(16384, info_.sampleRate / 2) &&
               !decoderEof_) {
        // Small forward skip: decode forward rather than seeking (faster & exact)
        while (!decoderEof_) {
            const int64_t curEnd = fifoBaseSample_ + static_cast<int64_t>(fifo_[0].size());
            if (curEnd > targetSample) {
                break;
            }
            clearFifo(curEnd);
            bool hitEof = false;
            if (!decodeNextFrameToFifo(hitEof)) {
                return -1;
            }
            if (hitEof) break;
        }
        const int64_t curEnd = fifoBaseSample_ + static_cast<int64_t>(fifo_[0].size());
        if (targetSample >= fifoBaseSample_ && targetSample < curEnd) {
            fifoReadPos_ = static_cast<size_t>(targetSample - fifoBaseSample_);
        } else {
            clearFifo(targetSample);
        }
    } else {
        // Backward seek or large forward jump
        if (!seekToSample(targetSample)) {
            // Zero-fill on error to avoid garbage output
            for (int ch = 0; ch < nCh; ++ch) {
                std::memset(outBuffers[ch], 0, numSamples * sizeof(float));
            }
            return -1;
        }
    }

    uint32_t delivered = 0;
    while (delivered < numSamples) {
        const size_t available = fifo_[0].size() - fifoReadPos_;
        if (available > 0) {
            const uint32_t toCopy = static_cast<uint32_t>(
                std::min<size_t>(available, static_cast<size_t>(numSamples - delivered)));
            for (int ch = 0; ch < nCh; ++ch) {
                std::memcpy(
                    outBuffers[ch] + delivered,
                    fifo_[static_cast<size_t>(ch)].data() + fifoReadPos_,
                    toCopy * sizeof(float));
            }
            fifoReadPos_ += toCopy;
            delivered += toCopy;
            compactFifoIfNeeded();
            continue;
        }

        if (decoderEof_) {
            break;
        }

        bool hitEof = false;
        if (!decodeNextFrameToFifo(hitEof)) {
            // Zero-fill unread tail before returning error
            for (int ch = 0; ch < nCh; ++ch) {
                std::memset(outBuffers[ch] + delivered, 0, (numSamples - delivered) * sizeof(float));
            }
            return -1;
        }
        if (hitEof && (fifo_[0].size() == fifoReadPos_)) {
            break;
        }
    }

    // Zero-fill any requested tail beyond EOF so Premiere never sees uninitialized memory
    if (delivered < numSamples) {
        for (int ch = 0; ch < nCh; ++ch) {
            std::memset(outBuffers[ch] + delivered, 0, (numSamples - delivered) * sizeof(float));
        }
    }

    nextExpectedSample_ = targetSample + static_cast<int64_t>(delivered);
    return static_cast<int64_t>(delivered);
}

bool AudioDecoder::computePeaks(
    int64_t startSample,
    float peakSampleRate,
    uint32_t numPeakFrames,
    float* const* outMinima,
    float* const* outMaxima) {
    if (!isOpen() || peakSampleRate <= 0.0f || numPeakFrames == 0 || !outMinima || !outMaxima) {
        return false;
    }

    const int nCh = info_.numChannels;
    const double samplesPerPeak = static_cast<double>(info_.sampleRate) / static_cast<double>(peakSampleRate);
    if (samplesPerPeak <= 0.0) {
        return false;
    }

    for (int ch = 0; ch < nCh; ++ch) {
        if (!outMinima[ch] || !outMaxima[ch]) return false;
        std::memset(outMinima[ch], 0, numPeakFrames * sizeof(float));
        std::memset(outMaxima[ch], 0, numPeakFrames * sizeof(float));
    }

    constexpr uint32_t kChunkSize = 8192;
    std::vector<std::vector<float>> chunk(static_cast<size_t>(nCh), std::vector<float>(kChunkSize));
    std::vector<float*> chunkPtrs(static_cast<size_t>(nCh));
    for (int ch = 0; ch < nCh; ++ch) {
        chunkPtrs[static_cast<size_t>(ch)] = chunk[static_cast<size_t>(ch)].data();
    }

    const int64_t totalNeeded = static_cast<int64_t>(std::ceil(samplesPerPeak * numPeakFrames));
    int64_t offset = 0;
    while (offset < totalNeeded) {
        const uint32_t toRead = static_cast<uint32_t>(
            std::min<int64_t>(kChunkSize, totalNeeded - offset));
        const int64_t got = readSamples(startSample + offset, toRead, chunkPtrs.data());
        if (got < 0) {
            return false;
        }
        if (got == 0) {
            break;
        }

        for (int64_t i = 0; i < got; ++i) {
            const uint32_t bucket = static_cast<uint32_t>(
                static_cast<double>(offset + i) / samplesPerPeak);
            if (bucket >= numPeakFrames) break;
            for (int ch = 0; ch < nCh; ++ch) {
                const float s = chunk[static_cast<size_t>(ch)][static_cast<size_t>(i)];
                if (s < outMinima[ch][bucket]) outMinima[ch][bucket] = s;
                if (s > outMaxima[ch][bucket]) outMaxima[ch][bucket] = s;
            }
        }
        offset += got;
    }
    return true;
}

} // namespace audiobridge
