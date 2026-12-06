/****************************************************************************
 * Copyright (C) 2026 x265 project
 *
 * This program is free software; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation; either version 2 of the License, or
 * (at your option) any later version.
 *****************************************************************************/

#include "vpy.h"

#include <array>
#include <chrono>
#include <climits>
#include <cstdio>
#include <cstdlib>
#include <future>
#include <string>

using namespace X265_NS;
using namespace std::chrono_literals;

volatile int numErrorsDuringEncoding;

struct VSFrame
{
    static constexpr int size = 64;
    std::array<uint8_t, size * size> pixels{};
    ptrdiff_t stride = size;
    mutable int freeCount = 0;
};

struct VSNode
{
    struct Request
    {
        VSFrameDoneCallback callback = nullptr;
        void* input = nullptr;
    };

    std::mutex mutex;
    std::array<Request, 4> requests{};
    std::array<int, 4> requestCounts{};
    const VSFrame* immediateFrames = nullptr;
    int freeCount = 0;
};

namespace {

std::atomic<bool> interrupted{false};

void check(bool condition, const char* message)
{
    if (!condition)
    {
        std::fprintf(stderr, "VPY regression: %s\n", message);
        std::exit(EXIT_FAILURE);
    }
}

template<typename T>
T await(std::future<T>& result)
{
    check(result.wait_for(5s) == std::future_status::ready, "operation timed out");
    return result.get();
}

template<typename Task>
auto start(Task task)
{
    std::promise<void> entered;
    auto ready = entered.get_future();
    auto result = std::async(std::launch::async, [task, entered = std::move(entered)]() mutable {
        entered.set_value();
        return task();
    });
    await(ready);
    return result;
}

void VS_CC getFrameAsync(int n, VSNode* node, VSFrameDoneCallback callback, void* input) noexcept
{
    check(n >= 0 && n < (int)node->requests.size(), "async request outside the clip");
    const size_t index = size_t(n);
    {
        std::lock_guard<std::mutex> lock(node->mutex);
        check(++node->requestCounts[index] == 1, "frame requested twice");
        if (!node->immediateFrames)
        {
            node->requests[index] = {callback, input};
            return;
        }
    }
    callback(input, &node->immediateFrames[index], n, node, nullptr);
}

void VS_CC freeFrame(const VSFrame* frame) noexcept { ++frame->freeCount; }
void VS_CC freeNode(VSNode* node) noexcept { ++node->freeCount; }
int VS_CC frameDimension(const VSFrame*, int) noexcept { return VSFrame::size; }
ptrdiff_t VS_CC frameStride(const VSFrame* frame, int) noexcept { return frame->stride; }
const uint8_t* VS_CC readPtr(const VSFrame* frame, int) noexcept { return frame->pixels.data(); }

InputFileInfo makeInfo()
{
    InputFileInfo info{};
    info.filename = "[./__x265_vpytest_missing_library__/vsscript]://unused.vpy";
    info.width = info.height = VSFrame::size;
    info.depth = 8;
    info.csp = X265_CSP_I400;
    return info;
}

class MockInput : public VPYInput
{
public:
    MockInput(InputFileInfo& info, const VSAPI& api, VSNode& testNode, VSFrame& first)
        : VPYInput(info)
    {
        check(isFail() && !vss_library, "missing VapourSynth library did not report failure");
        vpyFailed = false;
        _info = info;
        vsapi = &api;
        node = &testNode;
        nextRequest = 1;
        totalFrames = (int)testNode.requests.size();
        parallelRequests = 2;
        reorderCapacity = parallelRequests + 1;
        reorderFrames = new FrameSlot[reorderCapacity]{};
        reorderFrames[0] = {&first, true};
    }
};

struct Clip
{
    VSAPI api{};
    VSNode node{};
    std::array<VSFrame, 4> frames{};
    MockInput* input;

    Clip(bool (*isCancelled)() = nullptr)
    {
        api.getFrameAsync = getFrameAsync;
        api.freeFrame = freeFrame;
        api.freeNode = freeNode;
        api.getFrameHeight = frameDimension;
        api.getStride = frameStride;
        api.getReadPtr = readPtr;
        for (size_t i = 0; i < frames.size(); ++i)
            frames[i].pixels.fill(uint8_t(i + 10));
        auto info = makeInfo();
        info.isCancelled = isCancelled;
        input = new MockInput(info, api, node, frames[0]);
    }

    void startReader()
    {
        auto started = start([this] { input->startReader(); });
        await(started);
        check(node.requestCounts == std::array<int, 4>{0, 1, 1, 0}, "incorrect initial prefetch");
    }

    // Let each test control callback completion order.
    void deliver(size_t n, bool error = false)
    {
        VSNode::Request request;
        {
            std::lock_guard<std::mutex> lock(node.mutex);
            request = node.requests[n];
            node.requests[n] = {};
        }
        check(request.callback != nullptr, "completion without an async request");
        request.callback(request.input, error ? nullptr : &frames[n], (int)n, &node,
                         error ? "test frame error" : nullptr);
    }

    auto read(x265_picture& pic)
    {
        return start([this, &pic] { return input->readPicture(pic); });
    }

    auto release()
    {
        return start([this] { input->release(); });
    }
};

bool matches(const x265_picture& pic, int frame)
{
    if (pic.width != VSFrame::size || pic.height != VSFrame::size ||
        pic.stride[0] != VSFrame::size || pic.framesize != VSFrame::size * VSFrame::size ||
        pic.colorSpace != X265_CSP_I400 || pic.bitDepth != 8 || !pic.planes[0])
        return false;
    const auto* pixels = static_cast<const uint8_t*>(pic.planes[0]);
    return pixels[0] == frame + 10 && pixels[pic.framesize - 1] == frame + 10;
}

#if PTRDIFF_MAX > INT_MAX
void checkOversizedStride()
{
    Clip clip;
    clip.frames[0].stride = (ptrdiff_t(INT_MAX) + 1) * 2 + VSFrame::size;
    x265_picture pic{};
    check(!clip.input->readPicture(pic) && clip.input->isFail(), "frame stride narrowed before validation");
    auto released = clip.release();
    await(released);
    check(clip.frames[0].freeCount == 1, "invalid frame was not released once");
}
#endif

void checkReleaseBeforeStart()
{
    Clip clip;
    auto released = clip.release();
    await(released);
    check(clip.node.requestCounts == std::array<int, 4>{}, "release before start dispatched requests");
    check(clip.node.freeCount == 1 && clip.frames[0].freeCount == 1,
          "release before start did not clean up the node and cached frame");
    for (size_t n = 1; n < clip.frames.size(); ++n)
        check(clip.frames[n].freeCount == 0, "release before start freed an unrequested frame");
}

void checkCancellationBeforePrefetch()
{
    Clip clip([] { return interrupted.load(); });
    interrupted.store(true);
    clip.input->startReader();
    x265_picture pic{};
    check(!clip.input->readPicture(pic), "cancelled input yielded a cached frame");
    auto released = clip.release();
    await(released);
    check(clip.node.requestCounts == std::array<int, 4>{}, "cancelled input issued requests");
    check(clip.node.freeCount == 1 && clip.frames[0].freeCount == 1,
          "cancelled input did not release its node and cached frame");
    interrupted.store(false);
}

void checkImmediateCallback()
{
    Clip clip;
    clip.node.immediateFrames = clip.frames.data();
    clip.startReader();
    x265_picture pic{};
    for (size_t n = 0; n < clip.frames.size(); ++n)
    {
        auto result = clip.read(pic);
        check(await(result) && matches(pic, (int)n), "immediate callback did not deliver the expected frame");
    }
    check(clip.input->isEof() && !clip.input->isFail(), "immediate callbacks did not reach clean EOF");
    auto released = clip.release();
    await(released);
    check(clip.node.freeCount == 1, "immediate callbacks did not release the node once");
    for (const auto& frame : clip.frames)
        check(frame.freeCount == 1, "immediate callback frame was not released once");
}

void checkReadOrder()
{
    Clip clip;
    clip.startReader();
    clip.startReader();
    x265_picture pic{};
    clip.deliver(2);
    auto first = clip.read(pic);
    check(await(first) && matches(pic, 0), "cached first frame was not returned");
    auto second = clip.read(pic);
    check(second.wait_for(30ms) == std::future_status::timeout, "later frame overtook frame 1");
    clip.deliver(1);
    check(await(second) && matches(pic, 1), "frame 1 was not returned after completion");
    auto third = clip.read(pic);
    check(await(third) && matches(pic, 2), "buffered frame 2 was not returned");
    clip.deliver(3);
    auto last = clip.read(pic);
    check(await(last) && matches(pic, 3) && clip.input->isEof(), "final frame or EOF is wrong");
    auto eof = clip.read(pic);
    check(!await(eof) && !clip.input->isFail(), "EOF should not be an input error");
    auto released = clip.release();
    await(released);
    check(clip.node.freeCount == 1, "node was not released once");
    for (const auto& frame : clip.frames)
        check(frame.freeCount == 1, "read frame was not released once");
}

void checkAsyncError()
{
    Clip clip;
    clip.startReader();
    x265_picture pic{};
    auto first = clip.read(pic);
    check(await(first) && matches(pic, 0), "cached frame is missing before error");
    auto pending = clip.read(pic);
    clip.deliver(1, true);
    check(!await(pending) && clip.input->isFail(), "frame error did not reach reader");
    clip.deliver(2);
    clip.deliver(3);
    auto released = clip.release();
    await(released);
    check(clip.node.freeCount == 1 && clip.frames[0].freeCount == 1 &&
          clip.frames[1].freeCount == 0 && clip.frames[2].freeCount == 1 &&
          clip.frames[3].freeCount == 1, "cleanup after a failed frame is wrong");
}

void checkStopAndDrain()
{
    Clip clip;
    clip.startReader();
    x265_picture pic{};
    auto first = clip.read(pic);
    check(await(first) && matches(pic, 0), "cached frame is missing before stop");
    auto pending = clip.read(pic);
    check(pending.wait_for(30ms) == std::future_status::timeout, "read did not wait for a frame");
    clip.input->stopReader();
    check(!await(pending) && !clip.input->isFail(), "stop did not wake reader cleanly");

    auto released = clip.release();
    for (size_t n = 1; n < clip.frames.size(); ++n)
    {
        check(released.wait_for(30ms) == std::future_status::timeout,
              "release returned while a request was outstanding");
        clip.deliver(n);
    }
    await(released);
    check(clip.node.freeCount == 1, "node was not released after drain");
    for (const auto& frame : clip.frames)
        check(frame.freeCount == 1, "frame was not released after drain");
}

} // namespace

int main()
{
    auto missing = makeInfo();
    auto* input = new VPYInput(missing);
    check(input->isFail(), "missing library did not report failure");
    input->release();
    const std::string longLibrary = "[" + std::string(BUFFER_SIZE, 'x') + "]://unused.vpy";
    missing.filename = longLibrary.c_str();
    VPYInput longPath(missing);
    check(longPath.isFail(), "overlong VapourSynth library path was accepted");
    checkReleaseBeforeStart();
    checkCancellationBeforePrefetch();
    checkImmediateCallback();
    checkReadOrder();
    checkAsyncError();
    checkStopAndDrain();
#if PTRDIFF_MAX > INT_MAX
    checkOversizedStride();
#endif
    std::puts("VapourSynth input checks passed");
    return EXIT_SUCCESS;
}
