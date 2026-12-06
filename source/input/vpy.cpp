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

#include "vpy.h"
#include "common.h"

#include <climits>
#include <cstdlib>
#include <cstring>
#include <new>

using namespace X265_NS;

void VS_CC VPYInput::frameDoneCallback(void* userData, const VSFrame* frame, int n, VSNode*, const char* error)
{
    auto* input = static_cast<VPYInput*>(userData);
    std::lock_guard<std::mutex> lock(input->frameMutex);
    if (!frame && !input->stopped && !input->cancelled())
    {
        input->asyncFailed = true;
        general_log(nullptr, "vpy", X265_LOG_ERROR, "error occurred while reading frame %d: %s\n", n, error ? error : "unknown VapourSynth error");
    }
    input->reorderFrames[n % input->reorderCapacity] = {frame, true};
    --input->requestsInFlight;
    // Keep the lock through notification so release cannot destroy callback state early.
    input->frameChanged.notify_all();
}

bool VPYInput::requestNextFrame()
{
    int n;
    {
        std::lock_guard<std::mutex> lock(frameMutex);
        if (stopped || asyncFailed || cancelled() || nextRequest >= totalFrames ||
            nextRequest - nextFrame >= reorderCapacity)
            return false;
        n = nextRequest++;
        ++requestsInFlight;
    }
    vsapi->getFrameAsync(n, node, frameDoneCallback, this);
    return true;
}

void VPYInput::vs_open()
{
#if _WIN32
    if (libname)
        vss_library = LoadLibraryW(libname);
    else if (const wchar_t* path = _wgetenv(L"VSSCRIPT_PATH"); path && *path)
        vss_library = LoadLibraryExW(path, nullptr, LOAD_WITH_ALTERED_SEARCH_PATH);
    else
        vss_library = LoadLibraryW(L"VSScript.dll");
#else
    const char* path = libname ? libname : std::getenv("VSSCRIPT_PATH");
    const int flags = RTLD_GLOBAL | RTLD_NOW;
    if (path && *path)
    {
        vss_library = dlopen(path, flags);
        return;
    }
#ifdef __MACH__
    vss_library = dlopen("libvapoursynth-script.dylib", flags);
    if (!vss_library)
        vss_library = dlopen("libvsscript.dylib", flags);
#else
    vss_library = dlopen("libvapoursynth-script.so", flags);
    if (!vss_library)
        vss_library = dlopen("libvsscript.so", flags);
#endif
#endif
}

void VPYInput::load_vs()
{
    vpyFailed = true;
    vs_open();
    if (cancelled())
        return;
    if (!vss_library)
    {
        general_log(nullptr, "vpy", X265_LOG_ERROR, "failed to load VapourSynth\n");
        return;
    }
    auto getScriptAPI = reinterpret_cast<decltype(&getVSScriptAPI)>(vs_address("getVSScriptAPI"));
#if _WIN32 && !defined(_WIN64)
    if (!getScriptAPI)
        getScriptAPI = reinterpret_cast<decltype(&getVSScriptAPI)>(vs_address("_getVSScriptAPI@4"));
    if (!getScriptAPI)
        getScriptAPI = reinterpret_cast<decltype(&getVSScriptAPI)>(vs_address("getVSScriptAPI@4"));
#endif
    if (!getScriptAPI)
    {
        general_log(nullptr, "vpy", X265_LOG_ERROR, "failed to find the VapourSynth script API entry point\n");
        return;
    }
    vssapi = getScriptAPI(VS_MAKE_VERSION(4, 1));
    if (cancelled())
        return;
    if (!vssapi)
    {
        general_log(nullptr, "vpy", X265_LOG_ERROR, "failed to initialize VSScript API 4.1\n");
        return;
    }
    vsapi = vssapi->getVSAPI(VS_MAKE_VERSION(4, 0));
    if (cancelled())
        return;
    if(!vsapi)
    {
        general_log(nullptr, "vpy", X265_LOG_ERROR, "failed to get VapourSynth API\n");
        return;
    }

    vpyFailed = false;
}

VPYInput::VPYInput(InputFileInfo& info)
    : isCancelled(info.isCancelled)
{
    if (cancelled())
    {
        vpyFailed = true;
        return;
    }

    const char* filename_pos = info.filename[0] == '[' ? std::strstr(info.filename, "]://") : nullptr;
    const char* scriptName = filename_pos ? filename_pos + 4 : info.filename;
    const size_t scriptLength = std::strlen(scriptName);
    const size_t libraryLength = filename_pos ? filename_pos - info.filename - 1 : 0;
    if (scriptLength >= sizeof(real_filename) || libraryLength >= BUFFER_SIZE)
    {
        general_log(nullptr, "vpy", X265_LOG_ERROR, "VapourSynth input path is too long\n");
        vpyFailed = true;
        return;
    }
    std::memcpy(real_filename, scriptName, scriptLength + 1);
    if (filename_pos) {
        char real_libname[BUFFER_SIZE] {0};
        std::memcpy(real_libname, info.filename + 1, libraryLength);
        #if _WIN32
            if(MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, real_libname, -1, libname_buffer, sizeof(libname_buffer)/sizeof(wchar_t))) {
                libname = libname_buffer;
            }
            else {
                general_log(nullptr, "vpy", X265_LOG_ERROR, "Unable to parse VapourSynth library path\n");
                vpyFailed = true;
                return;
            }
        #else
            std::snprintf(libname_buffer, sizeof(libname_buffer), "%s", real_libname);
            libname = libname_buffer;
        #endif
        general_log(nullptr, "vpy", X265_LOG_INFO, "Using external VapourSynth library from %s\n", real_libname);
    }

    load_vs();
    if (vpyFailed || cancelled())
    {
        vpyFailed = true;
        return;
    }

    nextFrame = info.skipFrames;

    // The worker can only observe cancellation between synchronous library calls.
    script = vssapi->createScript(nullptr);
    if (cancelled() || !script)
    {
        if (!script && !cancelled())
            general_log(nullptr, "vpy", X265_LOG_ERROR, "failed to create VapourSynth script environment\n");
        vpyFailed = true;
        return;
    }
    vssapi->evalSetWorkingDir(script, 1);
    const int scriptResult = vssapi->evaluateFile(script, real_filename);
    if (cancelled())
    {
        vpyFailed = true;
        return;
    }
    if (scriptResult)
    {
        const char* scriptError = vssapi->getError(script);
        general_log(nullptr, "vpy", X265_LOG_ERROR, "Can't evaluate script: %s\n", scriptError ? scriptError : "unknown VapourSynth script error");
        vpyFailed = true;
        return;
    }

    node = vssapi->getOutputNode(script, 0);
    if (cancelled())
    {
        vpyFailed = true;
        return;
    }
    if (!node || vsapi->getNodeType(node) != mtVideo)
    {
        general_log(nullptr, "vpy", X265_LOG_ERROR, "`%s' has no video data\n", real_filename);
        vpyFailed = true;
        return;
    }

    VSCore* core = vssapi->getCore(script);
    if(!core)
    {
        general_log(nullptr, "vpy", X265_LOG_ERROR, "failed to get VapourSynth core\n");
        vpyFailed = true;
        return;
    }

    VSCoreInfo coreInfo{};
    vsapi->getCoreInfo(core, &coreInfo);
    parallelRequests = (std::max)(1, coreInfo.numThreads);
    general_log(nullptr, "vpy", X265_LOG_INFO, "VapourSynth Core R%d\n", coreInfo.core);

    const VSVideoInfo* vi = vsapi->getVideoInfo(node);
    if(!vi)
    {
        general_log(nullptr, "vpy", X265_LOG_ERROR, "failed to get VapourSynth video info\n");
        vpyFailed = true;
        return;
    }
    const VSVideoFormat& format = vi->format;
    if (format.colorFamily == cfUndefined || vi->width <= 0 || vi->height <= 0)
    {
        general_log(nullptr, "vpy", X265_LOG_ERROR, "only constant video formats are supported\n");
        vpyFailed = true;
        return;
    }
    info.width = vi->width;
    info.height = vi->height;

    if (nextFrame < 0 || nextFrame >= vi->numFrames)
    {
        general_log(nullptr, "vpy", X265_LOG_ERROR, "requested VapourSynth starting frame is outside the clip\n");
        vpyFailed = true;
        return;
    }

    if (cancelled())
    {
        vpyFailed = true;
        return;
    }
    char errbuf[256]{};
    frame0 = vsapi->getFrame(nextFrame, node, errbuf, sizeof(errbuf));
    if (cancelled())
    {
        vpyFailed = true;
        return;
    }
    if(!frame0)
    {
        general_log(nullptr, "vpy", X265_LOG_ERROR, "%s occurred while getting frame 0\n", errbuf);
        vpyFailed = true;
        return;
    }
    const VSMap* frameProps0 = vsapi->getFramePropertiesRO(frame0);
    if(!frameProps0)
    {
        general_log(nullptr, "vpy", X265_LOG_ERROR, "failed to get VapourSynth frame properties for frame 0\n");
        vpyFailed = true;
        return;
    }

    info.sarWidth = vsapi->mapNumElements(frameProps0, "_SARNum") > 0 ? vsapi->mapGetInt(frameProps0, "_SARNum", 0, nullptr) : 0;
    info.sarHeight = vsapi->mapNumElements(frameProps0, "_SARDen") > 0 ? vsapi->mapGetInt(frameProps0, "_SARDen", 0, nullptr) : 0;
    if(vi->fpsNum == 0 && vi->fpsDen == 0) // VFR detection
    {
        int errDurNum, errDurDen;
        int64_t rateDen = vsapi->mapGetInt(frameProps0, "_DurationNum", 0, &errDurNum);
        int64_t rateNum = vsapi->mapGetInt(frameProps0, "_DurationDen", 0, &errDurDen);

        if(errDurNum || errDurDen)
        {
            general_log(nullptr, "vpy", X265_LOG_ERROR, "VFR: missing FPS values at frame 0");
            vpyFailed = true;
            return;
        }

        if(!rateNum)
        {
            general_log(nullptr, "vpy", X265_LOG_ERROR, "VFR: FPS numerator is zero at frame 0");
            vpyFailed = true;
            return;
        }

        /* Force CFR until we have support for VFR by x265 */
        info.fpsNum   = rateNum;
        info.fpsDenom = rateDen;
        general_log(nullptr, "vpy", X265_LOG_INFO, "VideoNode is VFR, but x265 doesn't support that at the moment. Forcing CFR\n");
    }
    else
    {
        info.fpsNum   = vi->fpsNum;
        info.fpsDenom = vi->fpsDen;
    }

    info.frameCount = totalFrames = vi->numFrames;
    info.depth = format.bitsPerSample;

    if (info.encodeToFrame > 0 && info.encodeToFrame < totalFrames - nextFrame)
        totalFrames = info.encodeToFrame + nextFrame;

    bool supportedFormat = false;
    if (format.sampleType == stInteger && info.depth >= 8 && info.depth <= 16)
    {
        if (format.colorFamily == cfYUV)
        {
            if (format.subSamplingW == 0 && format.subSamplingH == 0) {
                info.csp = X265_CSP_I444;
                supportedFormat = true;
                general_log(nullptr, "vpy", X265_LOG_INFO, "Video colorspace: YUV444 (YV24)\n");
            }
            else if (format.subSamplingW == 1 && format.subSamplingH == 0) {
                info.csp = X265_CSP_I422;
                supportedFormat = true;
                general_log(nullptr, "vpy", X265_LOG_INFO, "Video colorspace: YUV422 (YV16)\n");
            }
            else if (format.subSamplingW == 1 && format.subSamplingH == 1) {
                info.csp = X265_CSP_I420;
                supportedFormat = true;
                general_log(nullptr, "vpy", X265_LOG_INFO, "Video colorspace: YUV420 (YV12)\n");
            }
        }
        else if (format.colorFamily == cfGray) {
            info.csp = X265_CSP_I400;
            supportedFormat = true;
            general_log(nullptr, "vpy", X265_LOG_INFO, "Video colorspace: YUV400 (Y8)\n");
        }
    }
    if (!supportedFormat)
    {
        char pixelType[32]{};
        general_log(nullptr, "vpy", X265_LOG_ERROR, "not supported pixel type: %s\n",
                    vsapi->getVideoFormatName(&format, pixelType) ? pixelType : "unknown");
        vpyFailed = true;
        return;
    }
    if (cancelled())
    {
        vpyFailed = true;
        return;
    }
    general_log(nullptr, "vpy", X265_LOG_INFO, "Video depth: %d\n", info.depth);
    general_log(nullptr, "vpy", X265_LOG_INFO, "Video resolution: %dx%d\n", info.width, info.height);
    general_log(nullptr, "vpy", X265_LOG_INFO, "Video framerate: %d/%d\n", info.fpsNum, info.fpsDenom);
    general_log(nullptr, "vpy", X265_LOG_INFO, "Video framecount: %d\n", info.frameCount);
    // Include the synchronous first frame in the prefetch window.
    const int capacity = (std::min)(parallelRequests, totalFrames - nextFrame - 1) + 1;
    if (size_t(capacity) <= PTRDIFF_MAX / sizeof(FrameSlot))
        reorderFrames = new (std::nothrow) FrameSlot[capacity]{};
    if (!reorderFrames)
    {
        general_log(nullptr, "vpy", X265_LOG_ERROR, "VapourSynth frame queue allocation failed\n");
        vpyFailed = true;
        return;
    }
    reorderCapacity = capacity;
    reorderFrames[nextFrame % reorderCapacity] = {frame0, true};
    frame0 = nullptr;
    nextRequest = nextFrame + 1;
    _info = info;
}

VPYInput::~VPYInput()
{
    {
        std::unique_lock<std::mutex> lock(frameMutex);
        stopped = true;
        frameChanged.notify_all();
        frameChanged.wait(lock, [this] { return requestsInFlight == 0; });
    }
    for (int i = 0; i < reorderCapacity; ++i)
        if (reorderFrames[i].frame)
            vsapi->freeFrame(reorderFrames[i].frame);
    delete[] reorderFrames;
    X265_FREE(frame_buffer);

    if(frame0 && vsapi)
    {
        vsapi->freeFrame(frame0);
        frame0 = nullptr;
    }

    if(node && vsapi)
    {
        vsapi->freeNode(node);
        node = nullptr;
    }

    if (script)
        vssapi->freeScript(script);
    script = nullptr;

    if(vss_library)
        vs_close();
}

void VPYInput::startReader()
{
    if (vpyFailed || cancelled())
        return;

    general_log(nullptr, "vpy", X265_LOG_INFO, "using %d parallel requests\n", parallelRequests);
    for (int i = 0; i < parallelRequests && requestNextFrame(); ++i)
    {}
}

void VPYInput::stopReader()
{
    std::lock_guard<std::mutex> lock(frameMutex);
    stopped = true;
    frameChanged.notify_all();
}

void VPYInput::release()
{
    delete this;
}

bool VPYInput::readPicture(x265_picture& pic)
{
    auto addPlaneBytes = [](size_t& total, int height, ptrdiff_t stride, size_t& planeBytes) -> bool
    {
        if (height <= 0 || stride <= 0 || stride > INT_MAX)
            return false;
        planeBytes = (size_t)height * (size_t)stride;
        if (planeBytes / (size_t)stride != (size_t)height || total > SIZE_MAX - planeBytes)
            return false;
        total += planeBytes;
        return true;
    };

    const VSFrame* currentFrame = nullptr;

    if (vpyFailed || cancelled() || isEof())
        return false;

    {
        std::unique_lock<std::mutex> lock(frameMutex);
        FrameSlot& slot = reorderFrames[nextFrame % reorderCapacity];
        frameChanged.wait(lock, [this, &slot] { return stopped || cancelled() || slot.ready; });
        if (stopped || cancelled())
            return false;
        currentFrame = slot.frame;
        slot = {};
    }

    if(!currentFrame)
    {
        vpyFailed = true;
        stopReader();
        return false;
    }

    pic.width = _info.width;
    pic.height = _info.height;
    pic.colorSpace = _info.csp;
    pic.bitDepth = _info.depth;

    const int planeCount = x265_cli_csps[_info.csp].planes;
    int planeHeights[3] = { 0 };
    size_t planeBytes[3] = { 0 };

    size_t requiredFrameSize = 0;
    for (int i = 0; i < planeCount; i++)
    {
        planeHeights[i] = vsapi->getFrameHeight(currentFrame, i);
        const ptrdiff_t stride = vsapi->getStride(currentFrame, i);
        if (!addPlaneBytes(requiredFrameSize, planeHeights[i], stride, planeBytes[i]))
        {
            general_log(nullptr, "vpy", X265_LOG_ERROR, "Invalid VapourSynth frame geometry at frame %d plane %d\n", nextFrame, i);
            vpyFailed = true;
            stopReader();
            vsapi->freeFrame(currentFrame);
            return false;
        }
        pic.stride[i] = (int)stride;
    }

    if (!requiredFrameSize)
    {
        general_log(nullptr, "vpy", X265_LOG_ERROR, "Invalid VapourSynth frame size at frame %d\n", nextFrame);
        vpyFailed = true;
        stopReader();
        vsapi->freeFrame(currentFrame);
        return false;
    }

    if (requiredFrameSize > frame_size || frame_buffer == nullptr)
    {
        uint8_t* newFrameBuffer = reinterpret_cast<uint8_t*>(x265_malloc(requiredFrameSize));
        if (!newFrameBuffer)
        {
            general_log(nullptr, "vpy", X265_LOG_ERROR, "VapourSynth input buffer allocation failed at frame %d\n", nextFrame);
            vpyFailed = true;
            stopReader();
            vsapi->freeFrame(currentFrame);
            return false;
        }
        X265_FREE(frame_buffer);
        frame_buffer = newFrameBuffer;
        frame_size = requiredFrameSize;
    }

    pic.framesize = requiredFrameSize;

    uint8_t* ptr = frame_buffer;
    for (int i = 0; i < planeCount; i++)
    {
        pic.planes[i] = ptr;
        if (ptr > frame_buffer + frame_size || planeBytes[i] > (size_t)(frame_buffer + frame_size - ptr))
        {
            general_log(nullptr, "vpy", X265_LOG_ERROR, "Invalid VapourSynth plane copy geometry at frame %d plane %d\n", nextFrame, i);
            vpyFailed = true;
            stopReader();
            vsapi->freeFrame(currentFrame);
            return false;
        }

        std::memcpy(pic.planes[i], const_cast<unsigned char*>(vsapi->getReadPtr(currentFrame, i)), planeBytes[i]);
        ptr += planeBytes[i];
    }

    vsapi->freeFrame(currentFrame);

    {
        std::lock_guard<std::mutex> lock(frameMutex);
        ++nextFrame;
    }
    requestNextFrame();

    return true;
}
