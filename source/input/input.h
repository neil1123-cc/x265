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

#ifndef X265_INPUT_H
#define X265_INPUT_H

#define MIN_FRAME_WIDTH 64
#define MAX_FRAME_WIDTH 16384
#define MIN_FRAME_HEIGHT 64
#define MAX_FRAME_HEIGHT 8704
#define MIN_FRAME_RATE 1
#define MAX_FRAME_RATE 300

#include "common.h"
#include <atomic>
#include <cstdio>

namespace X265_NS {
// private x265 namespace

struct InputFileInfo
{
    /* possibly user-supplied, possibly read from file header */
    int width;
    int height;
    int csp;
    int depth;
    int fpsNum;
    int fpsDenom;
    int sarWidth;
    int sarHeight;
    int frameCount;
    bool frameCountIsEstimate = false;
    int timebaseNum;
    int timebaseDenom;

    /* user supplied */
    int skipFrames;
    int encodeToFrame;
    const char *filename;
    bool (*isCancelled)() = nullptr;
};

class RawInputStream
{
    FILE* file = nullptr;
    int pipeFd = -1;
    bool (*isCancelled)() = nullptr;
    std::atomic<bool> stopped{false};
    std::atomic<bool> eof{false};
    unsigned char buffer[4096];
    size_t bufferPos = 0;
    size_t bufferEnd = 0;

    size_t readPipe(void* data, size_t size);

public:
    FILE* open(const InputFileInfo& info);
    bool isPipe() const { return pipeFd >= 0; }
    bool cancelled() const { return stopped.load() || (isCancelled && isCancelled()); }
    bool isEof() const { return eof.load(); }
    void stop() { stopped.store(true); }
    size_t read(void* data, size_t size);
    int get();
};

class InputFile
{
protected:

    virtual ~InputFile()  {}

public:

    InputFile()           {}

    static InputFile* open(InputFileInfo& info, bool bForceY4m, bool alpha, int format);

    virtual void startReader() = 0;

    virtual void stopReader() {}

    virtual void release() = 0;

    virtual bool readPicture(x265_picture& pic) = 0;

    virtual bool isEof() const = 0;

    virtual bool isFail() = 0;

    virtual const char *getName() const = 0;

    virtual int getWidth() const = 0;

    virtual int getHeight() const = 0;
};
}

#endif // ifndef X265_INPUT_H
