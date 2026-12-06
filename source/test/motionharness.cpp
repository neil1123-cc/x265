/****************************************************************************
 * Copyright (C) 2026 x265 project
 *
 * This program is free software; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation; either version 2 of the License, or
 * (at your option) any later version.
 *****************************************************************************/

#include "mv.h"
#include "motion.h"
#include "lowres.h"

#include <cstdio>
#include <vector>

using namespace X265_NS;

static bool checkMotionSearch(bool lowres, bool vertical, int target)
{
    const intptr_t stride = vertical ? 32 : 16448;
    const int height = vertical ? 16448 : 32;
    const intptr_t origin = vertical ? 8224 * stride + 8 : 8 * stride + 8224;
    std::vector<pixel> reference(size_t(stride) * height, 0);
    pixel source[8 * 8];
    for (int y = 0; y < 8; y++)
        for (int x = 0; x < 8; x++)
        {
            source[y * 8 + x] = pixel(((x * 19 + y * 37 + 53) % 191 + 32) << (X265_DEPTH - 8));
            reference[origin + (vertical ? target * stride : target) + y * stride + x] = source[y * 8 + x];
        }

    ReferencePlanes ref;
    ref.lumaStride = stride;
    ref.isLowres = lowres;
    ref.fpelPlane[0] = reference.data() + origin;
    for (int i = 0; i < 4; i++)
        ref.lowresPlane[i] = ref.fpelPlane[0];

    MotionEstimate me;
    me.init(X265_CSP_I400);
    if (!me.fencPUYuv.m_buf[0])
        return false;
    me.setQP(0);
    me.setSourcePU(source, 8, 0, 8, 8, X265_DIA_SEARCH, 2);
    int start = target > 0 ? target - 1 : target + 1;
    MV predictor(vertical ? 0 : start * 4, vertical ? start * 4 : 0);
    MV result;
    int cost = me.motionEstimate(&ref, MV(-8192, -8192), MV(8192, 8192), predictor, 0, nullptr, 2, result, 1, false);
    if (!result.checkRange(MV(MV::QPEL_MIN, MV::QPEL_MIN), MV(MV::QPEL_MAX, MV::QPEL_MAX)))
    {
        std::fprintf(stderr, "Motion search returned (%d, %d) for target %d, vertical=%d, lowres=%d\n",
                     result.x, result.y, target, vertical, lowres);
        return false;
    }
    pixelcmp_t satd = primitives.pu[LUMA_8x8].satd;
    int residual = lowres ? ref.lowresQPelCost(me.fencPUYuv.m_buf[0], 0, result, satd, false)
                          : me.subpelCompare(&ref, result, satd);
    int expected = residual + me.mvcost(result);
    if (cost != expected)
    {
        std::fprintf(stderr, "Motion search cost for (%d, %d): got %d, expected %d, lowres=%d\n",
                     result.x, result.y, cost, expected, lowres);
        return false;
    }
    return true;
}

bool testMotionVectorScaling()
{
    static_assert(Lowres::MV_NOT_SEARCHED > MV::QPEL_MAX && Lowres::MV_SEARCH_IN_PROGRESS > MV::QPEL_MAX);

    const struct
    {
        MV input;
        int32_t scale;
        MV expected;
    } cases[] = {
        { MV(0, 0), 2, MV(0, 0) },
        { MV(123, -456), 2, MV(246, -912) },
        { MV(-16384, 16383), 2, MV(-32768, 32766) },
        { MV(16384, -16385), 2, MV(32767, -32768) },
        { MV(-32768, 32767), 1, MV(-32768, 32767) },
        { MV(INT32_MIN, INT32_MAX), 2, MV(-32768, 32767) },
    };

    for (const auto& test : cases)
    {
        const MV result = test.input.scaledClippedQPel(test.scale);
        if (result.x != test.expected.x || result.y != test.expected.y)
        {
            std::fprintf(stderr, "Scaling MV (%d, %d) by %d: got (%d, %d), expected (%d, %d)\n",
                         test.input.x, test.input.y, test.scale, result.x, result.y,
                         test.expected.x, test.expected.y);
            return false;
        }
    }
    for (bool lowres : { false, true })
        for (bool vertical : { false, true })
            for (int target : { 8192, -8193 })
                if (!checkMotionSearch(lowres, vertical, target))
                    return false;
    return true;
}
