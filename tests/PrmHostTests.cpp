#ifndef PRWIN_ENV
#define PRWIN_ENV 1
#endif

#include "PrSDKTypes.h"
#include "PrSDKStructs.h"
#include "PrSDKImport.h"
#include "PrSDKAudioSuite.h"
#include "PrSDKMALErrors.h"

#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <iostream>
#include <string>
#include <vector>

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>

namespace fs = std::filesystem;

namespace {

int gFailures = 0;
std::atomic<int> gLiveHandles{0};
std::atomic<int> gLivePtrs{0};

void check(bool cond, const std::string& msg) {
    if (!cond) {
        std::cerr << "  [FAIL] " << msg << "\n";
        ++gFailures;
    }
}

// Minimal Adobe piSuites memory manager implementation for testing real .prm handle lifecycle
PrMemoryHandle hostNewHandle(csSDK_uint32 size) {
    auto** handle = new char*[1];
    handle[0] = new char[size]();
    ++gLiveHandles;
    return reinterpret_cast<PrMemoryHandle>(handle);
}

void hostDisposeHandle(PrMemoryHandle h) {
    if (!h) return;
    auto** handle = reinterpret_cast<char**>(h);
    delete[] handle[0];
    delete[] handle;
    --gLiveHandles;
}

void hostLockHandle(PrMemoryHandle /*h*/) {}
void hostUnlockHandle(PrMemoryHandle /*h*/) {}

PrMemoryPtr hostNewPtr(csSDK_uint32 size) {
    ++gLivePtrs;
    return reinterpret_cast<PrMemoryPtr>(new char[size]());
}

void hostDisposePtr(PrMemoryPtr p) {
    if (!p) return;
    delete[] reinterpret_cast<char*>(p);
    --gLivePtrs;
}

void verifyFileThroughPrm(
    ImportEntryFunc entry,
    imStdParms* stdParms,
    const fs::path& filePath,
    csSDK_int32 fourCC,
    int expectedSr,
    int expectedCh,
    bool expectXmpMarkers,
    bool printSampleReport) {
    std::cout << "[HostTest] Importing via AudioBridge.prm: " << filePath.filename().string() << "...\n";
    const std::wstring wpath = filePath.wstring();

    // 1. imOpenFile8
    imFileRef fileRef = imInvalidHandleValue;
    imFileOpenRec8 openRec{};
    openRec.fileinfo.filetype = fourCC;
    openRec.fileinfo.filepath = reinterpret_cast<const prUTF16Char*>(wpath.c_str());
    openRec.fileinfo.fileref = imInvalidHandleValue;
    openRec.inReadWrite = kPrOpenFileAccess_ReadOnly;
    openRec.inImporterID = 1001;

    prMALError err = entry(imOpenFile8, stdParms, &fileRef, &openRec);
    check(err == malNoError, "imOpenFile8 failed with code " + std::to_string(err));
    check(fileRef != imInvalidHandleValue && fileRef != nullptr, "imOpenFile8 returned invalid fileRef");
    check(openRec.privatedata != nullptr, "imOpenFile8 did not allocate privatedata");
    if (err != malNoError) return;

    // 2. imGetInfo8 + imGetInfo9 + streamIdx > 0 check
    imFileAccessRec8 access = openRec.fileinfo;
    imFileInfoRec8 info8{};
    info8.privatedata = openRec.privatedata;
    info8.streamIdx = 0;
    err = entry(imGetInfo8, stdParms, &access, &info8);
    check(err == malNoError, "imGetInfo8 failed");
    check(info8.hasVideo == kPrFalse, "hasVideo should be false");
    check(info8.hasAudio == kPrTrue, "hasAudio should be true");
    check(info8.audInfo.numChannels == expectedCh,
          "imGetInfo8 numChannels mismatch: " + std::to_string(info8.audInfo.numChannels));
    check(static_cast<int>(info8.audInfo.sampleRate) == expectedSr,
          "imGetInfo8 sampleRate mismatch: " + std::to_string(info8.audInfo.sampleRate));
    check(info8.audDuration > 0, "imGetInfo8 audDuration <= 0");
    check(info8.accessModes == kRandomAccessImport, "Expected kRandomAccessImport");

    imFileInfoRec9 info9{};
    info9.info.privatedata = openRec.privatedata;
    info9.info.streamIdx = 0;
    err = entry(imGetInfo9, stdParms, &access, &info9);
    check(err == malNoError && info9.info.audDuration == info8.audDuration, "imGetInfo9 mismatch");

    imFileInfoRec8 extraStream{};
    extraStream.privatedata = openRec.privatedata;
    extraStream.streamIdx = 1;
    err = entry(imGetInfo8, stdParms, &access, &extraStream);
    check(err == imBadStreamIndex, "streamIdx=1 should return imBadStreamIndex");

    // 3. imGetAudioChannelLayout
    imGetAudioChannelLayoutRec layoutRec{};
    layoutRec.inPrivateData = openRec.privatedata;
    err = entry(imGetAudioChannelLayout, stdParms, fileRef, &layoutRec);
    check(err == malNoError, "imGetAudioChannelLayout failed");
    if (expectedCh == 2) {
        check(layoutRec.outChannelLabels[0] == kPrAudioChannelLabel_FrontLeft &&
              layoutRec.outChannelLabels[1] == kPrAudioChannelLabel_FrontRight,
              "Stereo channel labels mismatch");
    } else if (expectedCh == 6) {
        check(layoutRec.outChannelLabels[0] == kPrAudioChannelLabel_FrontLeft &&
              layoutRec.outChannelLabels[1] == kPrAudioChannelLabel_FrontRight &&
              layoutRec.outChannelLabels[2] == kPrAudioChannelLabel_FrontCenter &&
              layoutRec.outChannelLabels[3] == kPrAudioChannelLabel_LowFrequency,
              "5.1 channel labels mismatch");
    } else if (expectedCh == 8) {
        check(layoutRec.outChannelLabels[6] == kPrAudioChannelLabel_SideLeft &&
              layoutRec.outChannelLabels[7] == kPrAudioChannelLabel_SideRight,
              "7.1 SideLeft/SideRight labels mismatch");
    }

    // 4. imImportAudio7: random-access read, sequential (-1) read, past-EOF zero-fill
    constexpr uint32_t kBlock = 1024;
    std::vector<std::vector<float>> chBufs(static_cast<size_t>(expectedCh), std::vector<float>(kBlock, 123.0f));
    std::vector<float*> chPtrs(static_cast<size_t>(expectedCh));
    for (int c = 0; c < expectedCh; ++c) chPtrs[static_cast<size_t>(c)] = chBufs[static_cast<size_t>(c)].data();

    imImportAudioRec7 audRec{};
    audRec.position = 0;
    audRec.size = kBlock;
    audRec.buffer = chPtrs.data();
    audRec.privateData = openRec.privatedata;
    err = entry(imImportAudio7, stdParms, fileRef, &audRec);
    check(err == malNoError, "imImportAudio7(0) failed");

    float maxAbs = 0.0f;
    for (float s : chBufs[0]) maxAbs = std::max(maxAbs, std::fabs(s));
    check(maxAbs > 0.05f && maxAbs <= 2.0f, "imImportAudio7(0) unexpected amplitude: " + std::to_string(maxAbs));
    const std::vector<float> firstBlockCopy = chBufs[0];

    // Sequential continuation (position = -1)
    audRec.position = -1;
    err = entry(imImportAudio7, stdParms, fileRef, &audRec);
    check(err == malNoError, "imImportAudio7(-1) sequential read failed");

    // Past-EOF read must zero-fill cleanly
    audRec.position = info8.audDuration + 4096;
    err = entry(imImportAudio7, stdParms, fileRef, &audRec);
    check(err == malNoError, "imImportAudio7 past-EOF should succeed with silence");
    bool allZero = true;
    for (float s : chBufs[0]) {
        if (s != 0.0f) { allZero = false; break; }
    }
    check(allZero, "imImportAudio7 past-EOF buffer was not zero-filled");

    // 5. imGetMetaData ('XMP ') two-pass pattern + unknown FourCC check
    imMetaDataRec metaRec{};
    metaRec.privatedata = openRec.privatedata;
    metaRec.fourCC = 0x584D5020; // 'XMP '
    metaRec.buffer = nullptr;
    metaRec.buffersize = 0;
    err = entry(imGetMetaData, stdParms, fileRef, &metaRec);
    check(err == malNoError && metaRec.buffersize > 50, "imGetMetaData('XMP ') size query failed");

    std::string xmp(metaRec.buffersize, '\0');
    metaRec.buffer = xmp.data();
    err = entry(imGetMetaData, stdParms, fileRef, &metaRec);
    check(err == malNoError, "imGetMetaData('XMP ') data fetch failed");
    check(xmp.find("<?xpacket") != std::string::npos, "XMP missing xpacket header");
    if (expectXmpMarkers) {
        check(xmp.find("<xmpDM:Tracks>") != std::string::npos, "Expected xmpDM:Tracks markers in XMP");
    }

    imMetaDataRec badMeta{};
    badMeta.privatedata = openRec.privatedata;
    badMeta.fourCC = 0x58585858; // 'XXXX'
    err = entry(imGetMetaData, stdParms, fileRef, &badMeta);
    check(err == imNotFoundErr, "Unknown FourCC should return imNotFoundErr");

    // 6. imAnalysis two-pass pattern
    imAnalysisRec analysisRec{};
    analysisRec.privatedata = openRec.privatedata;
    analysisRec.buffer = nullptr;
    analysisRec.buffersize = 0;
    err = entry(imAnalysis, stdParms, fileRef, &analysisRec);
    check(err == malNoError && analysisRec.buffersize > 20, "imAnalysis size query failed");

    std::string analysisStr(static_cast<size_t>(analysisRec.buffersize), '\0');
    analysisRec.buffer = analysisStr.data();
    err = entry(imAnalysis, stdParms, fileRef, &analysisRec);
    check(err == malNoError && analysisStr.find("AudioBridge") != std::string::npos, "imAnalysis content mismatch");

    if (printSampleReport) {
        std::cout << "\n--- Sample imAnalysis output ---\n" << analysisStr.c_str() << "\n";
        std::cout << "--- Sample XMP packet ---\n" << xmp << "\n\n";
    }

    // 7. imGetPeakAudio
    constexpr csSDK_int32 kPeakFrames = 10;
    std::vector<std::vector<float>> mins(static_cast<size_t>(expectedCh), std::vector<float>(kPeakFrames));
    std::vector<std::vector<float>> maxs(static_cast<size_t>(expectedCh), std::vector<float>(kPeakFrames));
    std::vector<float*> minP(static_cast<size_t>(expectedCh)), maxP(static_cast<size_t>(expectedCh));
    for (int c = 0; c < expectedCh; ++c) {
        minP[static_cast<size_t>(c)] = mins[static_cast<size_t>(c)].data();
        maxP[static_cast<size_t>(c)] = maxs[static_cast<size_t>(c)].data();
    }
    imPeakAudioRec peakRec{};
    peakRec.inPrivateData = openRec.privatedata;
    peakRec.inPosition = 0;
    peakRec.inSampleRate = 10.0f;
    peakRec.inNumSampleFrames = kPeakFrames;
    peakRec.outMinima = minP.data();
    peakRec.outMaxima = maxP.data();
    err = entry(imGetPeakAudio, stdParms, fileRef, &peakRec);
    check(err == malNoError && maxs[0][2] > 0.1f && mins[0][2] < -0.1f, "imGetPeakAudio failed");

    // 8. imQuietFile -> metadata still readable -> imOpenFile8 reopen -> bit-identical audio
    err = entry(imQuietFile, stdParms, &fileRef, openRec.privatedata);
    check(err == malNoError && fileRef == imInvalidHandleValue, "imQuietFile failed");

    // Metadata still works while quieted
    metaRec.buffer = nullptr;
    metaRec.buffersize = 0;
    err = entry(imGetMetaData, stdParms, imInvalidHandleValue, &metaRec);
    check(err == malNoError && metaRec.buffersize == xmp.size(), "imGetMetaData failed while quieted");

    // Reopen (un-quiet)
    err = entry(imOpenFile8, stdParms, &fileRef, &openRec);
    check(err == malNoError && fileRef != imInvalidHandleValue, "imOpenFile8 reopen after quiet failed");

    audRec.position = 0;
    audRec.size = kBlock;
    err = entry(imImportAudio7, stdParms, fileRef, &audRec);
    check(err == malNoError, "imImportAudio7 after reopen failed");
    float reopenDiff = 0.0f;
    for (size_t i = 0; i < kBlock; ++i) {
        reopenDiff = std::max(reopenDiff, std::fabs(chBufs[0][i] - firstBlockCopy[i]));
    }
    check(reopenDiff < 1e-6f, "Audio after imQuietFile+reopen differed: " + std::to_string(reopenDiff));

    // 9. imCloseFile
    err = entry(imCloseFile, stdParms, &fileRef, openRec.privatedata);
    check(err == malNoError && fileRef == imInvalidHandleValue, "imCloseFile failed");
}

} // namespace

int main(int argc, char** argv) {
    if (argc < 3) {
        std::cerr << "Usage: PrmHostTests <path-to-AudioBridge.prm> <fixture-dir>\n";
        return 2;
    }

    const fs::path prmPath(argv[1]);
    const fs::path fixtureDir(argv[2]);

    std::cout << "[HostTest] Loading real .prm: " << prmPath.string() << "\n";
    // Load WITHOUT LOAD_WITH_ALTERED_SEARCH_PATH, exactly like a strict host,
    // to prove /DELAYLOAD + DllLoader finds <plugin_dir>\ffmpeg\*.dll cleanly!
    HMODULE hMod = LoadLibraryW(prmPath.wstring().c_str());
    if (!hMod) {
        std::cerr << "[FATAL] LoadLibraryW failed with Win32 error " << GetLastError() << "\n";
        return 1;
    }

    // Verify required Windows IMPT resource (ID 1000, type "IMPT", 6 bytes: 2-byte flags + 4-byte FourCC)
    HRSRC hRes = FindResourceW(hMod, MAKEINTRESOURCEW(1000), L"IMPT");
    check(hRes != nullptr, "Missing required 1000 IMPT resource in .prm!");
    if (hRes) {
        const DWORD sz = SizeofResource(hMod, hRes);
        check(sz == 6, "IMPT resource must be 6 bytes (WORD + DWORD FourCC), got " + std::to_string(sz));
        HGLOBAL hData = LoadResource(hMod, hRes);
        const auto* bytes = static_cast<const uint8_t*>(LockResource(hData));
        if (bytes && sz == 6) {
            std::printf("[HostTest] IMPT resource (6 bytes): %02X %02X %02X %02X %02X %02X\n",
                        bytes[0], bytes[1], bytes[2], bytes[3], bytes[4], bytes[5]);
        }
    }

    auto entry = reinterpret_cast<ImportEntryFunc>(GetProcAddress(hMod, "xImportEntry"));
    check(entry != nullptr, "Missing exported symbol xImportEntry");
    if (!entry) {
        FreeLibrary(hMod);
        return 1;
    }

    PlugMemoryFuncs memFuncs{};
    memFuncs.newHandle = hostNewHandle;
    memFuncs.disposeHandle = hostDisposeHandle;
    memFuncs.lockHandle = hostLockHandle;
    memFuncs.unlockHandle = hostUnlockHandle;
    memFuncs.newPtr = hostNewPtr;
    memFuncs.disposePtr = hostDisposePtr;

    piSuites suites{};
    suites.memFuncs = &memFuncs;

    imCallbackFuncs cbFuncs{};
    imStdParms stdParms{};
    stdParms.imInterfaceVer = IMPORTMOD_VERSION;
    stdParms.funcs = &cbFuncs;
    stdParms.piSuites = &suites;

    // imGetSupports8
    check(entry(imGetSupports8, &stdParms, nullptr, nullptr) == malSupports8, "imGetSupports8 mismatch");

    // imInit (triggers delay-loaded FFmpeg DLL preload from <plugin_dir>\ffmpeg\)
    imImportInfoRec importInfo{};
    const prMALError initErr = entry(imInit, &stdParms, &importInfo, nullptr);
    check(initErr == imIsCacheable || initErr == malNoError,
          "imInit failed with code " + std::to_string(initErr));
    check(importInfo.avoidAudioConform == kPrTrue, "avoidAudioConform should be kPrTrue");
    check(importInfo.priority == 0, "priority should be 0");

    // imGetIndFormat enumeration
    int fmtCount = 0;
    for (csSDK_size_t idx = 0; idx < 32; ++idx) {
        imIndFormatRec fmtRec{};
        const prMALError fErr = entry(imGetIndFormat, &stdParms, reinterpret_cast<void*>(idx), &fmtRec);
        if (fErr == imBadFormatIndex) {
            break;
        }
        check(fErr == malNoError, "imGetIndFormat unexpected error at index " + std::to_string(idx));
        std::cout << "  [Format #" << idx << "] " << fmtRec.FormatShortName
                  << " | " << fmtRec.FormatName << " | ext=" << fmtRec.PlatformExtension << "\n";
        ++fmtCount;
    }
    check(fmtCount == 9, "Expected 9 registered formats from imGetIndFormat, got " + std::to_string(fmtCount));

    // Exercise real fixtures through the .prm DLL
    verifyFileThroughPrm(entry, &stdParms, fixtureDir / "test_hires_96k_24bit_cue.flac", 'FLAC', 96000, 2, true, true);
    verifyFileThroughPrm(entry, &stdParms, fixtureDir / "test_stereo.mka",               'MKAA', 48000, 2, true, false);
    verifyFileThroughPrm(entry, &stdParms, fixtureDir / "test_stereo.wv",                'WVPK', 48000, 2, false, false);
    verifyFileThroughPrm(entry, &stdParms, fixtureDir / "test_stereo.tta",               'TTAA', 48000, 2, false, false);
    verifyFileThroughPrm(entry, &stdParms, fixtureDir / "test_stereo.ogg",               'OGGV', 48000, 2, false, false);
    verifyFileThroughPrm(entry, &stdParms, fixtureDir / "test_stereo.opus",              'OPUS', 48000, 2, false, false);
    verifyFileThroughPrm(entry, &stdParms, fixtureDir / "test_stereo.weba",              'WEBA', 48000, 2, false, false);
    verifyFileThroughPrm(entry, &stdParms, fixtureDir / "test_51.flac",                  'FLAC', 48000, 6, false, false);
    verifyFileThroughPrm(entry, &stdParms, fixtureDir / "test_71.flac",                  'FLAC', 48000, 8, false, false);
    verifyFileThroughPrm(entry, &stdParms, fixtureDir / L"中文测试_无损音频.flac",         'FLAC', 48000, 2, false, false);

    // imShutdown
    check(entry(imShutdown, &stdParms, nullptr, nullptr) == malNoError, "imShutdown failed");

    // Memory leak check across all clips
    check(gLiveHandles.load() == 0, "Leaked Premiere memory handles: " + std::to_string(gLiveHandles.load()));
    check(gLivePtrs.load() == 0, "Leaked Premiere memory ptrs: " + std::to_string(gLivePtrs.load()));

    FreeLibrary(hMod);

    if (gFailures == 0) {
        std::cout << "\nALL PRM HOST INTEGRATION TESTS PASSED (0 leaks, /DELAYLOAD verified)!\n";
        return 0;
    }
    std::cerr << "\nPRM HOST TESTS FAILED: " << gFailures << " failure(s).\n";
    return 1;
}
