/****************************************************************************
 * Copyright (C) 2026 x265 project
 *
 * This program is free software; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation; either version 2 of the License, or
 * (at your option) any later version.
 *****************************************************************************/

#include "common.h"
#include "analysis.h"
#include "encoder.h"
#include "frame.h"
#include "framedata.h"
#include "param.h"
#include "picyuv.h"
#include "primitives.h"
#include "rdcost.h"
#include "ratecontrol.h"
#include "slicetype.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <memory>
#include <string>

using namespace X265_NS;

namespace X265_NS {
void weightAnalyse(Slice& slice, Frame& frame, x265_param& param);
#if !EXPORT_C_API
const x265_api* x265_api_get(int bitDepth);
#endif
}

static bool testStatsFilenameCapacity()
{
    x265_param param;
    PARAM_NS::x265_param_default(&param);
    char name[sizeof(param.rc.statFileName) + 1];
    std::memset(name, 'a', sizeof(name));
    name[sizeof(name) - 2] = '\0';
    const bool fits = PARAM_NS::x265_param_parse(&param, "stats", name) == 0 &&
                      std::strcmp(param.rc.statFileName, name) == 0;
    name[sizeof(name) - 2] = 'a';
    name[sizeof(name) - 1] = '\0';
    name[0] = 'b';
    const bool rejects = PARAM_NS::x265_param_parse(&param, "stats", name) == X265_PARAM_BAD_VALUE &&
                         param.rc.statFileName[0] == 'a' &&
                         std::strlen(param.rc.statFileName) == sizeof(param.rc.statFileName) - 1;
    if (!fits || !rejects)
        std::fprintf(stderr, "Unexpected stats filename capacity or truncation\n");
    return fits && rejects;
}

static bool testCompactMaskingStrength()
{
    const char* zeros = "100,0,0,100,0,0,100,0,0,100,0,0,100,0,0,100,0,0";
    const struct { const char* mode; const char* nonzero; const char* compact; std::string expanded; } cases[] = {
        { "1", "600,4,6", "600,0,0", zeros },
        { "2", "600,4,6", "600,0,0", zeros },
        { "3", "600,4,6,600,4,6", "600,0,0,600,0,0", std::string(zeros) + "," + zeros },
    };

    for (auto parse : { PARAM_NS::x265_param_parse, PARAM_NS::x265_scenecut_aware_qp_param_parse })
    {
        for (const auto& test : cases)
        {
            x265_param compact, expanded;
            PARAM_NS::x265_param_default(&compact);
            if (parse(&compact, "scenecut-aware-qp", test.mode) != 0 ||
                compact.fwdRefQpDelta[0] != 5 || compact.fwdNonRefQpDelta[0] != 6.5 ||
                compact.bwdRefQpDelta[0] != -1 || compact.bwdNonRefQpDelta[0] != -1)
            {
                std::printf("masking-strength mode %s lost default offsets\n", test.mode);
                return false;
            }
            expanded = compact;
            if (parse(&compact, "masking-strength", test.nonzero) != 0 ||
                parse(&compact, "masking-strength", test.compact) != 0 ||
                parse(&expanded, "masking-strength", test.expanded.c_str()) != 0 ||
                ((compact.bEnableSceneCutAwareQp & FORWARD) && compact.fwdMaxScenecutWindow != 600) ||
                ((compact.bEnableSceneCutAwareQp & BACKWARD) && compact.bwdMaxScenecutWindow != 600) ||
                compact.fwdMaxScenecutWindow != expanded.fwdMaxScenecutWindow ||
                compact.bwdMaxScenecutWindow != expanded.bwdMaxScenecutWindow ||
                !std::equal(compact.fwdScenecutWindow, compact.fwdScenecutWindow + 6, expanded.fwdScenecutWindow) ||
                !std::equal(compact.bwdScenecutWindow, compact.bwdScenecutWindow + 6, expanded.bwdScenecutWindow) ||
                !std::equal(compact.fwdRefQpDelta, compact.fwdRefQpDelta + 6, expanded.fwdRefQpDelta) ||
                !std::equal(compact.fwdNonRefQpDelta, compact.fwdNonRefQpDelta + 6, expanded.fwdNonRefQpDelta) ||
                !std::equal(compact.bwdRefQpDelta, compact.bwdRefQpDelta + 6, expanded.bwdRefQpDelta) ||
                !std::equal(compact.bwdNonRefQpDelta, compact.bwdNonRefQpDelta + 6, expanded.bwdNonRefQpDelta))
            {
                std::printf("masking-strength mode %s did not apply compact zero offsets\n", test.mode);
                return false;
            }
        }

        x265_param backward;
        PARAM_NS::x265_param_default(&backward);
        const auto fallsBack = [](double delta) { return delta < 0; };
        if (parse(&backward, "scenecut-aware-qp", "2") != 0 ||
            parse(&backward, "masking-strength", "600,-1,-1") != 0 ||
            !std::all_of(backward.bwdRefQpDelta, backward.bwdRefQpDelta + 6, fallsBack) ||
            !std::all_of(backward.bwdNonRefQpDelta, backward.bwdNonRefQpDelta + 6, fallsBack))
        {
            std::printf("masking-strength lost backward offset fallbacks\n");
            return false;
        }
    }

    return true;
}

static bool testFiniteAdaptiveQuantAndCuTreeOptions()
{
    x265_param defaults;
    PARAM_NS::x265_param_default(&defaults);
    defaults.sourceWidth = defaults.sourceHeight = 64;
    defaults.fpsNum = 25;
    defaults.fpsDenom = 1;
    defaults.logLevel = X265_LOG_NONE;
    defaults.rc.aqMode = X265_AQ_AUTO_VARIANCE_BIASED;
    defaults.rc.limitAq1 = 1;

    using RateControlOptions = decltype(defaults.rc);
    const struct {
        const char* name;
        double RateControlOptions::*option;
        double min, max;
        double extraBoundary = -0.0;
    } cases[] = {
        { "aq-bias-strength", &RateControlOptions::aqBiasStrength, 0, 3 },
        { "limit-aq1-strength", &RateControlOptions::limitAq1Strength, 0, 3 },
        { "cutree-minqpoffs", &RateControlOptions::cuTreeMinQpOffset, -QP_MAX_MAX, QP_MIN },
        { "cutree-maxqpoffs", &RateControlOptions::cuTreeMaxQpOffset, QP_MIN, QP_MAX_MAX },
        { "cutree-strength", &RateControlOptions::cuTreeStrength, 0, 3, -1 },
        { "qcomp", &RateControlOptions::qCompress, 0.5, 1, 0.6 },
    };
    const struct {
        const char* name;
        uint64_t bits;
    } nonfiniteValues[] = {
        { "NaN", 0x7ff8000000000000ULL },
        { "-NaN", 0xfff8000000000000ULL },
        { "+Inf", 0x7ff0000000000000ULL },
        { "-Inf", 0xfff0000000000000ULL },
    };

    bool ok = true;
    for (const auto& test : cases)
    {
        for (const auto& nonfinite : nonfiniteValues)
        {
            x265_param param = defaults;
            std::memcpy(&(param.rc.*test.option), &nonfinite.bits, sizeof(nonfinite.bits));
            if (!x265_check_params(&param))
            {
                std::fprintf(stderr, "%s accepts %s assigned through x265_param\n", test.name, nonfinite.name);
                ok = false;
            }
        }
        for (double invalid : { test.min - 2, test.min - 0.5, test.max + 0.1 })
        {
            x265_param param = defaults;
            param.rc.*test.option = invalid;
            if (!x265_check_params(&param))
            {
                std::fprintf(stderr, "%s accepts out-of-range value %g\n", test.name, invalid);
                ok = false;
            }
        }
        for (double boundary : { test.min, test.max, (test.min + test.max) / 2, test.extraBoundary })
        {
            x265_param param = defaults;
            param.rc.*test.option = boundary;
            if (x265_check_params(&param))
            {
                std::fprintf(stderr, "%s rejects valid boundary %g\n", test.name, boundary);
                ok = false;
            }
        }
    }
    return ok;
}

static bool testCuTreeStrength()
{
#if EXPORT_C_API
    const x265_api* api = x265_api_get(0);
#else
    const x265_api* api = X265_NS::x265_api_get(0);
#endif
    if (!api)
        return false;

    const struct {
        const char* name;
        const char* options[3][2];
        double expected;
        double requested = -1.0;
        bool hevcAq = false;
        bool direct = false;
        bool cqp = false;
    } cases[] = {
        { "default", {}, 2.0 },
        { "repeated qcomp", { { "qcomp", "0.5" }, { "qcomp", "0.75" } }, 1.25 },
        { "qcomp before HEVC AQ", { { "qcomp", "0.75" }, { "hevc-aq", "1" } }, 1.5, -1.0, true },
        { "HEVC AQ before qcomp", { { "hevc-aq", "1" }, { "qcomp", "0.75" } }, 1.5, -1.0, true },
        { "strength before qcomp", { { "cutree-strength", "1.75" }, { "qcomp", "0.75" } }, 1.75, 1.75 },
        { "qcomp before strength", { { "qcomp", "0.75" }, { "cutree-strength", "1.75" } }, 1.75, 1.75 },
        { "zero before repeated qcomp", { { "cutree-strength", "-0" }, { "qcomp", "0.5" }, { "qcomp", "0.75" } }, 0.0, 0.0 },
        { "restore auto", { { "cutree-strength", "1.75" }, { "qcomp", "0.75" }, { "cutree-strength", "-1" } }, 1.25 },
        { "direct API auto", {}, 1.5, -1.0, true, true },
        { "direct API CQP", {}, 1.25, -1.0, false, true, true },
    };
    auto checkSerialized = [](x265_param& param, const char* name, const char* phase, double expected) {
        char* options = x265_param2string(&param, 0, 0);
        const char* field = options ? std::strstr(options, " cutree-strength=") : nullptr;
        double value;
        char end;
        const bool matches = field && std::sscanf(field, " cutree-strength=%lf%c", &value, &end) == 2 &&
                             end == ' ' && std::fabs(value - expected) < 1e-12;
        X265_FREE(options);
        if (!matches)
            std::fprintf(stderr, "CU-tree strength: %s %s serialization expected %g\n", name, phase, expected);
        return matches;
    };
    bool ok = true;
    for (const auto& test : cases)
    {
        x265_param param;
        api->param_default(&param);
        param.sourceWidth = param.sourceHeight = 64;
        param.fpsNum = 25;
        param.fpsDenom = 1;
        param.frameNumThreads = 1;
        std::memcpy(param.numaPools, "none", sizeof("none"));
        param.logLevel = X265_LOG_NONE;

        if (test.direct)
        {
            param.rc.qCompress = 0.75;
            param.rc.hevcAq = 1;
            if (test.cqp)
                param.rc.rateControlMode = X265_RC_CQP;
        }
        bool parsed = true;
        for (const auto& option : test.options)
        {
            if (option[0] && api->param_parse(&param, option[0], option[1]))
                parsed = false;
        }
        if (parsed)
            ok = checkSerialized(param, test.name, "before open", test.cqp ? 1.5 : test.expected) && ok;
        x265_encoder* encoder = parsed ? api->encoder_open(&param) : nullptr;
        if (!encoder)
        {
            std::fprintf(stderr, "CU-tree strength: setup failed for %s\n", test.name);
            ok = false;
            continue;
        }
        x265_param actual{};
        api->encoder_parameters(encoder, &actual);
        ok = checkSerialized(actual, test.name, "after open", test.expected) && ok;
        api->encoder_close(encoder);
        if (!(std::fabs(actual.rc.cuTreeStrength - test.expected) < 1e-12) ||
            param.rc.cuTreeStrength != test.requested || !!actual.rc.hevcAq != test.hevcAq)
        {
            std::fprintf(stderr, "CU-tree strength: %s got %g (requested %g, HEVC AQ %d), expected %g (%g, %d)\n",
                         test.name, actual.rc.cuTreeStrength, param.rc.cuTreeStrength, actual.rc.hevcAq,
                         test.expected, test.requested, test.hevcAq);
            ok = false;
        }
    }
    return ok;
}

#if X265_DEPTH == 10
static bool testUhdBlurayResolutions()
{
#if EXPORT_C_API
    const x265_api* api = x265_api_get(0);
#else
    const x265_api* api = X265_NS::x265_api_get(0);
#endif
    if (!api)
        return false;

    const struct { int width, height, enabled; } cases[] = {
        { 1920, 1080, 1 },
        { 3840, 2160, 1 },
        { 1920, 2160, 0 },
        { 3840, 1080, 0 },
        { 1280, 720, 0 },
    };
    bool ok = true;
    for (const auto& test : cases)
    {
        x265_param param;
        if (api->param_default_preset(&param, "ultrafast", nullptr) < 0)
            return false;
        param.sourceWidth = test.width;
        param.sourceHeight = test.height;
        param.fpsNum = 24;
        param.fpsDenom = 1;
        param.uhdBluray = 1;
        param.vui.colorPrimaries = param.vui.transferCharacteristics = param.vui.matrixCoeffs = 1; // BT.709
        param.bEnableWavefront = 0;
        param.frameNumThreads = 1;
        std::memcpy(param.numaPools, "none", sizeof("none"));
        param.logLevel = X265_LOG_NONE;

        std::unique_ptr<x265_encoder, decltype(api->encoder_close)> encoder(api->encoder_open(&param), api->encoder_close);
        if (!encoder)
        {
            std::fprintf(stderr, "UHD Blu-ray: setup failed for %dx%d\n", test.width, test.height);
            ok = false;
            continue;
        }

        x265_param actual{};
        api->encoder_parameters(encoder.get(), &actual);
        if (actual.uhdBluray != test.enabled)
        {
            std::fprintf(stderr, "UHD Blu-ray: %dx%d gave uhd-bd=%d, expected %d\n",
                         test.width, test.height, actual.uhdBluray, test.enabled);
            ok = false;
        }
    }
    return ok;
}
#endif

static bool testHdr10PresetOrder()
{
#if EXPORT_C_API
    const x265_api* api = x265_api_get(0);
#else
    const x265_api* api = X265_NS::x265_api_get(0);
#endif
    if (!api)
        return false;
    const struct { const char* preset; bool explicitPq; int csp; bool requested; bool pq; int dolbyProfile; } cases[] = {
        { "BT2100_PQ_YCC", false, X265_CSP_I420, true, true, 0 },
        { "", true, X265_CSP_I420, true, true, 0 },
        { "BT709_YCC", true, X265_CSP_I420, true, false, 0 },
        { "BT2100_PQ_YCC", false, X265_CSP_I420, false, true, 0 },
        { "BT2100_PQ_YCC", false, X265_CSP_I444, true, true, 0 },
        { "", false, X265_CSP_I420, true, false, 0 },
        { "BT709_YCC", false, X265_CSP_I420, true, true, 81 },
        { "BT2100_PQ_YCC", false, X265_CSP_I420, true, false, 82 },
        { "BT2100_PQ_YCC", false, X265_CSP_I420, true, false, 84 },
    };
    for (const auto& test : cases)
    {
        if (test.dolbyProfile && X265_DEPTH != 10)
            continue;
        x265_param param;
        api->param_default_preset(&param, "ultrafast", nullptr);
        param.sourceWidth = param.sourceHeight = 64;
        param.fpsNum = 24;
        param.fpsDenom = 1;
        param.frameNumThreads = 1;
        param.bEnableWavefront = 0;
        std::memcpy(param.numaPools, "none", sizeof("none"));
        param.logLevel = X265_LOG_NONE;
        param.internalCsp = test.csp;
        param.bHDR10Opt = test.requested;
        if (test.dolbyProfile)
        {
            param.dolbyProfile = test.dolbyProfile;
            param.rc.vbvBufferSize = 2000;
            param.rc.vbvMaxBitrate = 1000;
            if (test.dolbyProfile == 81)
                std::snprintf(param.masteringDisplayColorVolume, sizeof(param.masteringDisplayColorVolume),
                              "%s", "G(13250,34500)B(7500,3000)R(34000,16000)WP(15635,16450)L(10000000,1)");
        }
        std::snprintf(param.videoSignalTypePreset, sizeof(param.videoSignalTypePreset), "%s", test.preset);
        if (test.explicitPq)
        {
            param.vui.colorPrimaries = param.vui.matrixCoeffs = 9;
            param.vui.transferCharacteristics = 16;
        }
        std::unique_ptr<x265_encoder, decltype(api->encoder_close)> encoder(api->encoder_open(&param), api->encoder_close);
        if (!encoder)
        {
            std::fprintf(stderr, "Failed to open HDR10 preset %s, Dolby profile %d\n", test.preset, test.dolbyProfile);
            return false;
        }
        x265_param actual{};
        api->encoder_parameters(encoder.get(), &actual);
        const bool expected = test.requested && test.pq && test.csp == X265_CSP_I420 && X265_DEPTH == 10;
        const int expectedPrimaries = test.dolbyProfile == 82 ? 1 : 9;
        const int expectedTransfer = test.dolbyProfile == 82 ? 1 : test.dolbyProfile == 84 ? 18 : 16;
        if (!!actual.bHDR10Opt != expected || (test.pq &&
            (actual.vui.colorPrimaries != 9 || actual.vui.transferCharacteristics != 16 || actual.vui.matrixCoeffs != 9)) ||
            (test.dolbyProfile && (actual.vui.colorPrimaries != expectedPrimaries ||
             actual.vui.transferCharacteristics != expectedTransfer || actual.vui.matrixCoeffs != expectedPrimaries)))
        {
            std::fprintf(stderr, "HDR10 preset %s, Dolby profile %d: got hdr10-opt %d, expected %d\n",
                         test.preset, test.dolbyProfile, actual.bHDR10Opt, expected);
            return false;
        }
    }
    return true;
}

static bool testAqBiasPropagation()
{
#if EXPORT_C_API
    const x265_api* api = x265_api_get(0);
#else
    const x265_api* api = X265_NS::x265_api_get(0);
#endif
    if (!api)
        return false;
    for (int mode : { X265_AQ_AUTO_VARIANCE_BIASED, X265_AQ_EDGE_BIASED })
    {
        x265_param param;
        api->param_default_preset(&param, "ultrafast", nullptr);
        param.sourceWidth = param.sourceHeight = 64;
        param.fpsNum = 24;
        param.fpsDenom = 1;
        param.frameNumThreads = 1;
        param.bEnableWavefront = 0;
        std::memcpy(param.numaPools, "none", sizeof("none"));
        param.logLevel = X265_LOG_NONE;
        param.bframes = param.lookaheadDepth = param.rc.cuTree = 0;
        param.rc.aqMode = mode;
        param.rc.aqStrength = 1;
        param.rc.aqBiasStrength = 1;
        std::unique_ptr<x265_encoder, decltype(api->encoder_close)> encoder(api->encoder_open(&param), api->encoder_close);
        if (!encoder)
            return false;
        x265_param active{};
        api->encoder_parameters(encoder.get(), &active);
        x265_param zone = active;
        zone.rc.aqBiasStrength = 0;
        static_cast<Encoder*>(encoder.get())->configureZone(&active, &zone);
        if (zone.rc.aqBiasStrength != 0 || active.rc.aqBiasStrength != 0)
        {
            std::fprintf(stderr, "AQ bias lost in zone configuration (mode %d)\n", mode);
            return false;
        }
        api->encoder_parameters(encoder.get(), &param);
        param.rc.aqBiasStrength = 3;
        param.rc.aqStrength = 2;
        if (api->encoder_reconfig(encoder.get(), &param))
            return false;
        std::array<pixel, 64 * 64 + 2 * 32 * 32> pixels{};
        pixels.fill((pixel)(1 << (X265_DEPTH - 1)));
        x265_picture input;
        api->picture_init(&param, &input);
        input.planes[0] = pixels.data();
        input.planes[1] = pixels.data() + 64 * 64;
        input.planes[2] = pixels.data() + 64 * 64 + 32 * 32;
        input.stride[0] = 64 * sizeof(pixel);
        input.stride[1] = input.stride[2] = 32 * sizeof(pixel);
        for (int frame = 0; frame < 12; ++frame)
        {
            input.pts = frame;
            if (api->encoder_encode(encoder.get(), nullptr, nullptr, &input, nullptr) < 0)
                return false;
        }
        int encoded;
        do { encoded = api->encoder_encode(encoder.get(), nullptr, nullptr, nullptr, nullptr); } while (encoded > 0);
        if (encoded < 0)
            return false;
        api->encoder_parameters(encoder.get(), &active);
        if (active.rc.aqBiasStrength != 3 || active.rc.aqStrength != 2)
        {
            std::fprintf(stderr, "AQ bias lost in API reconfiguration (mode %d)\n", mode);
            return false;
        }
    }
    return true;
}

static bool testMcstfPendingReference()
{
    for (bool copied : { false, true })
    {
        OrigPicBuffer buffer;
        Frame pending, inputRef, originalRef, originalCurrent;
        FrameData data;
        Slice slice;
        TemporalFilter filter;
        int subsampled = true;
        filter.m_range = 1;
        pending.m_poc = 1;
        pending.m_mcstf = &filter;
        pending.m_encData = &data;
        data.m_slice = &slice;
        inputRef.m_poc = originalRef.m_poc = 0;
        originalCurrent.m_poc = 1;
        inputRef.m_refPicCnt[1] = originalRef.m_refPicCnt[1] = 1;
        originalCurrent.m_refPicCnt[1] = 2;
        originalRef.m_isSubSampled = &subsampled;
        buffer.addPicture(&inputRef);
        if (copied)
            buffer.addEncPictureToPicList(&originalRef);
        buffer.addEncPictureToPicList(&originalCurrent);

        // The last neighbour has been submitted, but its frame thread has not read it yet.
        buffer.setOrigPicList(&pending, 2);
        buffer.recycleOrigPicList();
        Frame& reference = copied ? originalRef : inputRef;
        PicList& list = copied ? buffer.m_mcstfOrigPicList : buffer.m_mcstfPicList;
        const bool retained = list.getPOCMCSTF(0) == &reference && ATOMIC_ADD(&reference.m_countRefEncoders, 0) == 1;
        OrigPicBuffer::releaseOrigPicList(&pending);
        OrigPicBuffer::releaseOrigPicList(&pending);
        buffer.recycleOrigPicList();
        const bool recycled = !list.getPOCMCSTF(0) && !ATOMIC_ADD(&reference.m_countRefEncoders, 0) &&
            (!copied || buffer.m_mcstfOrigPicFreeList.getPOCMCSTF(0) == &originalRef);
        if (!retained || !recycled)
            std::fprintf(stderr, "MCSTF pending reference: copied=%d, retained=%d, recycled=%d\n", copied, retained, recycled);
        while (!buffer.m_mcstfPicList.empty()) buffer.m_mcstfPicList.popBackMCSTF();
        while (!buffer.m_mcstfOrigPicList.empty()) buffer.m_mcstfOrigPicList.popBackMCSTF();
        while (!buffer.m_mcstfOrigPicFreeList.empty()) buffer.m_mcstfOrigPicFreeList.popBackMCSTF();
        if (!retained || !recycled)
            return false;
    }
    return true;
}

static bool testMcstfRangeFour()
{
#if EXPORT_C_API
    const x265_api* api = x265_api_get(0);
#else
    const x265_api* api = X265_NS::x265_api_get(0);
#endif
    if (!api)
        return false;

    constexpr int width = 64;
    constexpr int height = 64;
    constexpr int frames = 24;
    pixel luma[width * height];
    pixel chroma[width * height / 4];
    std::fill_n(chroma, width * height / 4, (pixel)(1 << (X265_DEPTH - 1)));

    for (int totalFrames : { frames, 0 })
    for (int frameThreads : { 1, 3 })
    for (int bframes : { 0, 6 })
    {
        x265_param param;
        if (api->param_default_preset(&param, "ultrafast", nullptr) < 0)
            return false;
        param.sourceWidth = width;
        param.sourceHeight = height;
        param.fpsNum = 24;
        param.fpsDenom = 1;
        param.totalFrames = totalFrames;
        param.frameNumThreads = frameThreads;
        param.bframes = bframes;
        param.bEnableWavefront = 0;
        param.bEnableTemporalFilter = 1;
        param.mcstfFrameRange = 4;
        param.lookaheadDepth = 7;
        param.keyframeMax = param.keyframeMin = 8;
        param.scenecutThreshold = 0;
        std::memcpy(param.numaPools, "none", sizeof("none"));
        param.logLevel = X265_LOG_NONE;

        std::unique_ptr<x265_encoder, decltype(api->encoder_close)> encoder(api->encoder_open(&param), api->encoder_close);
        if (!encoder)
        {
            std::fprintf(stderr, "MCSTF range 4: setup failed with totalFrames=%d, threads=%d, bframes=%d\n",
                         totalFrames, frameThreads, bframes);
            return false;
        }
        x265_param actual{};
        api->encoder_parameters(encoder.get(), &actual);
        if (!actual.bEnableTemporalFilter || actual.mcstfFrameRange != 4 ||
            actual.frameNumThreads != frameThreads || actual.bframes != X265_MAX(5, bframes))
        {
            std::fprintf(stderr, "MCSTF range 4: filter settings were not retained\n");
            return false;
        }

        x265_picture input, output{};
        api->picture_init(&actual, &input);
        input.planes[0] = luma;
        input.planes[1] = input.planes[2] = chroma;
        input.stride[0] = width * sizeof(pixel);
        input.stride[1] = input.stride[2] = input.stride[0] / 2;

        int encoded = 0;
        bool seenPoc[frames] = {};
        bool drained = false;
        for (int i = 0; i <= 2 * frames; i++)
        {
            const bool flushing = i >= frames;
            if (!flushing)
            {
                for (int y = 0; y < height; y++)
                    for (int x = 0; x < width; x++)
                        luma[y * width + x] = (pixel)(((x + i) * 13 + y * 7) & PIXEL_MAX);
                input.pts = i;
            }
            x265_nal* nals = nullptr;
            uint32_t count = 0;
            const int result = api->encoder_encode(encoder.get(), &nals, &count, flushing ? nullptr : &input, &output);
            if (!result && flushing)
            {
                drained = true;
                break;
            }
            if (result < 0 || result > 1 ||
                (result && (output.poc < 0 || output.poc >= frames || seenPoc[output.poc] || !nals || !count)))
            {
                std::fprintf(stderr, "MCSTF range 4: totalFrames=%d, threads=%d, bframes=%d, call %d returned %d for POC %d\n",
                             totalFrames, frameThreads, bframes, i, result, output.poc);
                return false;
            }
            if (result)
                seenPoc[output.poc] = true;
            encoded += result;
        }
        if (!drained || encoded != frames)
        {
            std::fprintf(stderr, "MCSTF range 4: totalFrames=%d, drained=%d, encoded %d of %d frames\n",
                         totalFrames, drained, encoded, frames);
            return false;
        }
    }
    return true;
}

static bool testSsimRdParsing()
{
    x265_param defaults;
    PARAM_NS::x265_param_default(&defaults);
    const struct {
        const char* name;
        const char* value;
        int expected;
    } cases[] = {
        { "ssim-rd", nullptr, 1 },
        { "ssim-rd", "true", 1 },
        { "ssim-rd", "1", 1 },
        { "ssim-rd", "yes", 1 },
        { "ssim-rd", "false", 0 },
        { "ssim-rd", "0", 0 },
        { "ssim-rd", "no", 0 },
        { "no-ssim-rd", nullptr, 0 },
        { "no-ssim-rd", "true", 0 },
        { "no-ssim-rd", "false", 1 },
        { "ssim-rd", "", -1 },
        { "ssim-rd", "2", -1 },
        { "ssim-rd", "truex", -1 },
        { "no-ssim-rd", "2", -1 },
    };
    for (int initial : { 0, 1 })
        for (const auto& test : cases)
        {
            x265_param param = defaults;
            param.bSsimRd = initial;
            param.psyRd = 3.0;
            const int result = PARAM_NS::x265_param_parse(&param, test.name, test.value);
            const bool invalid = test.expected < 0;
            if (result != (invalid ? X265_PARAM_BAD_VALUE : 0) ||
                param.bSsimRd != (invalid ? initial : test.expected) ||
                param.psyRd != (test.expected == 1 ? 0.0 : 3.0))
            {
                std::fprintf(stderr, "%s=%s (initial=%d) returned %d, ssim-rd=%d, psy-rd=%g\n",
                             test.name, test.value ? test.value : "(null)", initial,
                             result, param.bSsimRd, param.psyRd);
                return false;
            }
        }
    return true;
}

static bool testAqFastEdgeParsing()
{
    x265_param defaults;
    PARAM_NS::x265_param_default(&defaults);
    if (defaults.rc.aqFastEdge)
        return false;
    const struct {
        const char* name;
        const char* value;
        int expected;
    } cases[] = {
        { "aq-fast-edge", nullptr, 1 },
        { "aq-fast-edge", "false", 0 },
        { "aq-fast-edge", "1", 1 },
        { "no-aq-fast-edge", nullptr, 0 },
        { "no-aq-fast-edge", "false", 1 },
        { "aq-fast-edge", "", -1 },
        { "aq-fast-edge", "invalid", -1 },
        { "no-aq-fast-edge", "2", -1 },
    };
    for (auto parse : { PARAM_NS::x265_param_parse, PARAM_NS::x265_zone_param_parse })
        for (int initial : { 0, 1 })
            for (const auto& test : cases)
            {
                x265_param param = defaults;
                param.rc.aqFastEdge = initial;
                const int result = parse(&param, test.name, test.value);
                const bool invalid = test.expected < 0;
                if (result != (invalid ? X265_PARAM_BAD_VALUE : 0) ||
                    param.rc.aqFastEdge != (invalid ? initial : test.expected))
                {
                    std::fprintf(stderr, "%s=%s failed AQ fast-edge parsing (initial=%d, result=%d)\n",
                                 test.name, test.value ? test.value : "(null)", initial, result);
                    return false;
                }
            }
    return true;
}

static bool testPsyOptions()
{
    x265_param defaults;
    PARAM_NS::x265_param_default(&defaults);
    defaults.psyRd = 1.0;
    x265_param custom = defaults;
    if (PARAM_NS::x265_param_parse(&custom, "psy-iscale", "192") ||
        PARAM_NS::x265_param_parse(&custom, "psy-pscale", "128") ||
        PARAM_NS::x265_param_parse(&custom, "psy-bscale", "0"))
    {
        std::fprintf(stderr, "Failed to parse per-slice psy-rd scales\n");
        return false;
    }

    RDCost defaultCost, customCost;
    defaultCost.setPsyRdScale(defaults);
    customCost.setPsyRdScale(custom);
    SPS sps{};
    PPS pps{};
    Slice slice;
    slice.m_sps = &sps;
    slice.m_pps = &pps;
    const struct {
        SliceType type;
        int qp;
        uint32_t defaultWeight, customWeight;
    } cases[] = {
        { I_SLICE, 30, 8109, 16219 },
        { P_SLICE, 30, 21626, 10813 },
        { B_SLICE, 30, 25342, 0 },
        { I_SLICE, 40, 8013, 16028 },
        { P_SLICE, QP_MAX_SPEC, 0, 0 },
    };
    for (const auto& test : cases)
    {
        slice.m_sliceType = test.type;
        defaultCost.setQP(slice, test.qp);
        customCost.setQP(slice, test.qp);
        if (defaultCost.m_psyRd != test.defaultWeight || customCost.m_psyRd != test.customWeight)
        {
            std::fprintf(stderr, "Unexpected psy-rd scale for slice %d at QP %d: default %u, custom %u\n",
                         test.type, test.qp, defaultCost.m_psyRd, customCost.m_psyRd);
            return false;
        }
    }
    return true;
}

static bool testQScaleOptions()
{
    struct TestRateControl : RateControl
    {
        using RateControl::RateControl;
        using RateControl::getQScale;
    };

    x265_param* param = PARAM_NS::x265_param_alloc();
    if (!param)
        return false;
    PARAM_NS::x265_param_default(param);
    param->sourceWidth = param->sourceHeight = 64;
    param->fpsNum = 50;
    param->fpsDenom = 1;
    param->rc.qCompress = 0.5;
    param->rc.cuTree = 1;
    TestRateControl rc(*param, nullptr);

    RateControlEntry rce;
    rce.sliceType = P_SLICE;
    rce.coeffBits = 1;
    const double durationEstimate = std::sqrt(2.0);
    const double rateFactor = 2.0;
    const struct
    {
        int mode;
        int cuTree;
        int hevcAq;
        double complexity;
        double estimate;
    } cases[] = {
        { 0, 1, 0, 16.0, durationEstimate },
        { 0, 0, 0, 16.0, 4.0 },
        { 0, 1, 1, 16.0, 4.0 },
        { 1, 0, 1, 16.0, durationEstimate },
        { 2, 1, 0, 16.0, 4.0 },
        { 3, 1, 0, 16.0, durationEstimate },
        { 3, 1, 0, 0.25, 0.5 },
        { 4, 1, 0, 16.0, 4.0 },
        { 4, 1, 0, 0.25, durationEstimate },
        { 5, 1, 0, 16.0, durationEstimate },
    };

    bool ok = true;
    for (const auto& c : cases)
    {
        param->rc.qScaleMode = c.mode;
        param->rc.cuTree = c.cuTree;
        param->rc.hevcAq = c.hevcAq;
        rce.blurredComplexity = c.complexity;
        const double result = rc.getQScale(&rce, rateFactor);
        if (!(std::fabs(result - c.estimate / rateFactor) < 1e-12 &&
              std::fabs(rc.m_lastRceq - c.estimate) < 1e-12))
        {
            std::fprintf(stderr, "qscale mode %d, cuTree %d, hevcAq %d, complexity %g: expected %g, got %g\n",
                         c.mode, c.cuTree, c.hevcAq, c.complexity, c.estimate / rateFactor, result);
            ok = false;
        }
    }

    param->rc.qScaleMode = 1;
    param->rc.cuTree = 0;
    param->rc.hevcAq = 0;
    param->fpsNum = 2147483648U;
    param->fpsDenom = 67108864;
    const double largeFpsQScale = rc.getQScale(&rce, rateFactor);
    if (!(std::fabs(largeFpsQScale - std::sqrt(32.0 / 25.0) / rateFactor) < 1e-12))
    {
        std::fprintf(stderr, "qscale duration calculation failed for %u/%u fps: qscale %.17g\n",
                     param->fpsNum, param->fpsDenom, largeFpsQScale);
        ok = false;
    }

    rce.coeffBits = 0;
    rce.blurredComplexity = 0.0;
    rc.m_lastQScaleFor[P_SLICE] = 7.0;
    rc.m_lastRceq = 11.0;
    for (int mode = 0; mode <= 4; ++mode)
    {
        param->rc.qScaleMode = mode;
        if (rc.getQScale(&rce, rateFactor) != 7.0 || rc.m_lastRceq != 11.0)
        {
            std::fprintf(stderr, "qscale mode %d lost the zero-cost fallback\n", mode);
            ok = false;
        }
    }
    rc.destroy();
    PARAM_NS::x265_param_free(param);
    return ok;
}

static bool testPass2QScaleHistory()
{
    struct TestRateControl : RateControl
    {
        using RateControl::RateControl;
        using RateControl::analyseABR2Pass;
        using RateControl::getDiffLimitedQScale;
    };

    x265_param param;
    PARAM_NS::x265_param_default(&param);
    param.sourceWidth = param.sourceHeight = 64;
    param.fpsNum = 25;
    param.fpsDenom = 1;
    param.rc.rateControlMode = X265_RC_ABR;
    param.rc.bStatRead = 1;
    param.rc.pbFactor = 1.5;

    TestRateControl rc(param, nullptr);
    rc.m_lastNonBPictType = -1;
    rc.m_lastAccumPNorm = 1.0;
    rc.m_accumPNorm = 0.0;
    rc.m_accumPQp = 0.0;
    const struct {
        int type;
        bool reference;
        double input, expected;
    } cases[] = {
        { I_SLICE, true,  4.0, 4.0 },
        { P_SLICE, true,  6.0, 6.0 },
        { B_SLICE, true,  2.0, 6.0 },
        { B_SLICE, false, 2.0, 9.0 },
    };

    bool ok = true;
    for (const auto& test : cases)
    {
        RateControlEntry entry;
        entry.sliceType = test.type;
        entry.keptAsRef = test.reference;
        entry.coeffBits = 1;
        const double q = rc.getDiffLimitedQScale(&entry, test.input);
        if (q != test.expected)
        {
            std::fprintf(stderr, "Pass 2 slice type %d (reference=%d): expected qscale %g, got %g\n",
                         test.type, test.reference, test.expected, q);
            ok = false;
        }
    }
    rc.m_numEntries = 1;
    rc.m_rce2Pass = new (std::nothrow) RateControlEntry[1];
    if (!rc.m_rce2Pass)
    {
        rc.destroy();
        return false;
    }
    rc.m_rce2Pass[0].sliceType = B_SLICE;
    rc.m_rce2Pass[0].qScale = 1.0;
    rc.m_rce2Pass[0].coeffBits = 1;
    param.logLevel = X265_LOG_NONE;
    for (bool reference : { true, false })
    {
        rc.m_rce2Pass[0].keptAsRef = reference;
        if (rc.analyseABR2Pass(1000))
        {
            std::fprintf(stderr, "Pass 2 accepted an initial B frame (reference=%d)\n", reference);
            ok = false;
        }
    }
    rc.destroy();
    return ok;
}

static bool testBFrameCrfQScale()
{
    struct TestRateControl : RateControl
    {
        using RateControl::RateControl;
        using RateControl::rateEstimateQscale;
    };

    x265_param param;
    PARAM_NS::x265_param_default(&param);
    param.sourceWidth = param.sourceHeight = 64;
    param.fpsNum = 25;
    param.fpsDenom = 1;
    param.rc.rateControlMode = X265_RC_CRF;
    param.rc.qCompress = 0.5;
    param.bConfigRCFrame = 1;
    param.bEnableSBRC = 0;

    Frame current, refs[2];
    FrameData refData[2];
    Slice b, refSlices[2];
    current.m_targetCrf = 23;
    current.m_lowres.sliceType = X265_TYPE_B;
    b.m_sliceType = B_SLICE;
    b.m_poc = 1;
    for (int i = 0; i < 2; ++i)
    {
        refSlices[i].m_sliceType = P_SLICE;
        refSlices[i].m_poc = 2 * i;
        refData[i].m_slice = &refSlices[i];
        refData[i].m_avgQpRc = 23.0;
        refs[i].m_encData = &refData[i];
        b.m_refFrameList[i][0] = &refs[i];
    }

    TestRateControl rc(param, nullptr);
    rc.m_curSlice = &b;
    rc.m_sliceType = B_SLICE;
    rc.m_bRcReConfig = true;
    rc.m_isGrainEnabled = false;
    rc.m_predType = 0;
    rc.m_pred[0] = {};
    rc.m_pred[0].count = 1;
    rc.m_sliderPos = 0;
    std::fill_n(rc.m_satdCostWindow, 50, 0);

    const auto estimateWithReusedEntry = [&](int staleCost) {
        RateControlEntry entry;
        entry.sliceType = B_SLICE;
        entry.coeffBits = staleCost;
        entry.blurredComplexity = staleCost;
        return rc.rateEstimateQscale(&current, &entry);
    };

    bool ok = true;
    for (int mode = 2; mode <= 4; ++mode)
    {
        param.rc.qScaleMode = mode;
        current.m_targetQScaleMode = mode;
        rc.m_currentSatd = 64;
        const double first = estimateWithReusedEntry(0);
        const double reused = estimateWithReusedEntry(256);
        rc.m_currentSatd = 256;
        const double higher = estimateWithReusedEntry(256);
        if (!(std::fabs(first - reused) < 1e-9) || (mode != 3 && !(higher > reused)))
        {
            std::fprintf(stderr, "CRF B-frame qscale mode %d: fresh %g, reused %g, higher current SATD %g\n",
                         mode, first, reused, higher);
            ok = false;
        }
    }
    for (bool hevcAq : { false, true })
    {
        param.rc.cuTree = hevcAq;
        param.rc.hevcAq = hevcAq;
        rc.m_currentSatd = 64;
        param.rc.qScaleMode = current.m_targetQScaleMode = 2;
        const double expected = estimateWithReusedEntry(0);
        current.m_targetQScaleMode = 0;
        const double fresh = estimateWithReusedEntry(0);
        const double reused = estimateWithReusedEntry(256);
        if (!(std::fabs(fresh - expected) < 1e-9) || !(std::fabs(reused - expected) < 1e-9))
        {
            std::fprintf(stderr, "CRF B-frame qscale automatic complexity (HEVC AQ %d): expected %g, fresh %g, reused %g\n",
                         hevcAq, expected, fresh, reused);
            ok = false;
        }
    }
    rc.destroy();
    return ok;
}

static bool testAdaptiveQuantOptions(int qgSize)
{
    constexpr int width = 64;
    const int rows = width / (qgSize == 8 ? 8 : 16);
    const int blocks = rows * rows;
    x265_param param;
    PARAM_NS::x265_param_default(&param);
    param.sourceWidth = param.sourceHeight = width;
    param.internalCsp = X265_CSP_I420;
    param.rc.qgSize = qgSize;
    param.rc.aqMode = X265_AQ_EDGE;
    param.rc.limitAq1Strength = 1.25;
    param.bEnableWeightedPred = 1;

    Frame frame;
    if (!frame.create(&param, nullptr))
    {
        frame.destroy();
        std::fprintf(stderr, "Failed to create the AQ test frame\n");
        return false;
    }
    const int depthScale = 1 << (X265_DEPTH - 8);
    for (int plane = 0; plane < 3; ++plane)
    {
        const int planeWidth = plane ? width / 2 : width;
        const int stride = plane ? frame.m_fencPic->m_strideC : frame.m_fencPic->m_stride;
        pixel* samples = frame.m_fencPic->m_picOrg[plane];
        for (int y = 0; y < planeWidth; ++y)
            for (int x = 0; x < planeWidth; ++x)
                samples[y * stride + x] = (x < planeWidth / 2 ? (plane ? 64 : 16) :
                    (24 + ((x * x + (y + 3 * plane) * (5 * x + 13)) % 192))) * depthScale;
    }

    LookaheadTLD lookahead;
    const int lowresRows = frame.m_lowres.maxBlocksInRow;
    lookahead.init(lowresRows, lowresRows, lowresRows * lowresRows);
    using Offsets = std::array<double, (width / 8) * (width / 8)>;
    const auto run = [&](int mode, double strength, double bias, bool limit) {
        param.rc.aqMode = mode;
        param.rc.aqStrength = strength;
        param.rc.aqBiasStrength = bias;
        param.rc.limitAq1 = limit;
        lookahead.calcAdaptiveQuantFrame(&frame, &param);
        Offsets offsets{};
        std::copy_n(frame.m_lowres.qpAqOffset, blocks, offsets.begin());
        return offsets;
    };
    const Offsets aq1 = run(X265_AQ_VARIANCE, param.rc.limitAq1Strength, 1.0, false);
    bool ok = true;
    for (int mode = X265_AQ_AUTO_VARIANCE; mode <= X265_AQ_EDGE_BIASED; ++mode)
    {
        const Offsets unlimited = run(mode, 1.0, 1.0, false);
        const auto& lowres = frame.m_lowres;
        const std::array<uint64_t, 3> wpSum = { lowres.wp_sum[0], lowres.wp_sum[1], lowres.wp_sum[2] };
        const std::array<uint64_t, 3> wpSsd = { lowres.wp_ssd[0], lowres.wp_ssd[1], lowres.wp_ssd[2] };
        const Offsets limited = run(mode, 1.0, 1.0, true);
        bool capped = false;
        for (int i = 0; i < blocks; ++i)
        {
            const double expected = std::min(unlimited[i], aq1[i]);
            capped |= aq1[i] < unlimited[i] - 1e-9;
            if (!(std::fabs(limited[i] - expected) <= 1e-9))
            {
                std::fprintf(stderr, "AQ%d QG=%d block %d: expected limit %g, got %g\n", mode, qgSize, i, expected, limited[i]);
                ok = false;
                break;
            }
        }
        if (!capped || !std::equal(wpSum.begin(), wpSum.end(), lowres.wp_sum) ||
            !std::equal(wpSsd.begin(), wpSsd.end(), lowres.wp_ssd))
        {
            std::fprintf(stderr, "AQ%d QG=%d: cap did not bind or changed weighted prediction statistics\n", mode, qgSize);
            ok = false;
        }
    }

    for (const int mode : { X265_AQ_AUTO_VARIANCE_BIASED, X265_AQ_EDGE_BIASED })
    {
        const Offsets unbiased = run(mode - 1, 1.0, 1.0, false);
        const Offsets zeroBias = run(mode, 1.0, 0.0, false);
        const Offsets unitBias = run(mode, 1.0, 1.0, false);
        const Offsets doubleBias = run(mode, 1.0, 2.0, false);
        const Offsets halfStrengthZeroBias = run(mode, 0.5, 0.0, false);
        const Offsets halfStrengthUnitBias = run(mode, 0.5, 1.0, false);
        if (!(std::fabs(zeroBias[0] - unbiased[0]) <= 1e-9) || !(unitBias[0] < zeroBias[0]) ||
            !(std::fabs(doubleBias[0] - (2 * unitBias[0] - zeroBias[0])) <= 1e-9) ||
            !(std::fabs((halfStrengthUnitBias[0] - halfStrengthZeroBias[0]) -
                        0.5 * (unitBias[0] - zeroBias[0])) <= 1e-9))
        {
            std::fprintf(stderr, "AQ%d QG=%d: unexpected dark block offsets for biases 0 / 1 / 2 (%g / %g / %g)\n",
                         mode, qgSize, zeroBias[0], unitBias[0], doubleBias[0]);
            ok = false;
        }
    }
    param.lookaheadSlices = 0;
    Lookahead noise(&param, nullptr);
    for (const int mode : { X265_AQ_EDGE, X265_AQ_EDGE_BIASED })
    {
        param.rc.aqFastEdge = 0;
        const Offsets blurred = run(mode, 1.0, 1.0, false);
        const int32_t expectedNoise = noise.estimateNoise(&frame);
        ok &= frame.m_gaussianPicValid && expectedNoise >= 0;
        // Poison the old cache so a fast-path noise estimate must recompute it.
        std::fill_n(frame.m_gaussianPic, frame.m_fencPic->m_stride *
                    (width + 2 * frame.m_fencPic->m_lumaMarginY), pixel(0));
        param.rc.aqFastEdge = 1;
        const Offsets fast = run(mode, 1.0, 1.0, false);
        const int32_t fastNoise = noise.estimateNoise(&frame);
        if (frame.m_gaussianPicValid || fastNoise != expectedNoise ||
            std::equal(blurred.begin(), blurred.begin() + blocks, fast.begin()))
        {
            std::fprintf(stderr, "AQ%d QG=%d: fast edge changed noise (%d/%d) or did not change AQ offsets\n",
                         mode, qgSize, expectedNoise, fastNoise);
            ok = false;
        }
    }
    param.rc.aqFastEdge = 0;
    run(X265_AQ_EDGE, 1.0, 1.0, false);
    run(X265_AQ_EDGE, 0.0, 1.0, false);
    if (frame.m_gaussianPicValid)
    {
        std::fprintf(stderr, "Skipped AQ retained a stale Gaussian cache\n");
        ok = false;
    }
    for (const int mode : { X265_AQ_AUTO_VARIANCE, X265_AQ_AUTO_VARIANCE_BIASED })
    {
        const Offsets normal = run(mode, 1.0, 1.0, false);
        param.rc.aqFastEdge = 1;
        const Offsets fast = run(mode, 1.0, 1.0, false);
        ok &= std::equal(normal.begin(), normal.begin() + blocks, fast.begin());
        param.rc.aqFastEdge = 0;
    }
    noise.destroy();
    param.rc.aqMode = X265_AQ_EDGE;
    frame.destroy();
    return ok;
}

static bool testCuTreeOffsetBounds(int qgSize, bool hevcAq)
{
    struct TestLookahead : Lookahead
    {
        using Lookahead::Lookahead;
        using Lookahead::cuTreeFinish;
    };
    x265_param param;
    PARAM_NS::x265_param_default(&param);
    param.sourceWidth = param.sourceHeight = 64;
    param.fpsNum = 25;
    param.fpsDenom = 1;
    param.lookaheadSlices = 0;
    param.rc.qgSize = qgSize;
    param.rc.hevcAq = hevcAq;
    param.rc.cuTree = 1;
    param.rc.cuTreeStrength = 2.0;
    param.rc.cuTreeMinQpOffset = -1.0;
    param.rc.cuTreeMaxQpOffset = 4.0;

    Frame frame;
    if (!frame.create(&param, nullptr))
    {
        frame.destroy();
        std::fprintf(stderr, "Failed to create the CU-tree test frame\n");
        return false;
    }
    Lowres& lowres = frame.m_lowres;
    const int lowresBlocks = lowres.maxBlocksInRow * lowres.maxBlocksInCol;
    const int fullresBlocks = qgSize == 8 ? 4 * lowresBlocks : lowresBlocks;
    std::fill_n(lowres.intraCost, lowresBlocks, 16);
    std::fill_n(lowres.propagateCost, lowresBlocks, 240);
    std::fill_n(lowres.invQscaleFactor, fullresBlocks, 256);
    std::fill_n(lowres.qpAqOffset, fullresBlocks, 2.5);
    if (qgSize == 8)
        std::fill_n(lowres.invQscaleFactor8x8, lowresBlocks, 256);

    TestLookahead lookahead(&param, nullptr);
    lookahead.cuTreeFinish(&lowres, 0.04, 0);
    bool ok = true;
    if (hevcAq)
    {
        const int ctuLog2 = g_log2Size[param.maxCUSize];
        const int aqDepth = ctuLog2 - g_log2Size[qgSize];
        for (unsigned depth = 0; depth < 4; ++depth)
        {
            if (!aqLayerDepth[6 - ctuLog2][aqDepth][depth])
                continue;

            const PicQPAdaptationLayer& layer = lowres.pAQLayer[depth];
            for (unsigned i = 0; i < layer.numAQPartInWidth * layer.numAQPartInHeight; ++i)
                ok &= std::fabs((layer.dCuTreeOffset[i] - layer.dQpOffset[i]) - param.rc.cuTreeMinQpOffset) <= 1e-9;
        }
    }
    else
    {
        for (int i = 0; i < fullresBlocks; ++i)
            ok &= std::fabs((lowres.qpCuTreeOffset[i] - lowres.qpAqOffset[i]) - param.rc.cuTreeMinQpOffset) <= 1e-9;
    }
    if (!ok)
        std::fprintf(stderr, "CU-tree QG=%d HEVC-AQ=%d: offset failed to clamp to the signed lower bound\n", qgSize, hevcAq);
    lookahead.destroy();
    frame.destroy();
    return ok;
}

static bool testAqOptions()
{
    bool ok = true;
    for (const int qgSize : { 8, 16, 32 })
    {
        ok = testAdaptiveQuantOptions(qgSize) && ok;
        ok = testCuTreeOffsetBounds(qgSize, false) && ok;
        ok = testCuTreeOffsetBounds(qgSize, true) && ok;
    }
    return ok;
}

static bool testQG8Grid(int width, int height, bool hevcAq)
{
    struct TestLookahead : Lookahead
    {
        using Lookahead::Lookahead;
        using Lookahead::calcMotionAdaptiveQuantFrame;
        using Lookahead::cuTreeFinish;
        using Lookahead::frameCostRecalculate;
    };
    struct TestAnalysis : Analysis
    {
        using Analysis::calculateQpforCuSize;
    };

    x265_param param;
    PARAM_NS::x265_param_default(&param);
    param.sourceWidth = width;
    param.sourceHeight = height;
    param.internalCsp = X265_CSP_I400;
    param.fpsNum = 25;
    param.fpsDenom = 1;
    param.maxLog2CUSize = g_log2Size[param.maxCUSize];
    param.lookaheadSlices = 0;
    param.rc.qgSize = 8;
    param.rc.aqMode = X265_AQ_AUTO_VARIANCE;
    param.rc.hevcAq = hevcAq;
    param.rc.qpAdaptationRange = 6.0;
    param.rc.cuTree = 1;
    param.rc.cuTreeStrength = 2.0;
    param.bAQMotion = !hevcAq;
    param.bEnableWeightedPred = 1;

    Frame frame;
    if (!frame.create(&param, nullptr))
    {
        frame.destroy();
        std::fprintf(stderr, "Failed to create the QG=8 grid test frame\n");
        return false;
    }

    constexpr int scale = 1 << (X265_DEPTH - 8);
    constexpr int baseQp = 32;
    const int cols = width / 8;
    const int rows = height / 8;
    const int lowCols = (width + 15) / 16;
    const int lowRows = (height + 15) / 16;
    const intptr_t stride = frame.m_fencPic->m_stride;
    pixel* samples = frame.m_fencPic->m_picOrg[0];
    std::array<double, 81> aq{};
    double sum = 0.0, sumSquares = 0.0;
    uint64_t totalVariance = 0;
    for (int y = 0; y < rows; ++y)
    {
        for (int x = 0; x < cols; ++x)
        {
            const int amplitude = 2 + (17 * x + 29 * y + 5 * x * y) % 47;
            for (int dy = 0; dy < 8; ++dy)
                for (int dx = 0; dx < 8; ++dx)
                    samples[(y * 8 + dy) * stride + x * 8 + dx] = (128 + ((dx + dy) % 2 ? amplitude : -amplitude)) * scale;

            // Each checkerboard has zero AC mean. HEVC AQ sees the same variance in each quadrant.
            const int variance = amplitude * amplitude;
            totalVariance += variance;
            const double activity = hevcAq ? 1.0 + variance * scale * scale : std::pow(1.0 + 64.0 * variance, 0.1);
            aq[y * cols + x] = activity;
            sum += activity;
            sumSquares += activity * activity;
        }
    }
    const double average = sum / (cols * rows);
    const double bias = (sumSquares / (cols * rows) - 8.0) / (2 * average);
    for (int index = 0; index < cols * rows; ++index)
    {
        const double activity = aq[index];
        aq[index] = hevcAq ? 6 * std::log2((2 * activity + average) / (activity + 2 * average))
                          : average * (activity - average + bias);
    }

    // Lowres::init also samples the padded right and bottom edges.
    for (int y = 0; y < height; ++y)
        std::fill_n(samples + y * stride + width, lowCols * 16 - width + 1, samples[y * stride + width - 1]);
    for (int y = height; y <= lowRows * 16; ++y)
        std::copy_n(samples + (height - 1) * stride, lowCols * 16 + 1, samples + y * stride);

    LookaheadTLD lookaheadTld;
    lookaheadTld.init(lowCols, lowRows, lowCols * lowRows);
    lookaheadTld.calcAdaptiveQuantFrame(&frame, &param);
    Lowres& lowres = frame.m_lowres;
    bool ok = lowres.wp_sum[0] == 128ULL * scale * width * height &&
              lowres.wp_ssd[0] == 64 * totalVariance * scale * scale;
    if (!ok)
        std::fprintf(stderr, "%dx%d HEVC-AQ=%d weighted prediction statistics differ from the visible picture\n", width, height, hevcAq);
    lowres.sliceType = X265_TYPE_P;

    FrameData frameData;
    frame.m_encData = &frameData;
    TestAnalysis analysis;
    analysis.m_frame = &frame;
    analysis.m_param = &param;
    CUData ctu;
    CUGeom geom{};
    geom.depth = param.maxLog2CUSize - 3;
    const auto checkBlockQps = [&](const char* stage, bool applyCuTree) {
        param.rc.cuTree = applyCuTree;
        for (int y = 0; y < rows; ++y)
        {
            for (int x = 0; x < cols; ++x)
            {
                ctu.m_cuPelX = x * 8;
                ctu.m_cuPelY = y * 8;
                const int expected = static_cast<int>(baseQp + aq[y * cols + x] + 0.5);
                const int actual = analysis.calculateQpforCuSize(ctu, geom, 0, baseQp);
                if (actual != expected)
                {
                    std::fprintf(stderr, "%dx%d HEVC-AQ=%d %s QP at (%d, %d) expected %d, got %d\n",
                                 width, height, hevcAq, stage, x, y, expected, actual);
                    return false;
                }
            }
        }
        return true;
    };
    const auto averageVisible = [&](int lx, int ly, auto valueAt) {
        decltype(valueAt(0)) total = 0;
        int count = 0;
        for (int y = 2 * ly; y < std::min(2 * ly + 2, rows); ++y)
            for (int x = 2 * lx; x < std::min(2 * lx + 2, cols); ++x, ++count)
                total += valueAt(y * cols + x);
        return total / count;
    };
    const auto checkLowresScales = [&](const char* stage) {
        for (int ly = 0; ly < lowRows; ++ly)
        {
            for (int lx = 0; lx < lowCols; ++lx)
            {
                const int expected = averageVisible(lx, ly, [&](int index) { return x265_exp2fix8(aq[index]); });
                const int actual = lowres.invQscaleFactor8x8[ly * lowCols + lx];
                if (actual != expected)
                {
                    std::fprintf(stderr, "%dx%d HEVC-AQ=%d %s inverse QScale at (%d, %d) expected %d, got %d\n",
                                 width, height, hevcAq, stage, lx, ly, expected, actual);
                    return false;
                }
            }
        }
        return true;
    };

    ok = checkBlockQps("AQ", false) && ok;
    ok = checkLowresScales("AQ") && ok;

    // With unity QScale, the chosen costs produce exact, nonuniform powers of two.
    const auto propagationPower = [](int lx, int ly) { return 1 + (lx + 2 * ly) % 3; };
    for (int ly = 0; ly < lowRows; ++ly)
    {
        for (int lx = 0; lx < lowCols; ++lx)
        {
            const int index = ly * lowCols + lx;
            lowres.intraCost[index] = 64;
            lowres.propagateCost[index] = 64 * ((1 << propagationPower(lx, ly)) - 1);
            lowres.invQscaleFactor8x8[index] = 256;
        }
    }
    param.rc.cuTree = 1;
    TestLookahead lookahead(&param, nullptr);
    lookahead.cuTreeFinish(&lowres, 0.04, 0);
    for (int y = 0; y < rows; ++y)
        for (int x = 0; x < cols; ++x)
            aq[y * cols + x] -= param.rc.cuTreeStrength * propagationPower(x / 2, y / 2);
    ok = checkBlockQps("CU-tree", true) && ok;

    Lowres* frames[] = { &lowres };
    uint16_t* costs = lowres.lowresCosts[0][0];
    std::fill_n(costs, lowCols * lowRows, 0);
    bool costOk = true;
    for (int ly = 0; ly < lowRows; ++ly)
    {
        for (int lx = 0; lx < lowCols; ++lx)
        {
            const int index = ly * lowCols + lx;
            costs[index] = 256;
            lookahead.frameCostRecalculate(frames, 0, 0, 0);
            const int actual = lowres.rowSatds[0][0][ly];
            costs[index] = 0;
            const int expected = x265_exp2fix8(averageVisible(lx, ly, [&](int block) { return aq[block]; }));
            if (actual != expected && costOk)
            {
                std::fprintf(stderr, "%dx%d HEVC-AQ=%d CU-tree lowres cost at (%d, %d) expected %d, got %d\n",
                             width, height, hevcAq, lx, ly, expected, actual);
                costOk = false;
            }
        }
    }

    if (!hevcAq)
    {
        const int tileCount = lowCols * lowRows;
        const int statsCount = 4 * tileCount;
        std::fill_n(lowres.qpAqOffset, statsCount, 0.0);
        std::fill_n(lowres.qpCuTreeOffset, statsCount, 0.0);
        std::fill_n(lowres.invQscaleFactor, statsCount, 256);
        std::fill_n(lowres.invQscaleFactor8x8, tileCount, 256);
        std::fill_n(lowres.lowresCosts[1][0], tileCount, 1 << LOWRES_COST_SHIFT);
        MV* motion = lowres.lowresMvs[0][1];
        std::fill_n(motion, tileCount, MV(0, 0));
        motion[tileCount - 1] = MV(8, 0);
        Lowres* motionFrames[] = { nullptr, &lowres };
        lookahead.calcMotionAdaptiveQuantFrame(motionFrames, 0, 1, 1);

        // One nonzero displacement has a population z-score of sqrt(N - 1).
        aq.fill(0.0);
        for (int y = 2 * (lowRows - 1); y < rows; ++y)
            for (int x = 2 * (lowCols - 1); x < cols; ++x)
                aq[y * cols + x] = std::sqrt(tileCount - 1.0);
        ok = checkBlockQps("motion AQ", false) && ok;
        ok = checkBlockQps("motion CU-tree", true) && ok;
        ok = checkLowresScales("motion AQ") && ok;

        // Model a previously buffered stats record, whose visible QG offsets are in raster order.
        std::array<double, 100> stats;
        stats.fill(-12.0);
        for (int index = 0; index < cols * rows; ++index)
            stats[index] = aq[index] = (index % 13) - 6;
        std::array<uint16_t, 100> packed{};
        primitives.fix8Pack(packed.data(), stats.data(), statsCount);
        RateControl rc(param, nullptr);
        RateControlEntry entry;
        entry.sliceType = P_SLICE;
        entry.keptAsRef = true;
        int order = 0;
        rc.m_encOrder = &order;
        rc.m_rce2Pass = &entry;
        rc.m_numEntries = 1;
        rc.m_cuTreeStats.qpBuffer[0] = packed.data();
        rc.m_cuTreeStats.qpBufPos = 0;
        frame.m_poc = 0;
        param.rc.bStatRead = 1;
        std::fill_n(lowres.invQscaleFactor8x8, tileCount, 0);
        const bool read = rc.cuTreeReadFor2Pass(&frame);
        lookaheadTld.calcAdaptiveQuantFrame(&frame, &param);
        ok = read && checkLowresScales("pass 2") && ok;
        rc.m_cuTreeStats.qpBuffer[0] = nullptr;
        rc.m_rce2Pass = nullptr;
        rc.m_encOrder = nullptr;
        rc.destroy();

        param.rc.bStatRead = 0;
        param.rc.aqMode = X265_AQ_NONE;
        param.rc.cuTree = 0;
        lowres.init(frame.m_fencPic, 1);
        if (!std::all_of(lowres.qpAqOffset, lowres.qpAqOffset + statsCount, [](double value) { return value == 0; }) ||
            !std::all_of(lowres.qpCuTreeOffset, lowres.qpCuTreeOffset + statsCount, [](double value) { return value == 0; }) ||
            !std::all_of(lowres.invQscaleFactor, lowres.invQscaleFactor + statsCount, [](int value) { return value == 256; }) ||
            !std::all_of(lowres.invQscaleFactor8x8, lowres.invQscaleFactor8x8 + tileCount, [](int value) { return value == 256; }))
        {
            std::fprintf(stderr, "%dx%d motion-only frame reuse retained old QG=8 offsets\n", width, height);
            ok = false;
        }
    }
    else
    {
        std::fill_n(lowres.intraCost, lowCols * lowRows, 0);
        lookahead.cuTreeFinish(&lowres, 0.04, 0);
        for (int y = 0; y < rows; ++y)
            for (int x = 0; x < cols; ++x)
                aq[y * cols + x] += param.rc.cuTreeStrength * propagationPower(x / 2, y / 2);
        ok = checkBlockQps("zero-intra reuse", true) && ok;
    }

    lookahead.destroy();
    frame.m_encData = nullptr;
    frame.destroy();
    return costOk && ok;
}

static bool testQG8WeightedPrediction(int width, int height)
{
    x265_param param;
    PARAM_NS::x265_param_default(&param);
    param.sourceWidth = width;
    param.sourceHeight = height;
    param.internalCsp = X265_CSP_I420;
    param.rc.qgSize = 8;
    param.bEnableWeightedPred = 1;

    constexpr int scale = 1 << (X265_DEPTH - 8);
    constexpr int lumaOffset = 40;
    const int lowCols = (width + 15) / 16;
    const int lowRows = (height + 15) / 16;
    const int tileCount = lowCols * lowRows;
    Frame frames[2];
    const bool createdRef = frames[0].create(&param, nullptr);
    const bool createdInput = frames[1].create(&param, nullptr);
    if (!createdRef || !createdInput)
    {
        frames[0].destroy();
        frames[1].destroy();
        std::fprintf(stderr, "Failed to create QG=8 weighted prediction test frames\n");
        return false;
    }

    LookaheadTLD lookaheadTld;
    lookaheadTld.init(lowCols, lowRows, tileCount);
    for (int poc = 0; poc < 2; ++poc)
    {
        Frame& frame = frames[poc];
        frame.m_poc = poc;
        PicYuv& pic = *frame.m_fencPic;
        // Lowres downsampling also reads the padded right and bottom edges.
        for (int y = 0; y <= lowRows * 16; ++y)
            for (int x = 0; x <= lowCols * 16; ++x)
            {
                const bool bright = ((std::min(x, width - 1) / 16 + std::min(y, height - 1) / 16) % 2) != 0;
                pic.m_picOrg[0][y * pic.m_stride + x] = ((bright ? 144 : 48) + poc * lumaOffset) * scale;
            }
        for (int plane = 1; plane < 3; ++plane)
            for (int y = 0; y < height / 2; ++y)
                std::fill_n(pic.m_picOrg[plane] + y * pic.m_strideC, width / 2, 128 * scale);
        frame.m_lowres.init(&pic, poc);
        lookaheadTld.calcAdaptiveQuantFrame(&frame, &param);
        std::fill_n(frame.m_lowres.intraCost, tileCount, 16384);
    }

    Slice slice;
    slice.m_sliceType = P_SLICE;
    slice.m_poc = 1;
    slice.m_numRefIdx[0] = 1;
    slice.m_refFrameList[0][0] = &frames[0];
    weightAnalyse(slice, frames[1], param);
    const WeightParam& weight = slice.m_weightPredTable[0][0][0];
    const bool ok = weight.wtPresent && weight.inputWeight == (1 << weight.log2WeightDenom) && weight.inputOffset == lumaOffset;
    if (!ok)
        std::fprintf(stderr, "%dx%d QG=8 weighted prediction expected unity weight and offset %d, got %d/%d %+d (enabled=%d)\n",
                     width, height, lumaOffset, weight.inputWeight, 1 << weight.log2WeightDenom, weight.inputOffset, weight.wtPresent);
    frames[0].destroy();
    frames[1].destroy();
    return ok;
}

static bool testQG8Grids()
{
    const int sizes[][2] = { { 64, 64 }, { 72, 64 }, { 64, 72 }, { 72, 72 } };
    bool ok = true;
    for (const auto& size : sizes)
    {
        for (const bool hevcAq : { false, true })
            ok = testQG8Grid(size[0], size[1], hevcAq) && ok;
        ok = testQG8WeightedPrediction(size[0], size[1]) && ok;
    }
    return ok;
}

bool testEncoderParams()
{
    bool ok = testFiniteAdaptiveQuantAndCuTreeOptions();
    ok = testStatsFilenameCapacity() && ok;
    ok = testCompactMaskingStrength() && ok;
    ok = testCuTreeStrength() && ok;
    ok = testHdr10PresetOrder() && ok;
    ok = testAqBiasPropagation() && ok;
#if X265_DEPTH == 10
    ok = testUhdBlurayResolutions() && ok;
#endif
    ok = testMcstfPendingReference() && ok;
    ok = testMcstfRangeFour() && ok;
    ok = testSsimRdParsing() && ok;
    ok = testAqFastEdgeParsing() && ok;
    ok = testPsyOptions() && ok;
    ok = testQScaleOptions() && ok;
    ok = testPass2QScaleHistory() && ok;
    ok = testBFrameCrfQScale() && ok;
    ok = testAqOptions() && ok;
    ok = testQG8Grids() && ok;
    if (ok)
        std::printf("Encoder parameter tests passed (%d bit)\n", X265_DEPTH);
    return ok;
}
