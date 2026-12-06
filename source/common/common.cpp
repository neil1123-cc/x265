/*****************************************************************************
 * Copyright (C) 2013-2020 MulticoreWare, Inc
 *
 * Authors: Deepthi Nandakumar <deepthi@multicorewareinc.com>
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
#include "slice.h"
#include "threading.h"
#include "x265.h"

#include <cmath>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>

#if _WIN32
#include <cerrno>
#include <memory>
#include <sys/types.h>
#include <sys/timeb.h>
#include <io.h>
#include <fcntl.h>
#else
#include <sys/time.h>
#endif

namespace X265_NS {

#if CHECKED_BUILD || _DEBUG
int g_checkFailures;
#endif

int64_t x265_mdate(void)
{
#if _WIN32
    struct timeb tb;
    ftime(&tb);
    return ((int64_t)tb.time * 1000 + (int64_t)tb.millitm) * 1000;
#else
    struct timeval tv_date;
    gettimeofday(&tv_date, nullptr);
    return (int64_t)tv_date.tv_sec * 1000000 + (int64_t)tv_date.tv_usec;
#endif
}

#define X265_ALIGNBYTES 64

#if _WIN32
#if defined(__MINGW32__) && !defined(__MINGW64_VERSION_MAJOR)
#define _aligned_malloc __mingw_aligned_malloc
#define _aligned_free   __mingw_aligned_free
#include "malloc.h"
#endif

void *x265_malloc(size_t size)
{
    return _aligned_malloc(size, X265_ALIGNBYTES);
}

void x265_free(void *ptr)
{
    if (ptr) _aligned_free(ptr);
}

#else // if _WIN32
void *x265_malloc(size_t size)
{
    void *ptr;

    if (posix_memalign((void**)&ptr, X265_ALIGNBYTES, size) == 0)
        return ptr;
    else
        return nullptr;
}

void x265_free(void *ptr)
{
    if (ptr) std::free(ptr);
}

#endif // if _WIN32

/* Not a general-purpose function; multiplies input by -1/6 to convert
 * qp to qscale. */
int x265_exp2fix8(double x)
{
    int i = (int)(x * (-64.f / 6.f) + 512.5f);

    if (i < 0) return 0;
    if (i > 1023) return 0xffff;
    return (x265_exp2_lut[i & 63] + 256) << (i >> 6) >> 8;
}

void general_log(const x265_param* param, const char* caller, int level, const char* fmt, ...)
{
    if (param && level > param->logLevel && (!param->logfn || level > param->logfLevel))
        return;
    const int bufferSize = 4096;
    char buffer[bufferSize];
    int p = 0;
    const char* log_level;
    switch (level)
    {
    case X265_LOG_ERROR:
        log_level = "error";
        break;
    case X265_LOG_WARNING:
        log_level = "warning";
        break;
    case X265_LOG_INFO:
        log_level = "info";
        break;
    case X265_LOG_DEBUG:
        log_level = "debug";
        break;
    case X265_LOG_FULL:
        log_level = "full";
        break;
    default:
        log_level = "unknown";
        break;
    }

    if (caller)
        p += std::snprintf(buffer, sizeof(buffer), "%-4s [%s]: ", caller, log_level);
    va_list arg;
    va_start(arg, fmt);
    std::vsnprintf(buffer + p, bufferSize - p, fmt, arg);
    va_end(arg);
    if (!param || level <= param->logLevel)
        std::fputs(buffer, stderr);
    if (param && param->logfn && level <= param->logfLevel)
    {
        FILE* fp = x265_fopen(param->logfn, "ab");
        if (fp)
        {
            if (std::ferror(fp))
            {
                bool closeFailed = std::ferror(fp) != 0;
                if (std::fclose(fp))
                    closeFailed = true;
                if (closeFailed)
                    std::fputs("x265 [warning]: unable to close log file after open failure\n", stderr);
            }
            else
            {
                bool closeFailed = std::fputs(buffer, fp) == EOF || std::ferror(fp);
                if (std::fclose(fp))
                    closeFailed = true;
                if (closeFailed)
                    std::fputs("x265 [warning]: unable to finalize log file state\n", stderr);
            }
        }
    }
}

#if _WIN32
/* For Unicode filenames in Windows we convert UTF-8 strings to UTF-16 and we use _w functions.
 * For other OS we do not make any changes. */
void general_log_file(const x265_param* param, const char* caller, int level, const char* fmt, ...)
{
    if (param && level > param->logLevel)
        return;
    const int bufferSize = 4096;
    char buffer[bufferSize];
    int p = 0;
    const char* log_level;
    switch (level)
    {
    case X265_LOG_ERROR:
        log_level = "error";
        break;
    case X265_LOG_WARNING:
        log_level = "warning";
        break;
    case X265_LOG_INFO:
        log_level = "info";
        break;
    case X265_LOG_DEBUG:
        log_level = "debug";
        break;
    case X265_LOG_FULL:
        log_level = "full";
        break;
    default:
        log_level = "unknown";
        break;
    }

    if (caller)
        p += std::snprintf(buffer, sizeof(buffer), "%-4s [%s]: ", caller, log_level);
    va_list arg;
    va_start(arg, fmt);
    std::vsnprintf(buffer + p, bufferSize - p, fmt, arg);
    va_end(arg);

    if (!(param && level > param->logLevel))
    {
        HANDLE console = GetStdHandle(STD_ERROR_HANDLE);
        DWORD mode;
        if (GetConsoleMode(console, &mode))
        {
            wchar_t buf_utf16[bufferSize];
            int length_utf16 = MultiByteToWideChar(CP_UTF8, 0, buffer, -1, buf_utf16, sizeof(buf_utf16) / sizeof(wchar_t)) - 1;
            if (length_utf16 > 0)
                WriteConsoleW(console, buf_utf16, length_utf16, &mode, nullptr);
        }
        else
            std::fputs(buffer, stderr);
    }
}

struct WidePathDeleter
{
    void operator()(wchar_t* path) const
    {
        const int error = errno;
        std::free(path);
        errno = error;
    }
};

static std::unique_ptr<wchar_t, WidePathDeleter> utf8ToWidePath(const char* path)
{
    if (!path)
    {
        errno = EINVAL;
        return {};
    }

    const int length = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, path, -1, nullptr, 0);
    if (!length)
    {
        errno = EILSEQ;
        return {};
    }
    std::unique_ptr<wchar_t, WidePathDeleter> wide(static_cast<wchar_t*>(std::malloc((size_t)length * sizeof(wchar_t))));
    if (!wide)
    {
        errno = ENOMEM;
        return {};
    }
    if (!MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, path, -1, wide.get(), length))
    {
        errno = EILSEQ;
        return {};
    }
    return wide;
}

FILE* x265_fopen(const char* fileName, const char* mode)
{
    wchar_t mode_utf16[16];
    if (!mode || !MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, mode, -1, mode_utf16, 16))
    {
        errno = EINVAL;
        return nullptr;
    }
    const auto path = utf8ToWidePath(fileName);
    return path ? _wfopen(path.get(), mode_utf16) : nullptr;
}

int x265_unlink(const char* fileName)
{
    const auto path = utf8ToWidePath(fileName);
    return path ? _wunlink(path.get()) : -1;
}

int x265_rename(const char* oldName, const char* newName)
{
    const auto oldPath = utf8ToWidePath(oldName);
    if (!oldPath)
        return -1;
    const auto newPath = utf8ToWidePath(newName);
    return newPath ? _wrename(oldPath.get(), newPath.get()) : -1;
}

int x265_replace_file(const char* source, const char* target)
{
    const auto from = utf8ToWidePath(source);
    const auto to = utf8ToWidePath(target);
    return from && to && MoveFileExW(from.get(), to.get(), MOVEFILE_REPLACE_EXISTING) ? 0 : -1;
}
#endif

double x265_ssim2dB(double ssim)
{
    double inv_ssim = 1 - ssim;

    if (inv_ssim <= 0.0000000001) /* Max 100dB */
        return 100;

    return -10.0 * std::log10(inv_ssim);
}

/* The qscale - qp conversion is specified in the standards.
 * Approx qscale increases by 12%  with every qp increment */
double x265_qScale2qp(double qScale)
{
    return 12.0 + 6.0 * (double)X265_LOG2(qScale / 0.85);
}

double x265_qp2qScale(double qp)
{
    return 0.85 * std::pow(2.0, (qp - 12.0) / 6.0);
}

uint32_t x265_picturePlaneSize(int csp, int width, int height, int plane)
{
    uint32_t size = (uint32_t)(width >> x265_cli_csps[csp].width[plane]) * (height >> x265_cli_csps[csp].height[plane]);

    return size;
}

char* x265_slurp_file(const char *filename)
{
    if (!filename)
        return nullptr;

    int bError = 0;
    size_t fSize = 0;
    size_t readBytes = 0;
    long fileSize = 0;
    char *buf = nullptr;
    bool closeFailed = false;

    FILE *fh = x265_fopen(filename, "rb");
    if (!fh)
    {
        x265_log_file(nullptr, X265_LOG_ERROR, "unable to open file %s\n", filename);
        return nullptr;
    }
    else if (std::ferror(fh))
    {
        closeFailed = std::ferror(fh) != 0;
        if (std::fclose(fh))
            closeFailed = true;
        if (closeFailed)
            x265_log_file(nullptr, X265_LOG_WARNING, "unable to close file %s after open failure\n", filename);
        x265_log_file(nullptr, X265_LOG_ERROR, "unable to open file %s\n", filename);
        return nullptr;
    }

    bError |= std::fseek(fh, 0, SEEK_END) < 0;
    fileSize = std::ftell(fh);
    bError |= fileSize <= 0;
    if (!bError)
    {
        bError |= (uint64_t)fileSize > (uint64_t)SIZE_MAX - 2;
        if (!bError)
            fSize = (size_t)fileSize;
    }
    bError |= std::fseek(fh, 0, SEEK_SET) < 0;
    if (bError)
        goto error;

    buf = X265_MALLOC(char, fSize + 2);
    if (!buf)
    {
        x265_log(nullptr, X265_LOG_ERROR, "unable to allocate memory\n");
        goto error;
    }

    readBytes = std::fread(buf, 1, fSize, fh);
    bError |= readBytes != fSize;
    if (!bError && buf[fSize - 1] != '\n')
        buf[fSize++] = '\n';
    if (!bError)
        buf[fSize] = 0;
    closeFailed = std::ferror(fh) != 0;
    if (std::fclose(fh))
        closeFailed = true;
    bError |= closeFailed;

    if (bError)
    {
        x265_log(nullptr, X265_LOG_ERROR, "unable to read the file\n");
        X265_FREE(buf);
        buf = nullptr;
    }
    return buf;

error:
    closeFailed = std::ferror(fh) != 0;
    if (std::fclose(fh))
        closeFailed = true;
    if (closeFailed)
        x265_log_file(nullptr, X265_LOG_WARNING, "unable to close file %s after read failure\n", filename);
    return nullptr;
}

}
