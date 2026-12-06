/*****************************************************************************
 * Copyright (C) 2013-2020 MulticoreWare, Inc
 *
 * Authors: Steve Borho <steve@borho.org>
 *
 * This program is free software; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation; either version 2 of the License, or
 * (at your option) any later version.
 *
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License
 * along with this program; if not, write to the Free Software
 * Foundation, Inc., 51 Franklin Street, Fifth Floor, Boston, MA  02111, USA.
 *
 * This program is also available under a commercial proprietary license.
 * For more information, contact us at license @ x265.com.
 *****************************************************************************/

#include "common.h"
#include "output.h"
#include "yuv.h"

#include <new>

using namespace X265_NS;

namespace {
bool addYuvPlanePixelsToFrameSize(uint64_t& frameSize, int width, int height, int csp)
{
    for (int i = 0; i < x265_cli_csps[csp].planes; i++)
    {
        uint64_t planeWidth = (uint64_t)(width >> x265_cli_csps[csp].width[i]);
        uint64_t planeHeight = (uint64_t)(height >> x265_cli_csps[csp].height[i]);
        uint64_t planeSize = planeWidth * planeHeight;
        if (planeWidth && planeSize / planeWidth != planeHeight)
            return false;
        if (UINT64_MAX - frameSize < planeSize)
            return false;
        frameSize += planeSize;
    }
    return true;
}
}

YUVOutput::YUVOutput(const char *filename, int w, int h, uint32_t d, int csp, int)
    : width(w)
    , height(h)
    , depth(d)
    , colorSpace(csp)
    , frameSize(0)
    , buf(nullptr)
    , ofs(nullptr)
    , failed(false)
    , finalized(false)
{
    if (width <= 0 || height <= 0 || colorSpace < X265_CSP_I400 || colorSpace > X265_CSP_I444 ||
        (depth != 8 && depth != 10 && depth != 12))
    {
        failed = true;
        return;
    }
    ofs = x265_fopen(filename, "wb");
    failed = !ofs;
    buf = new (std::nothrow) char[width];
    if (!buf)
    {
        x265_log(nullptr, X265_LOG_ERROR, "Unable to allocate YUV output row buffer\n");
        failed = true;
        return;
    }

    if (!addYuvPlanePixelsToFrameSize(frameSize, width, height, colorSpace))
    {
        delete [] buf;
        buf = nullptr;
        failed = true;
    }
}

YUVOutput::~YUVOutput()
{
    finalize();
    delete [] buf;
}

bool YUVOutput::finalize()
{
    if (finalized)
        return !failed;

    finalized = true;
    if (ofs)
    {
        failed |= std::ferror(ofs) != 0;
        failed |= std::fflush(ofs) != 0;
        failed |= std::fclose(ofs) != 0;
        ofs = nullptr;
    }
    return !failed;
}

bool YUVOutput::writePicture(const x265_picture& pic)
{
    if (!buf || !ofs || failed)
        return false;

    const bool downshift = pic.bitDepth > 8 && depth == 8;
    if (pic.poc < 0 || pic.colorSpace != colorSpace || (pic.bitDepth != (int)depth && !downshift))
    {
        failed = true;
        return false;
    }

    const uint64_t bytesPerSample = depth > 8 ? 2 : 1;
    if (frameSize > INT64_MAX / bytesPerSample)
    {
        failed = true;
        return false;
    }
    const uint64_t frameBytes = frameSize * bytesPerSample;
    if (frameBytes && (uint64_t)pic.poc > INT64_MAX / frameBytes)
    {
        failed = true;
        return false;
    }
    failed = fseeko(ofs, (int64_t)((uint64_t)pic.poc * frameBytes), SEEK_SET) != 0;
    if (failed)
        return false;

    for (int i = 0; i < x265_cli_csps[colorSpace].planes; i++)
    {
        const int planeWidth = width >> x265_cli_csps[colorSpace].width[i];
        const int planeHeight = height >> x265_cli_csps[colorSpace].height[i];
        const size_t rowBytes = (size_t)planeWidth * bytesPerSample;
        const char* src = (const char*)pic.planes[i];
        for (int h = 0; h < planeHeight; h++)
        {
            const char* row = src;
            if (downshift)
            {
                const uint16_t* samples = (const uint16_t*)src;
                for (int w = 0; w < planeWidth; w++)
                    buf[w] = (char)(samples[w] >> (pic.bitDepth - 8));
                row = buf;
            }
            failed = std::fwrite(row, 1, rowBytes, ofs) != rowBytes;
            if (failed)
                return false;
            src += pic.stride[i];
        }
    }

    return true;
}
