/*****************************************************************************
 * Copyright (C) 2013-2020 MulticoreWare, Inc
 *
 * Authors: Vladimir Kontserenko <djatom@beatrice-raws.org>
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

#ifndef X265_VPY_H
#define X265_VPY_H

#include <cstddef>
#include <cstdint>
#include <condition_variable>
#include <mutex>

#include <vapoursynth/VSScript4.h>

#if VSSCRIPT_API_VERSION < VS_MAKE_VERSION(4, 1)
#error VapourSynth input requires VSScript API 4.1 or later
#endif

#include "input.h"

#if _WIN32
    #include <windows.h>
    using lib_t = HMODULE;
    using func_t = FARPROC;
    using string_t = LPCWSTR;
#else
    #include <dlfcn.h>
    using lib_t = void*;
    using func_t = void*;
    using string_t = const char*;
#endif

#define BUFFER_SIZE 4096

namespace X265_NS {

class VPYInput : public InputFile
{
protected:

    int nextFrame {0};

    bool vpyFailed {false};
    bool (*isCancelled)() = nullptr;

    size_t frame_size {0};
    uint8_t* frame_buffer {nullptr};
    char real_filename[BUFFER_SIZE] {0};
    InputFileInfo _info;

    lib_t vss_library {nullptr};
    const VSSCRIPTAPI* vssapi = nullptr;
    const VSAPI* vsapi = nullptr;

    VSScript* script = nullptr;

    VSNode* node = nullptr;

    const VSFrame* frame0 = nullptr;

    std::mutex frameMutex;
    std::condition_variable frameChanged;
    struct FrameSlot
    {
        const VSFrame* frame;
        bool ready;
    };
    FrameSlot* reorderFrames = nullptr;
    int reorderCapacity = 0;
    int totalFrames {0};
    int parallelRequests {1};
    int nextRequest {0};
    int requestsInFlight {0};
    bool asyncFailed {false};
    bool stopped {false};

    void load_vs();
    bool cancelled() const { return isCancelled && isCancelled(); }
    bool requestNextFrame();
    static void VS_CC frameDoneCallback(void*, const VSFrame*, int, VSNode*, const char*);

    string_t libname = nullptr;
    void vs_open();
    #if _WIN32
        wchar_t libname_buffer[BUFFER_SIZE];
        void vs_close() { FreeLibrary(vss_library); vss_library = nullptr; }
        func_t vs_address(LPCSTR func) { return GetProcAddress(vss_library, func); }
    #else
        char libname_buffer[BUFFER_SIZE];
        void vs_close() { dlclose(vss_library); vss_library = nullptr; }
        func_t vs_address(const char * func) { return dlsym(vss_library, func); }
    #endif

public:

    VPYInput(InputFileInfo& info);

    virtual ~VPYInput();

    void release();

    bool isEof() const { return nextFrame >= totalFrames; }

    bool isFail() { return vpyFailed; }

    void startReader();
    void stopReader();

    bool readPicture(x265_picture&);

    const char* getName() const { return "vpy"; }

    int getWidth() const { return _info.width; }

    int getHeight() const { return _info.height; }
};
}

#endif // ifndef X265_VPY_H
