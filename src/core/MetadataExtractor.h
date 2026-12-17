#pragma once

#include <cstdint>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

struct AVFormatContext;
struct AVStream;

namespace audiobridge {

struct AudioStreamInfo;

enum class MarkerKind {
    Chapter,
    Cue,
    Comment
};

struct AudioMarker {
    int64_t startSample = 0;
    int64_t durationSamples = 0;
    std::string name;
    std::string comment;
    MarkerKind kind = MarkerKind::Cue;
};

struct AudioMetadata {
    std::string title;
    std::string artist;
    std::string album;
    std::string albumArtist;
    std::string composer;
    std::string genre;
    std::string date;
    std::string trackNumber;
    std::string discNumber;
    std::string comment;
    std::string copyright;
    std::string bpm;
    std::string isrc;
    std::string encoder;
    std::string replayGainTrack;
    std::string replayGainAlbum;

    std::vector<std::pair<std::string, std::string>> rawTags;
    std::vector<AudioMarker> markers;

    bool hasAnyMetadata() const noexcept {
        return !title.empty() || !artist.empty() || !album.empty() ||
               !albumArtist.empty() || !composer.empty() || !genre.empty() ||
               !date.empty() || !trackNumber.empty() || !comment.empty() ||
               !copyright.empty() || !bpm.empty() || !markers.empty();
    }
};

// Extracts tags (Vorbis Comment / FLAC / ID3v2 / APEv2 / Matroska), chapters,
// and embedded CUESHEET markers from an open FFmpeg format/stream pair.
AudioMetadata extractMetadata(
    const AVFormatContext* fmtCtx,
    const AVStream* audioStream,
    int sampleRate,
    int64_t totalSamples);

// Parses an embedded CUE sheet text (TRACK / TITLE / PERFORMER / INDEX 01 MM:SS:FF)
// into AudioMarker entries measured in samples.
std::vector<AudioMarker> parseCueSheet(
    std::string_view cueText,
    int sampleRate,
    int64_t totalSamples);

// Builds a standards-compliant Adobe XMP packet (UTF-8) including Dublin Core,
// xmpDM audio properties, and xmpDM:Tracks markers (Chapter & Cue tracks)
// readable by Premiere Pro / After Effects / Audition.
std::string buildXmpPacket(
    const AudioMetadata& metadata,
    const AudioStreamInfo& streamInfo);

// Builds a human-readable CRLF-delimited analysis text for Premiere Pro's
// Clip Properties dialog (imAnalysis).
std::string buildAnalysisReport(
    const AudioStreamInfo& streamInfo,
    const AudioMetadata& metadata);

} // namespace audiobridge
