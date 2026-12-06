/****************************************************************************
 * Copyright (C) 2026 x265 project
 * This program is free software; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation; either version 2 of the License, or
 * (at your option) any later version.
 *****************************************************************************/

#include "frame.h"
#include "param.h"
#include "picyuv.h"
#include "piclist.h"
#include "slicetype.h"

#include <algorithm>
#include <cstdio>
#include <vector>

using namespace X265_NS;

static bool testPicList()
{
    PicList pictures;
    if (pictures.getPOC(9) || pictures.getCurFrame(0))
        return false;

    x265_param param;
    PARAM_NS::x265_param_default(&param);
    Frame frame;
    frame.m_param = &param;
    frame.m_poc = 9;
    pictures.pushBack(frame);
    return pictures.getPOC(9) == &frame && pictures.getCurFrame(0) == &frame &&
        !pictures.getPOC(10) && !pictures.getPOC(9, 1) && !pictures.getCurFrame(1) &&
        pictures.popFront() == &frame && !pictures.getPOC(9) && !pictures.getCurFrame(0);
}

static bool testEdgeBitPic(int mode)
{
    constexpr int size = 64;
    x265_param param;
    PARAM_NS::x265_param_default(&param);
    param.sourceWidth = param.sourceHeight = size;
    param.internalCsp = X265_CSP_I400;
    param.recursionSkipMode = EDGE_BASED_RSKIP;
    param.rc.qgSize = 16;
    param.rc.aqMode = mode;
    param.rc.cuTree = 1;
    param.rc.hevcAq = 1; // Allocate the HEVC AQ layers used by one test case.

    Frame frame;
    if (!frame.create(&param, nullptr))
    {
        frame.destroy();
        return false;
    }

    LookaheadTLD lookahead;
    const int blocksInRow = frame.m_lowres.maxBlocksInRow;
    lookahead.init(blocksInRow, blocksInRow, blocksInRow * blocksInRow);
    frame.m_lowres.sliceType = X265_TYPE_P;
    const intptr_t stride = frame.m_fencPic->m_stride;
    pixel* const luma = frame.m_fencPic->m_picOrg[0];
    std::vector<pixel> expected(stride * size);
    const auto fillLuma = [&](bool horizontal)
    {
        constexpr int depthScale = 1 << (X265_DEPTH - 8);
        for (int y = 0; y < size; y++)
            for (int x = 0; x < size; x++)
                luma[y * stride + x] = pixel(((horizontal ? y : x) / 8 % 2 ? 16 : 128) * depthScale);
    };
    const auto matchesExpected = [&]()
    {
        for (int y = 0; y < size; y++)
        {
            const pixel* row = expected.data() + y * stride;
            if (!std::equal(row, row + size, frame.m_edgeBitPic + y * stride))
                return false;
        }
        return true;
    };

    bool ok = !frame.m_edgeBitPicValid;
    for (int skipCase = 0; skipCase < 3 && ok; skipCase++)
    {
        param.rc.aqStrength = 1;
        param.rc.hevcAq = 0;
        param.rc.bStatRead = 0;
        fillLuma(false);
        lookahead.calcAdaptiveQuantFrame(&frame, &param);
        for (int y = 0; y < size; y++)
            std::copy_n(frame.m_edgeBitPic + y * stride, size, expected.data() + y * stride);
        ok = frame.m_edgeBitPicValid && frame.m_edgeBitPic[0] != 0 &&
            frame.ensureEdgeBitPic() && matchesExpected();
        if (!ok)
            break;

        param.rc.aqStrength = skipCase == 0 ? 0 : 1;
        param.rc.hevcAq = skipCase == 1;
        param.rc.bStatRead = skipCase == 2;
        fillLuma(true);
        lookahead.calcAdaptiveQuantFrame(&frame, &param);
        std::fill(expected.begin(), expected.end(), pixel(0));
        ok = !frame.m_edgeBitPicValid && computeEdge(expected.data(), luma, nullptr, stride, size, size, false, 1) &&
            !matchesExpected() && frame.ensureEdgeBitPic() && frame.m_edgeBitPicValid && matchesExpected();
        if (!ok)
            std::fprintf(stderr, "AQ mode %d edge fallback failed (case %d)\n", mode, skipCase);
    }

    frame.destroy();
    return ok;
}

bool testFrames()
{
    if (!testPicList())
    {
        std::fprintf(stderr, "PicList lookup failed\n");
        return false;
    }
    if (!testEdgeBitPic(X265_AQ_EDGE) || !testEdgeBitPic(X265_AQ_EDGE_BIASED))
    {
        std::fprintf(stderr, "AQ edge bit picture failed\n");
        return false;
    }
    return true;
}
