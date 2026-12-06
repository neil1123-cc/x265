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
#define _FILE_OFFSET_BITS 64
#define _LARGEFILE_SOURCE
#include "y4m.h"
#include "common.h"

#include <climits>
#include <limits>
#include <cstdio>
#include <cstring>
#include <type_traits>

#define ENABLE_THREADING 1

using namespace X265_NS;
static const char header[] = {'F','R','A','M','E'};
static const char lengthTag[] = {'L','E','N','G','T','H','='};
Y4MInput::Y4MInput(InputFileInfo& info, bool alpha, int inputFormat)
    : frameLimit(info.encodeToFrame), format(inputFormat)
{
    for (int i = 0; i < QUEUE_SIZE; i++)
        buf[i] = nullptr;

    threadActive.store(false);
    failed.store(true);
    colorSpace = info.csp;
    alphaAvailable = alpha;
    sarWidth = info.sarWidth;
    sarHeight = info.sarHeight;
    width = info.width;
    height = info.height;
    rateNum = info.fpsNum;
    rateDenom = info.fpsDenom;
    depth = info.depth;
    framesize = 0;

    ifs = stream.open(info);
    if (ifs && !std::ferror(ifs) && parseHeader())
    {
        if ((format == 1 && width % 2) || (format == 2 && height % 2))
        {
            x265_log(nullptr, X265_LOG_ERROR, "y4m: packed dimensions must divide evenly between views\n");
            return;
        }
        if (format == 1) width /= 2;
        if (format == 2) height /= 2;
        bool frameSizeValid = true;
        uint32_t pixelbytes = depth > 8 ? 2 : 1;
        size_t packedWidth = (size_t)width * (size_t)(format == 1 ? 2 : 1);
        size_t packedHeight = (size_t)height * (size_t)(format == 2 ? 2 : 1);
        for (int i = 0; i < x265_cli_csps[colorSpace].planes + alphaAvailable; i++)
        {
            size_t w = packedWidth >> x265_cli_csps[colorSpace].width[i];
            size_t h = packedHeight >> x265_cli_csps[colorSpace].height[i];
            size_t planeBytes = w * h * pixelbytes;
            if (!w || !h || planeBytes / pixelbytes / h != w || framesize > SIZE_MAX - planeBytes)
            {
                x265_log(nullptr, X265_LOG_ERROR, "y4m: frame size exceeds supported range\n");
                frameSizeValid = false;
                break;
            }
            framesize += planeBytes;
        }

        if (frameSizeValid && framesize && framesize <= SIZE_MAX - sizeof(header) - 1)
        {
            threadActive.store(true);
            for (int q = 0; q < QUEUE_SIZE; q++)
            {
                buf[q] = X265_MALLOC(char, framesize);
                if (!buf[q])
                {
                    x265_log(nullptr, X265_LOG_ERROR, "y4m: buffer allocation failure, aborting\n");
                    threadActive.store(false);
                    break;
                }
            }
        }
        else if (frameSizeValid && framesize)
            x265_log(nullptr, X265_LOG_ERROR, "y4m: frame size exceeds supported range\n");
    }
    if (!threadActive.load())
    {
        if (ifs && ifs != stdin)
        {
            bool closeFailed = std::ferror(ifs) != 0;
            if (std::fclose(ifs))
                closeFailed = true;
            if (closeFailed)
                x265_log(nullptr, X265_LOG_WARNING, "y4m: unable to close input file after open failure\n");
        }
        ifs = nullptr;
        return;
    }

    info.width = width;
    info.height = height;
    info.sarHeight = sarHeight;
    info.sarWidth = sarWidth;
    info.fpsNum = rateNum;
    info.fpsDenom = rateDenom;
    info.csp = colorSpace;
    info.depth = depth;
    info.frameCount = frameCount;
    info.frameCountIsEstimate = frameCount <= 0;
    size_t estFrameSize = framesize + sizeof(header) + 1; /* assume basic FRAME\n headers */
    /* try to estimate frame count, if this is not stdin */
    if (ifs != stdin && !stream.isPipe())
    {
        int64_t cur = ftello(ifs);
        if (cur >= 0)
        {
            if (fseeko(ifs, 0, SEEK_END) == 0)
            {
                int64_t size = ftello(ifs);
                if (fseeko(ifs, cur, SEEK_SET) < 0)
                {
                    x265_log(nullptr, X265_LOG_ERROR, "y4m: unable to restore input position after frame count estimate\n");
                    failed.store(true);
                    threadActive.store(false);
                    return;
                }
                if (size > cur && (uint64_t)(size - cur) / estFrameSize <= INT_MAX)
                {
                    info.frameCount = (int)((uint64_t)(size - cur) / estFrameSize);
                    info.frameCountIsEstimate = true;
                }
                else if (size < 0)
                    clearerr(ifs);
            }
            else
                clearerr(ifs);
        }
        else
            clearerr(ifs);
    }
    if (info.skipFrames)
    {
        if (ifs != stdin && !stream.isPipe())
        {
            if ((uint64_t)estFrameSize > (uint64_t)INT64_MAX / (uint64_t)info.skipFrames)
            {
                x265_log(nullptr, X265_LOG_ERROR, "y4m: skip offset exceeds supported range\n");
                failed.store(true);
                threadActive.store(false);
            }
            else if (fseeko(ifs, (int64_t)estFrameSize * info.skipFrames, SEEK_CUR) < 0)
            {
                x265_log(nullptr, X265_LOG_ERROR, "y4m: unable to skip requested frames\n");
                failed.store(true);
                threadActive.store(false);
            }
        }
        else
            for (int i = 0; i < info.skipFrames; i++)
            {
                size_t skipHeaderBytes = stream.read(buf[0], estFrameSize - framesize);
                if (stream.cancelled())
                {
                    threadActive.store(false);
                    break;
                }
                if (skipHeaderBytes != estFrameSize - framesize)
                {
                    x265_log(nullptr, X265_LOG_ERROR, stream.isEof() ? "y4m: skip frame header truncated\n" : "y4m: skip frame header read failed\n");
                    failed.store(true);
                    threadActive.store(false);
                    break;
                }

                size_t skipFrameBytes = stream.read(buf[0], framesize);
                if (stream.cancelled())
                {
                    threadActive.store(false);
                    break;
                }
                if (skipFrameBytes != framesize)
                {
                    x265_log(nullptr, X265_LOG_ERROR, stream.isEof() ? "y4m: skip frame payload truncated\n" : "y4m: skip frame payload read failed\n");
                    failed.store(true);
                    threadActive.store(false);
                    break;
                }
            }
    }

    failed.store(!threadActive.load());
}
Y4MInput::~Y4MInput()
{
    if (ifs && ifs != stdin)
    {
        bool closeFailed = std::ferror(ifs) != 0;
        if (std::fclose(ifs))
            closeFailed = true;
        if (closeFailed)
            x265_log(nullptr, X265_LOG_WARNING, "y4m: unable to finalize input file state\n");
    }
    for (int i = 0; i < QUEUE_SIZE; i++)
        X265_FREE(buf[i]);
}

void Y4MInput::release()
{
    stopReader();
    stop();
    delete this;
}

void Y4MInput::stopReader()
{
    stream.stop();
    threadActive.store(false);
    readCount.poke();
    writeCount.poke();
}

bool Y4MInput::parseHeader()
{
    if (!ifs)
        return false;

    auto appendBoundedDigit = [](auto& value, int digit, int maxDigit) -> bool
    {
        using ValueType = std::decay_t<decltype(value)>;
        constexpr ValueType maxValue = std::numeric_limits<ValueType>::max();
        if (digit < 0 || digit > maxDigit || value > (maxValue - (ValueType)digit) / (ValueType)10)
            return false;
        value = value * (ValueType)10 + (ValueType)digit;
        return true;
    };
    auto appendCspChar = [](int& value, int c) -> bool
    {
        int digit = c - '0';
        if (!((c >= '0' && c <= '9') || c == 'm' || c == 'o' || c == 'n') || value > (INT_MAX - digit) / 10)
            return false;
        value = value * 10 + digit;
        return true;
    };

    int csp = 0;
    int d = 0;
    int c;
    bool headerValid = true;
    while ((c = stream.get()) != EOF)
    {
        // Skip Y4MPEG string
        while ((c != EOF) && (c != ' ') && (c != '\n'))
            c = stream.get();
        while (c == ' ')
        {
            // read parameter identifier
            switch (stream.get())
            {
            case 'W':
                width = 0;
                while ((c = stream.get()) != EOF)
                {
                    if (c == ' ' || c == '\n')
                        break;
                    else if (!appendBoundedDigit(width, c - '0', 9))
                        headerValid = false;
                }
                break;
            case 'H':
                height = 0;
                while ((c = stream.get()) != EOF)
                {
                    if (c == ' ' || c == '\n')
                        break;
                    else if (!appendBoundedDigit(height, c - '0', 9))
                        headerValid = false;
                }
                break;

            case 'F':
                rateNum = 0;
                rateDenom = 0;
                while ((c = stream.get()) != EOF)
                {
                    if (c == '.')
                    {
                        rateDenom = 1;
                        while ((c = stream.get()) != EOF)
                        {
                            if (c == ' ' || c == '\n')
                                break;
                            else
                            {
                                if (!appendBoundedDigit(rateNum, c - '0', 9) ||
                                    !appendBoundedDigit(rateDenom, 0, 9))
                                    headerValid = false;
                            }
                        }
                        break;
                    }
                    else if (c == ':')
                    {
                        while ((c = stream.get()) != EOF)
                        {
                            if (c == ' ' || c == '\n')
                                break;
                            else if (!appendBoundedDigit(rateDenom, c - '0', 9))
                                headerValid = false;
                        }
                        break;
                    }
                    else if (!appendBoundedDigit(rateNum, c - '0', 9))
                        headerValid = false;
                }
                break;

            case 'A':
                sarWidth = 0;
                sarHeight = 0;
                while ((c = stream.get()) != EOF)
                {
                    if (c == ':')
                    {
                        while ((c = stream.get()) != EOF)
                        {
                            if (c == ' ' || c == '\n')
                                break;
                            else if (!appendBoundedDigit(sarHeight, c - '0', 9))
                                headerValid = false;
                        }
                        break;
                    }
                    else if (!appendBoundedDigit(sarWidth, c - '0', 9))
                        headerValid = false;
                }
                break;

            case 'C':
                csp = 0;
                d = 0;
                while ((c = stream.get()) != EOF)
                {
                    if ((c >= '0' && c <= '9') || c == 'm' || c == 'o' || c == 'n')
                    {
                        if (!appendCspChar(csp, c))
                            headerValid = false;
                    }
                    else if (c == 'p')
                    {
                        // example: C420p16
                        while ((c = stream.get()) != EOF)
                        {
                            if (c <= '9' && c >= '0')
                            {
                                if (!appendBoundedDigit(d, c - '0', 9))
                                    headerValid = false;
                            }
                            else
                                break;
                        }
                        break;
                    }
                    else
                        break;
                }

                if (csp / 100 == ('m'-'0')*1000 + ('o'-'0')*100 + ('n'-'0')*10 + ('o'-'0'))
                {
                    colorSpace = X265_CSP_I400;
                    d = csp % 100;
                }
                else if (csp / 10 == ('m'-'0')*1000 + ('o'-'0')*100 + ('n'-'0')*10 + ('o'-'0'))
                {
                    colorSpace = X265_CSP_I400;
                    d = csp % 10;
                }
                else if (csp == ('m'-'0')*1000 + ('o'-'0')*100 + ('n'-'0')*10 + ('o'-'0'))
                {
                    colorSpace = X265_CSP_I400;
                    d = 8;
                }
                else
                    colorSpace = (csp == 444) ? X265_CSP_I444 : (csp == 422) ? X265_CSP_I422 : X265_CSP_I420;

                if (d >= 8 && d <= 16)
                    depth = d;
                break;
            case 'X':
            {
                size_t matched = 0;
                while (matched < sizeof(lengthTag) && (c = stream.get()) == lengthTag[matched])
                    matched++;
                if (matched == sizeof(lengthTag))
                {
                    int length = 0;
                    while ((c = stream.get()) != EOF && c != ' ' && c != '\n')
                        if (!appendBoundedDigit(length, c - '0', 9))
                            headerValid = false;
                    frameCount = length > 0 ? length : -1;
                }
                else
                    while (c != EOF && c != ' ' && c != '\n')
                        c = stream.get();
                break;
            }
            default:
                while ((c = stream.get()) != EOF)
                {
                    // consume this unsupported configuration word
                    if (c == ' ' || c == '\n')
                        break;
                }
                break;
            }
        }

        if (c == '\n')
            break;
    }

    if (stream.cancelled())
        return false;
    if (c != '\n')
    {
        x265_log(nullptr, X265_LOG_ERROR, stream.isEof() ? "y4m: stream header truncated\n" : "y4m: stream header read failed\n");
        return false;
    }
    if (!headerValid || rateNum > INT_MAX || rateDenom > INT_MAX || sarWidth > INT_MAX || sarHeight > INT_MAX)
    {
        x265_log(nullptr, X265_LOG_ERROR, "y4m: header value exceeds supported range\n");
        return false;
    }

    if (width < MIN_FRAME_WIDTH || width > MAX_FRAME_WIDTH ||
        height < MIN_FRAME_HEIGHT || height > MAX_FRAME_HEIGHT ||
        rateDenom == 0 || rateNum == 0 ||
        (rateNum / rateDenom) < 1 || (rateNum / rateDenom) > MAX_FRAME_RATE ||
        colorSpace < X265_CSP_I400 || colorSpace >= X265_CSP_COUNT)
        return false;

    return true;
}

void Y4MInput::startReader()
{
#if ENABLE_THREADING
    if (threadActive.load() && !start())
    {
        x265_log(nullptr, X265_LOG_ERROR, "y4m: unable to start reader thread\n");
        failed.store(true);
        threadActive.store(false);
        writeCount.poke();
    }
#endif
}

void Y4MInput::threadMain()
{
    THREAD_NAME("Y4MRead", 0);
    while (threadActive.load())
    {
        if (!populateFrameQueue())
            break;
    }

    threadActive.store(false);
    writeCount.poke();
}
bool Y4MInput::populateFrameQueue()
{
    if (!ifs)
        return false;
    /* wait for room in the ring buffer before starting the next read */
    int written = writeCount.get();
    if (frameLimit && written >= frameLimit)
        return false;
    int read = readCount.get();
    while (threadActive.load() && written - read > QUEUE_SIZE - 2)
        read = readCount.waitForChange(read, [this] { return !threadActive.load(); });
    if (!threadActive.load())
        return false;

    /* strip off the FRAME\n header */
    char hbuf[sizeof(header) + 1];
    size_t headerBytes = stream.read(hbuf, sizeof(hbuf));
    if (stream.cancelled() || (!headerBytes && stream.isEof()))
        return false;
    if (headerBytes != sizeof(hbuf) || std::memcmp(hbuf, header, sizeof(header)))
    {
        const char* message = headerBytes == sizeof(hbuf) ? "y4m: frame header missing\n" :
                              stream.isEof() ? "y4m: frame header truncated\n" : "y4m: frame header read failed\n";
        x265_log(nullptr, X265_LOG_ERROR, "%s", message);
        failed.store(true);
        return false;
    }
    /* consume bytes up to line feed */
    int c = hbuf[sizeof(header)];
    while (c != '\n')
    {
        if ((c = stream.get()) == EOF)
        {
            if (stream.cancelled())
                return false;
            x265_log(nullptr, X265_LOG_ERROR, stream.isEof() ? "y4m: frame header truncated\n" : "y4m: frame header read failed\n");
            failed.store(true);
            return false;
        }
    }
    ProfileScopeEvent(frameRead);
    size_t frameBytes = stream.read(buf[written % QUEUE_SIZE], framesize);
    if (stream.cancelled())
        return false;
    if (frameBytes == framesize)
    {
        writeCount.incr();
        return true;
    }
    else
    {
        x265_log(nullptr, X265_LOG_ERROR, stream.isEof() ? "y4m: frame payload truncated\n" : "y4m: frame payload read failed\n");
        failed.store(true);
        return false;
    }
}

bool Y4MInput::readPicture(x265_picture& pic)
{
    int read = readCount.get();
    int written = writeCount.get();

#if ENABLE_THREADING

    if (read == written)
        written = writeCount.waitForChange(written, [this] { return !threadActive.load(); });

#else

    if (read == written && populateFrameQueue())
        written = writeCount.get();

#endif // if ENABLE_THREADING

    if (read < written && !stream.cancelled())
    {
        int pixelbytes = depth > 8 ? 2 : 1;
        pic.bitDepth = depth;
        pic.framesize = framesize;
        pic.height = height;
        pic.width = width;
        pic.colorSpace = colorSpace;
        pic.format = format;
        const int packedWidth = width * (format == 1 ? 2 : 1);
        const int packedHeight = height * (format == 2 ? 2 : 1);
        const x265_cli_csp& csp = x265_cli_csps[colorSpace];
        char* plane = buf[read % QUEUE_SIZE];
        for (int i = 0; i < csp.planes + alphaAvailable; i++)
        {
            pic.stride[i] = (packedWidth >> csp.width[i]) * pixelbytes;
            pic.planes[i] = plane;
            plane += (size_t)pic.stride[i] * (packedHeight >> csp.height[i]);
        }
        readCount.incr();
        return true;
    }
    else
        return false;
}
