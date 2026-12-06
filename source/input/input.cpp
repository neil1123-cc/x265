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

#include "input.h"
#include "threading.h"
#include "yuv.h"
#include "y4m.h"

#include <cerrno>
#include <climits>
#include <cstring>
#include <optional>
#if _WIN32
#include <windows.h>
#include <fcntl.h>
#include <io.h>
#else
#include <fcntl.h>
#include <poll.h>
#include <sys/stat.h>
#include <unistd.h>
#endif
#ifdef ENABLE_AVISYNTH
    #include "avs.h"
#endif
#ifdef ENABLE_LAVF
    #include "lavf.h"
#endif
#ifdef ENABLE_VPYSYNTH
    #include "vpyprocess.h"
#endif

using namespace X265_NS;

namespace
{
Lock stdinReadLock;
}

FILE* RawInputStream::open(const InputFileInfo& info)
{
    isCancelled = info.isCancelled;
    if (cancelled())
        return nullptr;

    if (!std::strcmp(info.filename, "-"))
    {
        file = stdin;
#if _WIN32
        _setmode(_fileno(file), _O_BINARY);
#endif
    }
#if !_WIN32
    else
    {
        struct stat infoStat;
        if (stat(info.filename, &infoStat) == 0 && S_ISFIFO(infoStat.st_mode))
        {
            // Opening a FIFO must also leave initialization able to observe cancellation.
            int fd = ::open(info.filename, O_RDONLY | O_NONBLOCK);
            if (fd >= 0)
            {
                file = fdopen(fd, "rb");
                if (!file)
                    close(fd);
            }
        }
        else
            file = x265_fopen(info.filename, "rb");
    }
#else
    else
        file = x265_fopen(info.filename, "rb");
#endif

    if (file)
    {
#if _WIN32
        int fd = _fileno(file);
        if (fd >= 0 && GetFileType(reinterpret_cast<HANDLE>(_get_osfhandle(fd))) == FILE_TYPE_PIPE)
            pipeFd = fd;
#else
        int fd = fileno(file);
        struct stat descriptorStat;
        if (fstat(fd, &descriptorStat) == 0 && (S_ISFIFO(descriptorStat.st_mode) || S_ISSOCK(descriptorStat.st_mode)))
            pipeFd = fd;
#endif
    }
    return file;
}

size_t RawInputStream::readPipe(void* data, size_t size)
{
    constexpr int waitMilliseconds = 20;
    while (!cancelled())
    {
        std::optional<ScopedLock> stdinLock;
#if _WIN32
        // Multiple raw inputs may share stdin. Keep peek and read together.
        if (file == stdin)
            stdinLock.emplace(stdinReadLock);
        HANDLE pipe = reinterpret_cast<HANDLE>(_get_osfhandle(pipeFd));
        DWORD available = 0;
        if (!PeekNamedPipe(pipe, nullptr, 0, nullptr, &available, nullptr))
        {
            DWORD error = GetLastError();
            eof.store(error == ERROR_BROKEN_PIPE || error == ERROR_PIPE_NOT_CONNECTED);
            return 0;
        }
        if (!available)
        {
            stdinLock.reset();
            Sleep(waitMilliseconds);
            continue;
        }
        if (cancelled())
            break;
        DWORD bytes = 0;
        if (ReadFile(pipe, data, (DWORD)X265_MIN(size, (size_t)available), &bytes, nullptr))
            return bytes;
        DWORD error = GetLastError();
        if (error == ERROR_MORE_DATA)
            return bytes;
        eof.store(error == ERROR_BROKEN_PIPE || error == ERROR_PIPE_NOT_CONNECTED);
        return 0;
#else
        struct pollfd ready = {pipeFd, POLLIN, 0};
        int count = poll(&ready, 1, waitMilliseconds);
        if (!count || (count < 0 && errno == EINTR))
            continue;
        if (count < 0 || cancelled())
            break;
        if (file == stdin)
        {
            stdinLock.emplace(stdinReadLock);
            if (poll(&ready, 1, 0) <= 0)
                continue;
        }
        if (cancelled())
            break;
        ssize_t bytes = ::read(pipeFd, data, X265_MIN(size, (size_t)INT_MAX));
        if (bytes < 0 && (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK))
            continue;
        eof.store(bytes == 0);
        return bytes > 0 ? (size_t)bytes : 0;
#endif
    }
    return 0;
}

size_t RawInputStream::read(void* data, size_t size)
{
    if (cancelled())
        return 0;
    if (!isPipe())
    {
        size_t bytes = std::fread(data, 1, size, file);
        eof.store(std::feof(file) != 0);
        return bytes;
    }

    size_t bytes = X265_MIN(size, bufferEnd - bufferPos);
    if (bytes)
    {
        std::memcpy(data, buffer + bufferPos, bytes);
        bufferPos += bytes;
    }
    while (bytes < size)
    {
        size_t received = readPipe(static_cast<unsigned char*>(data) + bytes, size - bytes);
        if (!received)
            break;
        bytes += received;
    }
    return bytes;
}

int RawInputStream::get()
{
    if (cancelled())
        return EOF;
    if (!isPipe())
    {
        int value = std::fgetc(file);
        if (value == EOF)
            eof.store(std::feof(file) != 0);
        return value;
    }
    if (file == stdin)
    {
        unsigned char value;
        return readPipe(&value, 1) ? value : EOF;
    }
    if (bufferPos == bufferEnd)
    {
        bufferPos = 0;
        bufferEnd = readPipe(buffer, sizeof(buffer));
        if (!bufferEnd)
            return EOF;
    }
    return buffer[bufferPos++];
}

InputFile* InputFile::open(InputFileInfo& info, bool bForceY4m, bool alpha, int format)
{
    const char * s = std::strrchr(info.filename, '.');

    if (bForceY4m || (s && !std::strcmp(s, ".y4m")))
        return new Y4MInput(info, alpha, format);

#ifdef ENABLE_AVISYNTH
    if (s && !std::strcmp(s, ".avs"))
        return new AVSInput(info);
#endif

#ifdef ENABLE_VPYSYNTH
    if (s && !std::strcmp(s, ".vpy"))
        return openVPYInput(info);
#endif

#ifdef ENABLE_LAVF
    if (s &&
        ( !std::strcmp(s, ".mp4")
        ||!std::strcmp(s, ".mkv")
        ||!std::strcmp(s, ".mpg")
        ||!std::strcmp(s, ".m1v")
        ||!std::strcmp(s, ".m2v")
        ||!std::strcmp(s, ".mpeg")
        ||!std::strcmp(s, ".m4v")
        ||!std::strcmp(s, ".m2ts")
        ||!std::strcmp(s, ".ts")
        ||!std::strcmp(s, ".avs")
        ||!std::strcmp(s, ".avi")
        ||!std::strcmp(s, ".ogv")
        ||!std::strcmp(s, ".wmv")
        ))
        return new LavfInput(info);
#endif
    return new YUVInput(info, alpha, format);
}
