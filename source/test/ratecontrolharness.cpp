/****************************************************************************
 * Copyright (C) 2026 x265 project
 * This program is free software; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation; either version 2 of the License, or
 * (at your option) any later version.
 *****************************************************************************/

#include "encoder.h"
#include "frameencoder.h"
#include "framedata.h"
#include "param.h"

#include <array>
#include <atomic>
#include <cstdio>
#include <filesystem>
#include <memory>
#include <vector>

#if !EXPORT_C_API
namespace X265_NS {
const x265_api* x265_api_get(int bitDepth);
}
#endif

using namespace X265_NS;

namespace {

class SbrcProbe : public RateControl
{
public:
    SbrcProbe(x265_param& param, Encoder* encoder) : RateControl(param, encoder)
    {
        m_sliceType = P_SLICE;
        m_predType = getPredictorType(X265_TYPE_P, P_SLICE);
        m_vbvMaxRate = 100000;
        m_currentSatd = 1000;
        initFramePredictors();
    }

    double tune(Frame& frame) { return tuneQscaleForSBRC(&frame, 1.0); }

    int start(Frame& frame, int order, bool keyframe = false)
    {
        RateControlEntry entry;
        frame.m_encodeOrder = entry.encodeOrder = order;
        frame.m_lowres.bKeyframe = keyframe;
        startSbrcSegment(frame, entry);
        return entry.sbrcSegmentStart;
    }

    int segmentFrames() const { return m_sbrcSegmentFrames; }
    void startZoneHistory(int order) { m_zoneResetOrder = order; }
    using RateControl::snapshotAbrState;
};

bool check(bool good, const char* message)
{
    if (!good)
        fprintf(stderr, "Rate control regression: %s\n", message);
    return good;
}

bool testSharedCutree(const x265_api* api)
{
    namespace fs = std::filesystem;
    constexpr int width = 128, height = 96, frames = 10;
    const fs::path directory = ".tmp-x265-shared-cutree-" + std::to_string(x265_mdate());
    std::error_code error;
    if (!check(fs::create_directory(directory, error), "create shared CU-tree test directory"))
        return false;
    const std::string stats = (directory / "shared.stats").string();
    const std::string cutree = stats + ".cutree";
    x265_param param;
    api->param_default(&param);
    api->param_parse(&param, "pools", "none");
    param.logLevel = X265_LOG_ERROR;
    param.sourceWidth = width;
    param.sourceHeight = height;
    param.sourceBitDepth = param.internalBitDepth = api->bit_depth;
    param.fpsNum = 24;
    param.fpsDenom = 1;
    param.frameNumThreads = 1;
    param.lookaheadDepth = 5;
    param.bframes = 0;
    param.keyframeMin = 1;
    param.keyframeMax = 2;
    param.totalFrames = frames;
    param.rc.rateControlMode = X265_RC_ABR;
    param.rc.bitrate = 250;
    param.rc.bEnableSlowFirstPass = 1;
    param.rc.dataShareMode = X265_SHARE_MODE_SHAREDMEM;
    std::snprintf(param.rc.statFileName, sizeof(param.rc.statFileName), "%s", stats.c_str());
    using EncoderPtr = std::unique_ptr<x265_encoder, decltype(api->encoder_close)>;
    auto encode = [&](EncoderPtr& encoder, std::vector<uint8_t>& bytes)
    {
        if (!encoder)
            return false;
        x265_picture pic{};
        api->picture_init(&param, &pic);
        std::array<pixel, width * height * 3 / 2> pixels;
        pixels.fill(1 << (X265_DEPTH - 1));
        pic.planes[0] = pixels.data();
        pic.planes[1] = pixels.data() + width * height;
        pic.planes[2] = pixels.data() + width * height * 5 / 4;
        pic.stride[0] = width * sizeof(pixel);
        pic.stride[1] = pic.stride[2] = width * sizeof(pixel) / 2;
        int encoded = 0;
        for (int frame = 0; ; ++frame)
        {
            if (frame < frames)
            {
                pic.pts = frame;
                for (int y = 0; y < height; ++y)
                    for (int x = 0; x < width; ++x)
                        pixels[y * width + x] = pixel(((x * 7 + y * 3 + frame * 11) & 255) << (X265_DEPTH - 8));
            }
            x265_nal* nals = nullptr;
            uint32_t count = 0;
            const int result = api->encoder_encode(encoder.get(), &nals, &count, frame < frames ? &pic : nullptr, nullptr);
            if (result < 0)
                return false;
            for (uint32_t i = 0; i < count; ++i)
                bytes.insert(bytes.end(), nals[i].payload, nals[i].payload + nals[i].sizeBytes);
            encoded += result;
            if (frame >= frames && !result)
                return encoded == frames;
        }
    };

    std::vector<uint8_t> firstPass, mapped, secondMapped, streamed;
    param.rc.bStatWrite = 1;
    EncoderPtr writer(api->encoder_open(&param), api->encoder_close);
    const bool published = encode(writer, firstPass);
    writer.reset();
    bool ok = check(published && fs::is_regular_file(cutree, error), "shared first pass must publish a CU-tree file");
    if (ok)
    {
        param.rc.bStatWrite = 0;
        param.rc.bStatRead = 1;
        EncoderPtr reader(api->encoder_open(&param), api->encoder_close);
        EncoderPtr secondReader(api->encoder_open(&param), api->encoder_close);
        param.rc.dataShareMode = X265_SHARE_MODE_FILE;
        EncoderPtr fileReader(api->encoder_open(&param), api->encoder_close);
        ok = check(encode(reader, mapped) && encode(secondReader, secondMapped) && encode(fileReader, streamed) &&
                   !mapped.empty() && mapped == secondMapped && mapped == streamed,
                   "two unnamed readers must read independently after the producer closes");
    }

    fs::remove(cutree, error);
    fs::remove(stats, error);
    fs::remove(directory, error);
    return ok;
}

} // namespace

bool testRateControlRegressions()
{
    x265_param param;
    PARAM_NS::x265_param_default(&param);
    param.sourceWidth = param.sourceHeight = 128;
    param.fpsNum = 24;
    param.fpsDenom = 1;
    param.keyframeMax = 24;
    param.totalFrames = 50;
    param.lookaheadDepth = 4;
    param.frameNumThreads = 1;
    param.bEnableSBRC = 1;
    param.rc.aqMode = 0;

    const auto encoder = std::make_unique<Encoder>();
    const auto worker = std::make_unique<FrameEncoder>();
    encoder->m_frameEncoder[0] = worker.get();
    SbrcProbe rc(param, encoder.get());
    Frame frame;

    rc.start(frame, 23);
    rc.m_segDur = 23 * rc.m_frameDuration;
    rc.m_encodedSegmentBits = 150000;
    if (!check(rc.tune(frame) > 1, "empty lookahead must act on an overspent budget"))
        return false;

    rc.m_encodedSegmentBits = 90000;
    frame.m_lowres.plannedType[0] = X265_TYPE_BREF;
    frame.m_lowres.plannedSatd[0] = int64_t(150000) << (X265_DEPTH - 8);
    if (!check(rc.tune(frame) == 1, "lookahead from the next segment must be excluded"))
        return false;

    frame.m_lowres.plannedType[0] = X265_TYPE_AUTO;
    rc.start(frame, 22);
    rc.m_segDur = 22 * rc.m_frameDuration;
    rc.m_encodedSegmentBits = 97500;
    if (!check(rc.tune(frame) == 1, "the current frame must not be extrapolated twice"))
        return false;

    rc.start(frame, 24);
    rc.m_segDur = 0;
    rc.m_encodedSegmentBits = 0;
    rc.m_currentSatd = 6500;
    double knownQ = rc.tune(frame);
    param.totalFrames = 0;
    if (!check(knownQ == 1 && rc.tune(frame) == knownQ, "unknown length must retain the full-segment allowance"))
        return false;

    param.totalFrames = 50;
    rc.start(frame, 48);
    if (!check(rc.tune(frame) > 1, "two-frame tail must use its own duration"))
        return false;

    rc.start(frame, 25);
    rc.m_currentSatd = 1000;
    auto& entry = worker->m_rce;
    std::atomic_ref<bool>(entry.isActive).store(true);
    entry.frameSizePlanned = 195000;
    entry.encodeOrder = 23;
    entry.sbrcSegmentStart = 0;
    if (!check(rc.tune(frame) == 1, "an active frame from the previous segment must be excluded"))
        return false;
    entry.encodeOrder = 24;
    entry.sbrcSegmentStart = 24;
    if (!check(rc.tune(frame) > 1, "an active frame in this segment must count toward its budget"))
        return false;

    // Isolate rateControlEnd's accounting from the row and VBV state of a real encode.
    FrameData data;
    frame.m_encData = &data;
    data.m_avgQpRc = 0;
    rc.m_isAbr = false;
    rc.m_startEndOrder.set(2 * frame.m_encodeOrder);
    int filler = 0;
    entry.encodeOrder = 23;
    entry.sbrcSegmentStart = 0;
    rc.rateControlEnd(&frame, 80, &entry, &filler);
    if (!check(rc.m_encodedSegmentBits == 0 && rc.m_segDur == 0, "an old completion must not count in the new segment"))
        return false;
    entry.encodeOrder = 24;
    entry.sbrcSegmentStart = 24;
    rc.rateControlEnd(&frame, 100, &entry, &filler);
    if (!check(rc.m_encodedSegmentBits == 100 && rc.m_segDur == rc.m_frameDuration,
               "a completion in the current segment must count once"))
        return false;

    rc.m_isAbr = true;
    rc.m_isAbrReset = false;
    RcStats frameStats{};
    frame.m_rcData = &frameStats;
    rc.m_wantedBitsWindow = 240;
    rc.m_totalBits = 180;
    rc.m_encodedBits = 160;
    rc.m_cplxrSum = 20;
    rc.snapshotAbrState(frameStats);
    rc.m_wantedBitsWindow = 300;
    rc.m_totalBits = 0;
    rc.m_encodedBits = 0;
    rc.m_cplxrSum = 1;
    rc.startZoneHistory(24);
    entry.encodeOrder = 23;
    rc.rateControlEnd(&frame, 80, &entry, &filler);
    if (!check(rc.m_totalBits == 0 && rc.m_encodedBits == 0 && rc.m_cplxrSum == 1,
               "an old completion must not update new zone history"))
        return false;
    if (!check(frameStats.wantedBitsWindow == 240 && frameStats.totalBits == 180 &&
               frameStats.encodedBits == 160 && frameStats.cplxrSum == 20,
               "an old completion must retain its own frame-start history"))
        return false;
#if EXPORT_C_API
    const x265_api* api = x265_api_get(0);
#else
    const x265_api* api = X265_NS::x265_api_get(0);
#endif
    if (!check(api != nullptr, "get public API for CU-tree regressions") || !testSharedCutree(api))
        return false;

    x265_param zoneParams[2] = {};
    x265_zone zones[2] = {};
    zones[0].startFrame = 13;
    zones[1].startFrame = 31;
    zones[0].zoneParam = &zoneParams[0];
    zones[1].zoneParam = &zoneParams[1];
    param.rc.zonefileCount = 2;
    param.rc.zones = zones;
    SbrcProbe zoned(param, encoder.get());
    if (!zoned.init(SPS{}))
        return false;

    if (!check(zoned.start(frame, 0, true) == 0 && zoned.segmentFrames() == 13,
               "a segment before the first zone must stop at its start"))
        return false;
    param.keyframeMax = 18;
    if (!check(zoned.start(frame, 13, true) == 13 && zoned.segmentFrames() == 18,
               "a zone must start a segment with the next zone as its limit"))
        return false;
    zoned.m_encodedSegmentBits = 41920;
    param.keyframeMax = 19;
    if (!check(zoned.start(frame, 19) == 13 && zoned.m_encodedSegmentBits == 41920 && zoned.segmentFrames() == 18,
               "keyint changes must preserve an active segment's accounting"))
        return false;
    if (!check(zoned.start(frame, 31, true) == 31 && zoned.segmentFrames() == 19 && zoned.m_encodedSegmentBits == 0,
               "the last zone must start a new segment and stop at the end of the stream"))
        return false;

    zoneParams[0].radl = zoneParams[1].radl = 2;
    param.keyframeMax = 24;
    SbrcProbe radl(param, encoder.get());
    return radl.init(SPS{}) &&
        check(radl.start(frame, 0, true) == 0 && radl.segmentFrames() == 15 &&
              radl.start(frame, 15, true) == 15 && radl.segmentFrames() == 18 &&
              radl.start(frame, 33, true) == 33 && radl.segmentFrames() == 17,
              "zone budget boundaries must include RADL before the IDR");
}
