#include "core/AudioDecoder.h"
#include "core/FormatRegistry.h"
#include "core/MetadataExtractor.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <iostream>
#include <string>
#include <vector>

namespace fs = std::filesystem;
using namespace audiobridge;

namespace {

int gFailures = 0;

void check(bool condition, const std::string& msg) {
    if (!condition) {
        std::cerr << "  [FAIL] " << msg << "\n";
        ++gFailures;
    }
}

void testFormatRegistry() {
    std::cout << "[Test] FormatRegistry...\n";
    const auto& formats = getSupportedFormats();
    check(formats.size() == 9, "Expected 9 registered format families");

    const char* expectedExts[] = {"flac", "wv", "ape", "tta", "tak", "ogg", "oga", "opus", "mka", "weba"};
    for (const char* ext : expectedExts) {
        check(findFormatByExtension(ext) != nullptr, std::string("Missing extension: ") + ext);
    }
    check(findFormatByExtension(".FLAC") != nullptr, "Case-insensitive + leading dot lookup failed");
    check(findFormatByExtension("mp4") == nullptr, "Unexpected match for mp4");

    // Verify double-null-terminated PlatformExtension encoding for multi-extension format (ogg + oga)
    const FormatDescriptor* oggFmt = findFormatByExtension("ogg");
    check(oggFmt != nullptr, "ogg format not found");
    if (oggFmt) {
        char buf[64];
        std::memset(buf, 'X', sizeof(buf));
        const size_t written = writePlatformExtensions(*oggFmt, buf, sizeof(buf));
        check(written == 9, "Expected 'ogg\\0oga\\0\\0' length 9, got " + std::to_string(written));
        check(std::memcmp(buf, "ogg\0oga\0\0", 9) == 0, "Double-null extension layout mismatch");
    }

    // Unicode path conversion round-trip
    const std::wstring chinesePath = L"C:\\Projects\\中文目录\\无损音频_测试.flac";
    const std::string utf8 = utf16ToUtf8(chinesePath);
    const std::wstring back = utf8ToUtf16(utf8);
    check(back == chinesePath, "UTF-16 <-> UTF-8 round-trip failed for Chinese path");
    check(extractExtensionLower(chinesePath) == "flac", "Failed to extract extension from Chinese path");
}

void testCueSheetAndXmp() {
    std::cout << "[Test] CueSheet & XMP Packet Builder...\n";
    const std::string cue =
        "PERFORMER \"Test Band\"\r\n"
        "TITLE \"Live Album\"\r\n"
        "FILE \"album.flac\" WAVE\r\n"
        "  TRACK 01 AUDIO\r\n"
        "    TITLE \"Intro & Overture\"\r\n"
        "    INDEX 01 00:00:00\r\n"
        "  TRACK 02 AUDIO\r\n"
        "    TITLE \"Main <Theme>\"\r\n"
        "    PERFORMER \"Guest Artist\"\r\n"
        "    INDEX 00 00:01:00\r\n"
        "    INDEX 01 00:01:37\r\n"
        "  TRACK 03 AUDIO\r\n"
        "    TITLE \"Finale\"\r\n"
        "    INDEX 01 00:02:00\r\n";

    constexpr int kSampleRate = 48000;
    constexpr int64_t kTotalSamples = 48000 * 3;
    const auto markers = parseCueSheet(cue, kSampleRate, kTotalSamples);
    check(markers.size() == 3, "Expected 3 CUE markers, got " + std::to_string(markers.size()));
    if (markers.size() == 3) {
        check(markers[0].startSample == 0, "Track 1 startSample should be 0");
        // 1s + 37/75s = 1.493333...s -> 71680 samples at 48000Hz
        check(std::llabs(markers[1].startSample - 71680) <= 1,
              "Track 2 startSample mismatch: " + std::to_string(markers[1].startSample));
        check(markers[2].startSample == 96000, "Track 3 startSample should be 96000");
        check(markers[2].durationSamples == 48000, "Track 3 durationSamples should be 48000");
        check(markers[1].comment.find("Guest Artist") != std::string::npos, "Track 2 performer missing");
    }

    AudioMetadata meta;
    meta.title = "Test & <Song>";
    meta.artist = "Artist \"A\"";
    meta.album = "Album";
    meta.bpm = "128.5";
    meta.markers = markers;

    AudioStreamInfo info;
    info.sampleRate = kSampleRate;
    info.numChannels = 2;
    info.sourceSampleKind = SourceSampleKind::Int24;
    info.sourceBitsPerSample = 24;
    info.totalSamples = kTotalSamples;

    const std::string xmp = buildXmpPacket(meta, info);
    check(xmp.find("<?xpacket begin=") != std::string::npos, "Missing xpacket header");
    check(xmp.find("Test &amp; &lt;Song&gt;") != std::string::npos, "XML escaping failed for title");
    check(xmp.find("xmpDM:tempo=\"128.5\"") != std::string::npos, "BPM tempo missing in XMP");
    check(xmp.find("<xmpDM:Tracks>") != std::string::npos, "Missing xmpDM:Tracks");
    check(xmp.find("<xmpDM:frameRate>f48000</xmpDM:frameRate>") != std::string::npos, "Missing frameRate");
    check(xmp.find("<xmpDM:startTime>96000</xmpDM:startTime>") != std::string::npos, "Missing Track 3 startTime");
}

void testDecodeFixture(
    const fs::path& filePath,
    int expectedSampleRate,
    int expectedChannels,
    int64_t expectedMinSamples,
    int64_t expectedMaxSamples,
    bool checkLosslessAccuracy,
    const std::vector<float>* refCh0,
    const std::vector<float>* refCh1,
    bool expect51Swizzle = false,
    bool expect71SideLabels = false,
    bool expectMarkers = false) {
    std::cout << "[Test] Decode fixture: " << filePath.filename().string() << "...\n";

    AudioDecoder dec;
    const OpenStatus st = dec.openFromPath(filePath.wstring().c_str());
    check(st == OpenStatus::Ok, "openFromPath failed for " + filePath.string() + ": " + dec.lastError());
    if (st != OpenStatus::Ok) return;

    const auto& info = dec.streamInfo();
    check(info.sampleRate == expectedSampleRate,
          "SampleRate mismatch: got " + std::to_string(info.sampleRate) + " expected " + std::to_string(expectedSampleRate));
    check(info.numChannels == expectedChannels,
          "Channels mismatch: got " + std::to_string(info.numChannels) + " expected " + std::to_string(expectedChannels));
    check(info.totalSamples >= expectedMinSamples && info.totalSamples <= expectedMaxSamples,
          "TotalSamples out of range: got " + std::to_string(info.totalSamples));

    if (expect51Swizzle) {
        check(info.channelRoles.size() == 6 &&
                  info.channelRoles[0] == ChannelRole::FrontLeft &&
                  info.channelRoles[1] == ChannelRole::FrontRight &&
                  info.channelRoles[2] == ChannelRole::FrontCenter &&
                  info.channelRoles[3] == ChannelRole::LowFrequency &&
                  (info.channelRoles[4] == ChannelRole::BackLeft || info.channelRoles[4] == ChannelRole::SideLeft) &&
                  (info.channelRoles[5] == ChannelRole::BackRight || info.channelRoles[5] == ChannelRole::SideRight),
              "5.1 SMPTE/Premiere channel role mapping mismatch");
    }

    if (expect71SideLabels) {
        check(info.channelRoles.size() == 8 &&
                  info.channelRoles[6] == ChannelRole::SideLeft &&
                  info.channelRoles[7] == ChannelRole::SideRight,
              "7.1 SideLeft/SideRight channel label mismatch");
    }

    if (expectMarkers) {
        check(!dec.metadata().markers.empty(), "Expected extracted chapters/CUE markers");
        check(dec.xmpPacket().find("<xmpDM:Tracks>") != std::string::npos, "Expected xmpDM:Tracks in XMP");
    }

    // 1. Sequential read entire clip in irregular chunk sizes (like Premiere .pek builder)
    std::vector<std::vector<float>> full(static_cast<size_t>(expectedChannels));
    constexpr uint32_t kChunk = 1337;
    std::vector<std::vector<float>> tmp(static_cast<size_t>(expectedChannels), std::vector<float>(kChunk));
    std::vector<float*> ptrs(static_cast<size_t>(expectedChannels));
    for (int ch = 0; ch < expectedChannels; ++ch) ptrs[static_cast<size_t>(ch)] = tmp[static_cast<size_t>(ch)].data();

    int64_t totalRead = 0;
    bool firstCall = true;
    while (totalRead < info.totalSamples + 4096) {
        // Test both explicit 0 start and negative sequential continuation
        const int64_t reqPos = firstCall ? 0 : -1;
        firstCall = false;
        const int64_t got = dec.readSamples(reqPos, kChunk, ptrs.data());
        check(got >= 0, "Sequential readSamples returned error");
        if (got <= 0) {
            // Verify EOF zero-fill on full tail
            for (int ch = 0; ch < expectedChannels; ++ch) {
                for (uint32_t i = 0; i < kChunk; ++i) {
                    if (tmp[static_cast<size_t>(ch)][i] != 0.0f) {
                        check(false, "Non-zero tail sample after EOF");
                        break;
                    }
                }
            }
            break;
        }
        for (int ch = 0; ch < expectedChannels; ++ch) {
            full[static_cast<size_t>(ch)].insert(
                full[static_cast<size_t>(ch)].end(),
                tmp[static_cast<size_t>(ch)].begin(),
                tmp[static_cast<size_t>(ch)].begin() + got);
        }
        totalRead += got;
    }

    check(totalRead >= expectedMinSamples - 1024, "Sequential totalRead too small: " + std::to_string(totalRead));

    // Verify lossless accuracy against reference PCM if provided
    if (checkLosslessAccuracy && refCh0 && refCh1 && expectedChannels >= 2) {
        const size_t cmpLen = std::min({full[0].size(), refCh0->size(), refCh1->size()});
        float maxDiff = 0.0f;
        for (size_t i = 0; i < cmpLen; ++i) {
            maxDiff = std::max(maxDiff, std::fabs(full[0][i] - (*refCh0)[i]));
            maxDiff = std::max(maxDiff, std::fabs(full[1][i] - (*refCh1)[i]));
        }
        check(maxDiff < 1e-4f, "Lossless waveform diff too large: " + std::to_string(maxDiff));
    }

    // 2. Sample-accurate random seek verification (backward, mid-clip, near-start, near-end)
    const int64_t seekTargets[] = {
        std::max<int64_t>(0, totalRead * 3 / 4),
        std::max<int64_t>(0, totalRead / 3),
        std::max<int64_t>(0, totalRead / 2 + 123),
        17,
        0
    };
    constexpr uint32_t kSeekLen = 512;
    std::vector<std::vector<float>> seekBuf(static_cast<size_t>(expectedChannels), std::vector<float>(kSeekLen));
    for (int ch = 0; ch < expectedChannels; ++ch) ptrs[static_cast<size_t>(ch)] = seekBuf[static_cast<size_t>(ch)].data();

    for (int64_t pos : seekTargets) {
        if (pos + kSeekLen > totalRead) continue;
        const int64_t got = dec.readSamples(pos, kSeekLen, ptrs.data());
        check(got == kSeekLen, "Seek readSamples short read at " + std::to_string(pos));
        float maxSeekErr = 0.0f;
        for (int ch = 0; ch < expectedChannels; ++ch) {
            for (uint32_t i = 0; i < kSeekLen; ++i) {
                const float refVal = full[static_cast<size_t>(ch)][static_cast<size_t>(pos + i)];
                maxSeekErr = std::max(maxSeekErr, std::fabs(seekBuf[static_cast<size_t>(ch)][i] - refVal));
            }
        }
        // Lossless must be bit-identical (0.0); lossy MDCT codecs (Opus/Vorbis) converge tightly with 250ms preroll
        const float tol = checkLosslessAccuracy ? 1e-6f : 1e-2f;
        check(maxSeekErr <= tol,
              "Random seek mismatch at sample " + std::to_string(pos) + ": maxErr=" + std::to_string(maxSeekErr));
    }

    // 3. Peak computation sanity test
    constexpr uint32_t kPeaks = 20;
    std::vector<std::vector<float>> mins(static_cast<size_t>(expectedChannels), std::vector<float>(kPeaks));
    std::vector<std::vector<float>> maxs(static_cast<size_t>(expectedChannels), std::vector<float>(kPeaks));
    std::vector<float*> minPtrs(static_cast<size_t>(expectedChannels));
    std::vector<float*> maxPtrs(static_cast<size_t>(expectedChannels));
    for (int ch = 0; ch < expectedChannels; ++ch) {
        minPtrs[static_cast<size_t>(ch)] = mins[static_cast<size_t>(ch)].data();
        maxPtrs[static_cast<size_t>(ch)] = maxs[static_cast<size_t>(ch)].data();
    }
    check(dec.computePeaks(0, 10.0f, kPeaks, minPtrs.data(), maxPtrs.data()), "computePeaks failed");
    check(maxs[0][5] > 0.1f && mins[0][5] < -0.1f, "Expected non-silent peak waveform");

    // 4. Close & reopen (simulating imQuietFile -> imOpenFile8)
    dec.close();
    check(!dec.isOpen(), "Decoder should report closed");
    check(dec.openFromPath(filePath.wstring().c_str()) == OpenStatus::Ok, "Reopen after quiet failed");
}

} // namespace

int main(int argc, char** argv) {
    testFormatRegistry();
    testCueSheetAndXmp();

    if (argc >= 2) {
        const fs::path fixtureDir(argv[1]);
        std::cout << "[Info] Running fixture tests in: " << fixtureDir.string() << "\n";

        // Load reference WAV (48kHz stereo 2s sine: 440Hz L, 880Hz R) via AudioDecoder itself as ground truth
        std::vector<float> refL, refR;
        const fs::path refWav = fixtureDir / "ref_stereo_48k.wav";
        if (fs::exists(refWav)) {
            AudioDecoder refDec;
            if (refDec.openFromPath(refWav.wstring().c_str()) == OpenStatus::Ok) {
                const uint32_t n = static_cast<uint32_t>(refDec.streamInfo().totalSamples);
                refL.resize(n);
                refR.resize(n);
                float* bufs[2] = {refL.data(), refR.data()};
                refDec.readSamples(0, n, bufs);
            }
        }

        const auto runIfExists = [&](const fs::path& p, int sr, int ch, int64_t minS, int64_t maxS,
                                     bool lossless, bool swiz51 = false, bool side71 = false, bool markers = false) {
            if (fs::exists(p)) {
                testDecodeFixture(p, sr, ch, minS, maxS, lossless,
                                  (ch == 2 && sr == 48000 && !refL.empty()) ? &refL : nullptr,
                                  (ch == 2 && sr == 48000 && !refR.empty()) ? &refR : nullptr,
                                  swiz51, side71, markers);
            }
        };

        // Stereo 48kHz (2.0s = 96000 samples)
        runIfExists(fixtureDir / "test_stereo.flac", 48000, 2, 96000, 96000, true);
        runIfExists(fixtureDir / "test_stereo.wv",   48000, 2, 96000, 96000, true);
        runIfExists(fixtureDir / "test_stereo.tta",  48000, 2, 96000, 96000, true);
        runIfExists(fixtureDir / "test_stereo.ogg",  48000, 2, 94000, 98000, false);
        runIfExists(fixtureDir / "test_stereo.opus", 48000, 2, 95000, 97000, false);
        runIfExists(fixtureDir / "test_stereo.mka",  48000, 2, 95000, 97000, true, false, false, true);
        runIfExists(fixtureDir / "test_stereo.weba", 48000, 2, 94000, 98000, false);

        // High-res 24-bit 96kHz FLAC (1.0s = 96000 samples) + tags + embedded CUESHEET
        runIfExists(fixtureDir / "test_hires_96k_24bit_cue.flac", 96000, 2, 96000, 96000, true, false, false, true);

        // 5.1 Surround FLAC (~1.0s @ 48kHz, lavfi join outputs 46*1024 = 47104 samples)
        runIfExists(fixtureDir / "test_51.flac", 48000, 6, 47000, 48000, true, true, false, false);

        // 7.1 Surround FLAC (~1.0s @ 48kHz)
        runIfExists(fixtureDir / "test_71.flac", 48000, 8, 47000, 48000, true, false, true, false);

        // 10s multi-page Ogg Vorbis (480000 samples)
        runIfExists(fixtureDir / "test_10s.ogg", 48000, 1, 475000, 485000, false);

        // Chinese Unicode filename test
        runIfExists(fixtureDir / L"中文测试_无损音频.flac", 48000, 2, 96000, 96000, true);
    }

    if (gFailures == 0) {
        std::cout << "\nALL TESTS PASSED!\n";
        return 0;
    } else {
        std::cerr << "\nTESTS FAILED: " << gFailures << " failure(s).\n";
        return 1;
    }
}
