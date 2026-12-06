/****************************************************************************
 * Copyright (C) 2026 x265 project
 *
 * This program is free software; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation; either version 2 of the License, or
 * (at your option) any later version.
 *****************************************************************************/

#include "output/mp4.h"

#include <cstdio>

// Release_4.1 logging expects the executable to supply this counter.
volatile int numErrorsDuringEncoding;

static unsigned flushCalls;

static int recordUnexpectedFlush(lsmash_root_t*, uint32_t, uint32_t)
{
    ++flushCalls;
    return -1;
}

// Observe the first L-SMASH timeline call in this test executable.
#define lsmash_flush_pooled_samples recordUnexpectedFlush
#include "../output/mp4.cpp"
#undef lsmash_flush_pooled_samples

class TestMuxer : public X265_NS::MP4Muxer
{
public:
    bool prepareTrack()
    {
        m_root = lsmash_create_root();
        m_summary = (lsmash_video_summary_t*)lsmash_create_summary(LSMASH_SUMMARY_TYPE_VIDEO);
        m_track = m_movieTimescale = m_videoTimescale = 1;
        m_timeInc = 1;
        m_paramConfigured = true;
        return m_root && m_summary;
    }

    void finalizeWithMismatchedPts()
    {
        m_sampleEntry = 1;
        m_numFrames = 2;
        m_lastPts = 2;
        m_secondLastPts = 1;
        finalize(3, 1);
    }
};

int main()
{
    TestMuxer wrongPts;
    TestMuxer missingHeaders;
    if (!wrongPts.prepareTrack() || !missingHeaders.prepareTrack())
    {
        std::fputs("Could not allocate MP4 test fixture.\n", stderr);
        return 1;
    }

    wrongPts.finalizeWithMismatchedPts();
    bool valid = wrongPts.isFail() && !flushCalls;
    if (!valid)
    {
        std::fputs("Mismatched MP4 PTS must fail before flushing samples.\n", stderr);
    }

    const int headerSize = missingHeaders.configureParameterSets(nullptr, 0);
    if (headerSize != -1 || !missingHeaders.isFail())
    {
        std::fputs("A missing NAL array must fail with header size -1.\n", stderr);
        valid = false;
    }
    return valid ? 0 : 1;
}
