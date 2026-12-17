#include "MetadataExtractor.h"
#include "AudioDecoder.h"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <iomanip>
#include <sstream>

extern "C" {
#include <libavformat/avformat.h>
#include <libavutil/dict.h>
#include <libavutil/mathematics.h>
}

namespace audiobridge {

namespace {

std::string toLowerAscii(std::string_view s) {
    std::string out;
    out.reserve(s.size());
    for (char c : s) {
        out.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(c))));
    }
    return out;
}

std::string_view trimWhitespace(std::string_view s) {
    while (!s.empty() && std::isspace(static_cast<unsigned char>(s.front()))) {
        s.remove_prefix(1);
    }
    while (!s.empty() && std::isspace(static_cast<unsigned char>(s.back()))) {
        s.remove_suffix(1);
    }
    return s;
}

std::string unquoteCueValue(std::string_view s) {
    s = trimWhitespace(s);
    if (s.size() >= 2 && s.front() == '"' && s.back() == '"') {
        s.remove_prefix(1);
        s.remove_suffix(1);
    }
    return std::string(s);
}

// Parses MM:SS:FF (where FF is 0..74 CD frames at 75 fps) into sample index.
bool parseCueTimestamp(std::string_view ts, int sampleRate, int64_t& outSample) {
    ts = trimWhitespace(ts);
    const size_t c1 = ts.find(':');
    if (c1 == std::string_view::npos) return false;
    const size_t c2 = ts.find(':', c1 + 1);
    if (c2 == std::string_view::npos) return false;

    auto parseInt = [](std::string_view part, int64_t& val) -> bool {
        if (part.empty()) return false;
        int64_t acc = 0;
        for (char ch : part) {
            if (ch < '0' || ch > '9') return false;
            acc = acc * 10 + (ch - '0');
            if (acc > 1000000000LL) return false;
        }
        val = acc;
        return true;
    };

    int64_t mins = 0, secs = 0, frames = 0;
    if (!parseInt(ts.substr(0, c1), mins)) return false;
    if (!parseInt(ts.substr(c1 + 1, c2 - c1 - 1), secs)) return false;
    if (!parseInt(ts.substr(c2 + 1), frames)) return false;
    if (secs >= 60 || frames >= 75 || sampleRate <= 0) return false;

    // Exact rational: ((mins * 60 + secs) * 75 + frames) / 75 seconds * sampleRate
    const int64_t totalCdFrames = (mins * 60 + secs) * 75 + frames;
    outSample = av_rescale_rnd(totalCdFrames, sampleRate, 75, AV_ROUND_NEAR_INF);
    return true;
}

std::string xmlEscape(std::string_view input) {
    std::string out;
    out.reserve(input.size() + 16);
    for (unsigned char ch : input) {
        // Strip XML 1.0 illegal control chars except TAB, LF, CR
        if (ch < 0x20 && ch != '\t' && ch != '\n' && ch != '\r') {
            continue;
        }
        switch (ch) {
            case '&':  out += "&amp;";  break;
            case '<':  out += "&lt;";   break;
            case '>':  out += "&gt;";   break;
            case '"':  out += "&quot;"; break;
            case '\'': out += "&apos;"; break;
            default:   out.push_back(static_cast<char>(ch)); break;
        }
    }
    return out;
}

bool parsePositiveDouble(const std::string& text, double& outVal) {
    if (text.empty()) return false;
    char* endPtr = nullptr;
    const double val = std::strtod(text.c_str(), &endPtr);
    if (endPtr == text.c_str() || !std::isfinite(val) || val <= 0.0) {
        return false;
    }
    outVal = val;
    return true;
}

void ingestDictionary(
    const AVDictionary* dict,
    AudioMetadata& meta,
    std::string& outCueSheet) {
    if (!dict) return;

    const AVDictionaryEntry* tag = nullptr;
    while ((tag = av_dict_get(dict, "", tag, AV_DICT_IGNORE_SUFFIX)) != nullptr) {
        if (!tag->key || !tag->value) continue;
        const std::string key(tag->key);
        const std::string val(tag->value);
        if (val.empty()) continue;

        const std::string lowerKey = toLowerAscii(key);

        if (lowerKey == "cuesheet" || lowerKey == "cue") {
            if (outCueSheet.empty()) {
                outCueSheet = val;
            }
            continue; // Do not flood rawTags with full CUE sheet blob
        }

        // Preserve unique raw tag (prefer first seen; format tags before stream tags)
        bool duplicate = false;
        for (const auto& existing : meta.rawTags) {
            if (toLowerAscii(existing.first) == lowerKey) {
                duplicate = true;
                break;
            }
        }
        if (!duplicate) {
            meta.rawTags.emplace_back(key, val);
        }

        auto setIfEmpty = [&](std::string& dst) {
            if (dst.empty()) dst = val;
        };

        if (lowerKey == "title" || lowerKey == "tit2") {
            setIfEmpty(meta.title);
        } else if (lowerKey == "artist" || lowerKey == "tpe1" || lowerKey == "performer") {
            setIfEmpty(meta.artist);
        } else if (lowerKey == "album" || lowerKey == "talb") {
            setIfEmpty(meta.album);
        } else if (lowerKey == "album_artist" || lowerKey == "albumartist" || lowerKey == "tpe2") {
            setIfEmpty(meta.albumArtist);
        } else if (lowerKey == "composer" || lowerKey == "tcom") {
            setIfEmpty(meta.composer);
        } else if (lowerKey == "genre" || lowerKey == "tcon") {
            setIfEmpty(meta.genre);
        } else if (lowerKey == "date" || lowerKey == "year" || lowerKey == "tyer" || lowerKey == "tdrc") {
            setIfEmpty(meta.date);
        } else if (lowerKey == "track" || lowerKey == "tracknumber" || lowerKey == "trck") {
            setIfEmpty(meta.trackNumber);
        } else if (lowerKey == "disc" || lowerKey == "discnumber" || lowerKey == "tpos") {
            setIfEmpty(meta.discNumber);
        } else if (lowerKey == "comment" || lowerKey == "description" || lowerKey == "comm") {
            setIfEmpty(meta.comment);
        } else if (lowerKey == "copyright" || lowerKey == "tcop") {
            setIfEmpty(meta.copyright);
        } else if (lowerKey == "bpm" || lowerKey == "tbpm" || lowerKey == "tempo") {
            setIfEmpty(meta.bpm);
        } else if (lowerKey == "isrc" || lowerKey == "tsrc") {
            setIfEmpty(meta.isrc);
        } else if (lowerKey == "encoder" || lowerKey == "encoded_by" || lowerKey == "tsse") {
            setIfEmpty(meta.encoder);
        } else if (lowerKey == "replaygain_track_gain") {
            setIfEmpty(meta.replayGainTrack);
        } else if (lowerKey == "replaygain_album_gain") {
            setIfEmpty(meta.replayGainAlbum);
        }
    }
}

std::string formatDuration(int64_t totalSamples, int sampleRate) {
    if (totalSamples <= 0 || sampleRate <= 0) {
        return "00:00:00.000";
    }
    const double totalSec = static_cast<double>(totalSamples) / static_cast<double>(sampleRate);
    const int64_t wholeMs = static_cast<int64_t>(std::llround(totalSec * 1000.0));
    const int64_t ms = wholeMs % 1000;
    const int64_t totalS = wholeMs / 1000;
    const int64_t s = totalS % 60;
    const int64_t m = (totalS / 60) % 60;
    const int64_t h = totalS / 3600;

    char buf[64];
    std::snprintf(buf, sizeof(buf), "%02lld:%02lld:%02lld.%03lld",
                  static_cast<long long>(h),
                  static_cast<long long>(m),
                  static_cast<long long>(s),
                  static_cast<long long>(ms));
    return std::string(buf);
}

const char* xmpSampleTypeString(SourceSampleKind kind) {
    switch (kind) {
        case SourceSampleKind::Int8:       return "8Int";
        case SourceSampleKind::Int16:      return "16Int";
        case SourceSampleKind::Int24:      return "24Int";
        case SourceSampleKind::Int32:      return "32Int";
        case SourceSampleKind::Float32:    return "32Float";
        case SourceSampleKind::Float64:    return "32Float";
        case SourceSampleKind::Compressed: return "Compressed";
    }
    return "Compressed";
}

const char* xmpChannelTypeString(int numChannels) {
    switch (numChannels) {
        case 1:  return "Mono";
        case 2:  return "Stereo";
        case 6:  return "5.1";
        case 8:  return "7.1";
        default: return "Other";
    }
}

} // namespace

std::vector<AudioMarker> parseCueSheet(
    std::string_view cueText,
    int sampleRate,
    int64_t totalSamples) {
    std::vector<AudioMarker> markers;
    if (cueText.empty() || sampleRate <= 0) {
        return markers;
    }

    // Strip optional UTF-8 BOM
    if (cueText.size() >= 3 &&
        static_cast<unsigned char>(cueText[0]) == 0xEF &&
        static_cast<unsigned char>(cueText[1]) == 0xBB &&
        static_cast<unsigned char>(cueText[2]) == 0xBF) {
        cueText.remove_prefix(3);
    }

    struct CueTrack {
        int trackNumber = 0;
        std::string title;
        std::string performer;
        std::string remComment;
        bool hasIndex01 = false;
        int64_t index01Sample = 0;
        bool hasIndex00 = false;
        int64_t index00Sample = 0;
    };

    std::string globalPerformer;
    std::vector<CueTrack> tracks;
    CueTrack* currentTrack = nullptr;

    size_t lineStart = 0;
    while (lineStart < cueText.size()) {
        size_t lineEnd = cueText.find('\n', lineStart);
        if (lineEnd == std::string_view::npos) {
            lineEnd = cueText.size();
        }
        std::string_view line = cueText.substr(lineStart, lineEnd - lineStart);
        if (!line.empty() && line.back() == '\r') {
            line.remove_suffix(1);
        }
        line = trimWhitespace(line);
        lineStart = (lineEnd < cueText.size()) ? (lineEnd + 1) : cueText.size();

        if (line.empty()) continue;

        // Split first token (keyword)
        size_t sp = 0;
        while (sp < line.size() && !std::isspace(static_cast<unsigned char>(line[sp]))) {
            ++sp;
        }
        const std::string keyword = toLowerAscii(line.substr(0, sp));
        std::string_view rest = trimWhitespace(line.substr(sp));

        if (keyword == "track") {
            size_t sp2 = 0;
            while (sp2 < rest.size() && !std::isspace(static_cast<unsigned char>(rest[sp2]))) {
                ++sp2;
            }
            const std::string numStr(rest.substr(0, sp2));
            CueTrack t;
            t.trackNumber = std::atoi(numStr.c_str());
            tracks.push_back(std::move(t));
            currentTrack = &tracks.back();
        } else if (keyword == "title") {
            if (currentTrack) {
                currentTrack->title = unquoteCueValue(rest);
            }
        } else if (keyword == "performer") {
            const std::string perf = unquoteCueValue(rest);
            if (currentTrack) {
                currentTrack->performer = perf;
            } else {
                globalPerformer = perf;
            }
        } else if (keyword == "rem") {
            if (currentTrack && !rest.empty()) {
                if (!currentTrack->remComment.empty()) {
                    currentTrack->remComment += "; ";
                }
                currentTrack->remComment += std::string(rest);
            }
        } else if (keyword == "index" && currentTrack) {
            size_t sp2 = 0;
            while (sp2 < rest.size() && !std::isspace(static_cast<unsigned char>(rest[sp2]))) {
                ++sp2;
            }
            const std::string_view idxNum = rest.substr(0, sp2);
            const std::string_view timePart = trimWhitespace(rest.substr(sp2));
            int64_t sample = 0;
            if (parseCueTimestamp(timePart, sampleRate, sample)) {
                if (idxNum == "01" || idxNum == "1") {
                    currentTrack->hasIndex01 = true;
                    currentTrack->index01Sample = sample;
                } else if (idxNum == "00" || idxNum == "0") {
                    currentTrack->hasIndex00 = true;
                    currentTrack->index00Sample = sample;
                }
            }
        }
    }

    for (const auto& t : tracks) {
        if (!t.hasIndex01 && !t.hasIndex00) continue;
        AudioMarker m;
        m.kind = MarkerKind::Cue;
        m.startSample = t.hasIndex01 ? t.index01Sample : t.index00Sample;
        if (totalSamples > 0 && m.startSample > totalSamples) {
            m.startSample = totalSamples;
        }
        if (!t.title.empty()) {
            if (t.trackNumber > 0) {
                char prefix[16];
                std::snprintf(prefix, sizeof(prefix), "%02d. ", t.trackNumber);
                m.name = std::string(prefix) + t.title;
            } else {
                m.name = t.title;
            }
        } else if (t.trackNumber > 0) {
            char fallback[32];
            std::snprintf(fallback, sizeof(fallback), "Track %02d", t.trackNumber);
            m.name = fallback;
        } else {
            m.name = "Cue";
        }

        const std::string& perf = !t.performer.empty() ? t.performer : globalPerformer;
        if (!perf.empty() && !t.remComment.empty()) {
            m.comment = perf + " | " + t.remComment;
        } else if (!perf.empty()) {
            m.comment = perf;
        } else {
            m.comment = t.remComment;
        }
        markers.push_back(std::move(m));
    }

    // Sort by startSample and compute track durations
    std::stable_sort(markers.begin(), markers.end(), [](const AudioMarker& a, const AudioMarker& b) {
        return a.startSample < b.startSample;
    });
    for (size_t i = 0; i < markers.size(); ++i) {
        const int64_t nextStart = (i + 1 < markers.size()) ? markers[i + 1].startSample : totalSamples;
        if (nextStart > markers[i].startSample) {
            markers[i].durationSamples = nextStart - markers[i].startSample;
        }
    }

    return markers;
}

AudioMetadata extractMetadata(
    const AVFormatContext* fmtCtx,
    const AVStream* audioStream,
    int sampleRate,
    int64_t totalSamples) {
    AudioMetadata meta;
    if (!fmtCtx) return meta;

    std::string cueSheetText;
    ingestDictionary(fmtCtx->metadata, meta, cueSheetText);
    if (audioStream) {
        ingestDictionary(audioStream->metadata, meta, cueSheetText);
    }

    // Extract container chapters (MKA, WebM, Ogg, Opus, FLAC CUESHEET block, etc.)
    if (sampleRate > 0 && fmtCtx->nb_chapters > 0 && fmtCtx->chapters) {
        const AVRational sampleRateBase{1, sampleRate};
        for (unsigned int i = 0; i < fmtCtx->nb_chapters; ++i) {
            const AVChapter* ch = fmtCtx->chapters[i];
            if (!ch) continue;

            AudioMarker m;
            m.kind = MarkerKind::Chapter;
            m.startSample = std::max<int64_t>(0, av_rescale_q(ch->start, ch->time_base, sampleRateBase));
            const int64_t endSample = av_rescale_q(ch->end, ch->time_base, sampleRateBase);
            if (endSample > m.startSample) {
                m.durationSamples = endSample - m.startSample;
            }

            if (ch->metadata) {
                if (const AVDictionaryEntry* title = av_dict_get(ch->metadata, "title", nullptr, 0)) {
                    if (title->value) m.name = title->value;
                }
                if (const AVDictionaryEntry* comment = av_dict_get(ch->metadata, "comment", nullptr, 0)) {
                    if (comment->value) m.comment = comment->value;
                } else if (const AVDictionaryEntry* perf = av_dict_get(ch->metadata, "performer", nullptr, 0)) {
                    if (perf->value) m.comment = perf->value;
                }
            }
            if (m.name.empty()) {
                char buf[32];
                std::snprintf(buf, sizeof(buf), "Chapter %u", i + 1);
                m.name = buf;
            }
            meta.markers.push_back(std::move(m));
        }
    }

    // Parse embedded CUESHEET text tag if present (common in FLAC/APE/WavPack)
    if (!cueSheetText.empty() && sampleRate > 0) {
        auto cueMarkers = parseCueSheet(cueSheetText, sampleRate, totalSamples);
        for (auto& cm : cueMarkers) {
            // Avoid duplicating an identical marker already extracted from container chapters
            const bool exists = std::any_of(meta.markers.begin(), meta.markers.end(), [&](const AudioMarker& existing) {
                return std::llabs(existing.startSample - cm.startSample) <= (sampleRate / 50);
            });
            if (!exists) {
                meta.markers.push_back(std::move(cm));
            }
        }
    }

    std::stable_sort(meta.markers.begin(), meta.markers.end(), [](const AudioMarker& a, const AudioMarker& b) {
        return a.startSample < b.startSample;
    });

    return meta;
}

std::string buildXmpPacket(
    const AudioMetadata& metadata,
    const AudioStreamInfo& streamInfo) {
    std::ostringstream xmp;
    xmp << "<?xpacket begin=\"\xEF\xBB\xBF\" id=\"W5M0MpCehiHzreSzNTczkc9d\"?>\n";
    xmp << "<x:xmpmeta xmlns:x=\"adobe:ns:meta/\" x:xmptk=\"AudioBridge XMP Writer 1.0\">\n";
    xmp << " <rdf:RDF xmlns:rdf=\"http://www.w3.org/1999/02/22-rdf-syntax-ns#\">\n";
    xmp << "  <rdf:Description rdf:about=\"\"\n";
    xmp << "    xmlns:dc=\"http://purl.org/dc/elements/1.1/\"\n";
    xmp << "    xmlns:xmp=\"http://ns.adobe.com/xap/1.0/\"\n";
    xmp << "    xmlns:xmpDM=\"http://ns.adobe.com/xmp/1.0/DynamicMedia/\"";

    if (streamInfo.sampleRate > 0) {
        xmp << "\n    xmpDM:audioSampleRate=\"" << streamInfo.sampleRate << "\"";
    }
    xmp << "\n    xmpDM:audioSampleType=\"" << xmpSampleTypeString(streamInfo.sourceSampleKind) << "\"";
    if (streamInfo.numChannels > 0) {
        xmp << "\n    xmpDM:audioChannelType=\"" << xmpChannelTypeString(streamInfo.numChannels) << "\"";
    }
    if (!metadata.artist.empty()) {
        xmp << "\n    xmpDM:artist=\"" << xmlEscape(metadata.artist) << "\"";
    }
    if (!metadata.album.empty()) {
        xmp << "\n    xmpDM:album=\"" << xmlEscape(metadata.album) << "\"";
    }
    if (!metadata.genre.empty()) {
        xmp << "\n    xmpDM:genre=\"" << xmlEscape(metadata.genre) << "\"";
    }
    if (!metadata.composer.empty()) {
        xmp << "\n    xmpDM:composer=\"" << xmlEscape(metadata.composer) << "\"";
    }
    if (!metadata.trackNumber.empty()) {
        xmp << "\n    xmpDM:trackNumber=\"" << xmlEscape(metadata.trackNumber) << "\"";
    }
    if (!metadata.discNumber.empty()) {
        xmp << "\n    xmpDM:discNumber=\"" << xmlEscape(metadata.discNumber) << "\"";
    }
    if (!metadata.date.empty()) {
        xmp << "\n    xmpDM:releaseDate=\"" << xmlEscape(metadata.date) << "\"";
    }
    if (!metadata.comment.empty()) {
        xmp << "\n    xmpDM:logComment=\"" << xmlEscape(metadata.comment) << "\"";
    }
    if (!metadata.copyright.empty()) {
        xmp << "\n    xmpDM:copyright=\"" << xmlEscape(metadata.copyright) << "\"";
    }
    double bpmValue = 0.0;
    if (parsePositiveDouble(metadata.bpm, bpmValue)) {
        xmp << "\n    xmpDM:tempo=\"" << bpmValue << "\"";
    }
    if (!metadata.encoder.empty()) {
        xmp << "\n    xmp:CreatorTool=\"" << xmlEscape(metadata.encoder) << "\"";
    }
    xmp << ">\n";

    // Dublin Core title
    if (!metadata.title.empty()) {
        xmp << "   <dc:title>\n"
            << "    <rdf:Alt>\n"
            << "     <rdf:li xml:lang=\"x-default\">" << xmlEscape(metadata.title) << "</rdf:li>\n"
            << "    </rdf:Alt>\n"
            << "   </dc:title>\n";
    }

    // Dublin Core creator
    if (!metadata.artist.empty()) {
        xmp << "   <dc:creator>\n"
            << "    <rdf:Seq>\n"
            << "     <rdf:li>" << xmlEscape(metadata.artist) << "</rdf:li>\n"
            << "    </rdf:Seq>\n"
            << "   </dc:creator>\n";
    }

    // Dublin Core description
    if (!metadata.comment.empty()) {
        xmp << "   <dc:description>\n"
            << "    <rdf:Alt>\n"
            << "     <rdf:li xml:lang=\"x-default\">" << xmlEscape(metadata.comment) << "</rdf:li>\n"
            << "    </rdf:Alt>\n"
            << "   </dc:description>\n";
    }

    // Dublin Core rights
    if (!metadata.copyright.empty()) {
        xmp << "   <dc:rights>\n"
            << "    <rdf:Alt>\n"
            << "     <rdf:li xml:lang=\"x-default\">" << xmlEscape(metadata.copyright) << "</rdf:li>\n"
            << "    </rdf:Alt>\n"
            << "   </dc:rights>\n";
    }

    // Markers (Chapters & CUE points)
    if (!metadata.markers.empty() && streamInfo.sampleRate > 0) {
        std::vector<const AudioMarker*> chapterMarkers;
        std::vector<const AudioMarker*> cueMarkers;
        for (const auto& m : metadata.markers) {
            if (m.kind == MarkerKind::Chapter) {
                chapterMarkers.push_back(&m);
            } else {
                cueMarkers.push_back(&m);
            }
        }

        auto writeTrack = [&](const char* trackName, const char* trackType, const std::vector<const AudioMarker*>& list) {
            if (list.empty()) return;
            xmp << "     <rdf:li rdf:parseType=\"Resource\">\n";
            xmp << "      <xmpDM:trackName>" << trackName << "</xmpDM:trackName>\n";
            xmp << "      <xmpDM:trackType>" << trackType << "</xmpDM:trackType>\n";
            xmp << "      <xmpDM:frameRate>f" << streamInfo.sampleRate << "</xmpDM:frameRate>\n";
            xmp << "      <xmpDM:markers>\n";
            xmp << "       <rdf:Seq>\n";
            for (const AudioMarker* m : list) {
                xmp << "        <rdf:li rdf:parseType=\"Resource\">\n";
                xmp << "         <xmpDM:startTime>" << m->startSample << "</xmpDM:startTime>\n";
                if (m->durationSamples > 0) {
                    xmp << "         <xmpDM:duration>" << m->durationSamples << "</xmpDM:duration>\n";
                }
                if (!m->name.empty()) {
                    xmp << "         <xmpDM:name>" << xmlEscape(m->name) << "</xmpDM:name>\n";
                }
                if (!m->comment.empty()) {
                    xmp << "         <xmpDM:comment>" << xmlEscape(m->comment) << "</xmpDM:comment>\n";
                }
                xmp << "        </rdf:li>\n";
            }
            xmp << "       </rdf:Seq>\n";
            xmp << "      </xmpDM:markers>\n";
            xmp << "     </rdf:li>\n";
        };

        xmp << "   <xmpDM:Tracks>\n";
        xmp << "    <rdf:Bag>\n";
        writeTrack("Chapter Markers", "Chapter", chapterMarkers);
        writeTrack("CuePoint Markers", "Cue", cueMarkers);
        xmp << "    </rdf:Bag>\n";
        xmp << "   </xmpDM:Tracks>\n";
    }

    xmp << "  </rdf:Description>\n";
    xmp << " </rdf:RDF>\n";
    xmp << "</x:xmpmeta>\n";
    xmp << "<?xpacket end=\"r\"?>";
    return xmp.str();
}

std::string buildAnalysisReport(
    const AudioStreamInfo& streamInfo,
    const AudioMetadata& metadata) {
    std::ostringstream ss;
    ss << "AudioBridge Native Importer (FFmpeg)\r\n";
    ss << "Container: " << streamInfo.containerName << "\r\n";
    ss << "Codec: " << streamInfo.codecLongName << " (" << streamInfo.codecName << ")\r\n";
    ss << "Sample Rate: " << streamInfo.sampleRate << " Hz\r\n";
    ss << "Channels: " << streamInfo.numChannels;
    if (!streamInfo.channelLayoutDesc.empty()) {
        ss << " (" << streamInfo.channelLayoutDesc << ")";
    }
    ss << "\r\n";

    if (streamInfo.sourceBitsPerSample > 0) {
        ss << "Source Bit Depth: " << streamInfo.sourceBitsPerSample << "-bit (decoded to 32-bit float)\r\n";
    } else {
        ss << "Source Format: Compressed / Floating-point (decoded to 32-bit float)\r\n";
    }

    if (streamInfo.bitRate > 0) {
        ss << "Bitrate: " << (streamInfo.bitRate / 1000) << " kbps\r\n";
    }
    ss << "Duration: " << formatDuration(streamInfo.totalSamples, streamInfo.sampleRate)
       << " (" << streamInfo.totalSamples << " samples)\r\n";

    if (!metadata.title.empty() || !metadata.artist.empty() || !metadata.album.empty()) {
        ss << "\r\n--- Metadata ---\r\n";
        if (!metadata.title.empty())       ss << "Title: " << metadata.title << "\r\n";
        if (!metadata.artist.empty())      ss << "Artist: " << metadata.artist << "\r\n";
        if (!metadata.album.empty())       ss << "Album: " << metadata.album << "\r\n";
        if (!metadata.albumArtist.empty()) ss << "Album Artist: " << metadata.albumArtist << "\r\n";
        if (!metadata.date.empty())        ss << "Date: " << metadata.date << "\r\n";
        if (!metadata.genre.empty())       ss << "Genre: " << metadata.genre << "\r\n";
        if (!metadata.trackNumber.empty()) ss << "Track: " << metadata.trackNumber << "\r\n";
        if (!metadata.bpm.empty())         ss << "BPM: " << metadata.bpm << "\r\n";
        if (!metadata.comment.empty())     ss << "Comment: " << metadata.comment << "\r\n";
    }

    if (!metadata.markers.empty()) {
        ss << "\r\n--- Markers / Chapters (" << metadata.markers.size() << ") ---\r\n";
        const size_t limit = std::min<size_t>(metadata.markers.size(), 32);
        for (size_t i = 0; i < limit; ++i) {
            const auto& m = metadata.markers[i];
            ss << "  [" << formatDuration(m.startSample, streamInfo.sampleRate) << "] " << m.name << "\r\n";
        }
        if (metadata.markers.size() > limit) {
            ss << "  ... (" << (metadata.markers.size() - limit) << " more)\r\n";
        }
    }

    return ss.str();
}

} // namespace audiobridge
