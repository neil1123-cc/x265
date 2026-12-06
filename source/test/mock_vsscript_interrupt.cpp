#include <vapoursynth/VSScript4.h>
#include <array>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <thread>

#if _WIN32
#include <windows.h>
#else
#include <time.h>
#include <unistd.h>
#endif

struct VSFrame { std::array<uint8_t, 64 * 64> y{}; std::array<uint8_t, 32 * 32> uv{}; };
struct VSNode {};
struct VSCore {};
struct VSMap {};
struct VSScript {};

namespace {
VSVideoInfo video{{cfYUV, stInteger, 8, 1, 1, 1, 3}, 24, 1, 64, 64, 120};
VSFrame frame;
VSNode node;
VSCore core;
VSMap props;
VSScript script;

void VS_CC coreInfo(VSCore*, VSCoreInfo* info) noexcept { *info = {"test", 60, VS_MAKE_VERSION(4, 0), 1, 0, 0}; }
int VS_CC nodeType(VSNode*) noexcept { return mtVideo; }
const VSVideoInfo* VS_CC videoInfo(VSNode*) noexcept { return &video; }
int VS_CC propCount(const VSMap*, const char*) noexcept { return 0; }
int VS_CC frameDimension(const VSFrame*, int plane) noexcept { return plane ? 32 : 64; }
ptrdiff_t VS_CC frameStride(const VSFrame*, int plane) noexcept { return plane ? 32 : 64; }
const uint8_t* VS_CC readPtr(const VSFrame*, int plane) noexcept { return plane ? frame.uv.data() : frame.y.data(); }

void waitGate()
{
#if _WIN32
    wchar_t gate[4096]{};
    GetEnvironmentVariableW(L"X265_INTERRUPT_GATE", gate, 4096);
    while (GetFileAttributesW(gate) == INVALID_FILE_ATTRIBUTES)
#else
    const char* gate = std::getenv("X265_INTERRUPT_GATE");
    while (!gate || access(gate, F_OK) != 0)
#endif
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
}

void stage(const char* name)
{
    const char* selected = std::getenv("X265_INTERRUPT_STAGE");
    if (!selected || !*selected)
        return;
    std::fprintf(stderr, "MOCK VS STAGE %s\n", name);
    std::fflush(stderr);
    if (!std::strcmp(selected, name))
        waitGate();
}

const VSFrame* VS_CC getFrame(int, VSNode*, char*, int) noexcept { stage("frame"); return &frame; }
const VSMap* VS_CC getProps(const VSFrame*) noexcept { stage("props"); return &props; }
void VS_CC freeFrame(const VSFrame*) noexcept { stage("freeFrame"); }
void VS_CC freeNode(VSNode*) noexcept { stage("freeNode"); }

std::thread completionThread;

void VS_CC getFrameAsync(int n, VSNode*, VSFrameDoneCallback callback, void* data) noexcept
{
    stage("async");
    if (n != 2)
    {
        callback(data, &frame, n, &node, nullptr);
        return;
    }
#if !_WIN32
    // A plugin that forks without exec can keep the worker's frame pipe open.
    const char* hold = std::getenv("X265_INTERRUPT_HOLDER_GATE");
    if (hold)
    {
        pid_t holder = fork();
        if (holder < 0)
            _exit(18);
        if (!holder)
        {
            const timespec delay{0, 10000000};
            for (int i = 0; i < 500 && access(hold, F_OK) != 0; ++i)
                nanosleep(&delay, nullptr);
            _exit(0);
        }
        std::fprintf(stderr, "MOCK VS PIPE HOLDER %ld\n", (long)holder);
        std::fflush(stderr);
        waitGate();
        _exit(17);
    }
#endif
    completionThread = std::thread([=] {
        waitGate();
        callback(data, &frame, n, &node, nullptr);
        std::fputs("MOCK VS COMPLETED\n", stderr);
        std::fflush(stderr);
    });
    std::fputs("MOCK VS WAITING\n", stderr);
    std::fflush(stderr);
}

VSScript* VS_CC createScript(VSCore*) noexcept { return &script; }
void VS_CC freeScript(VSScript*) noexcept
{
    if (completionThread.joinable())
        completionThread.join();
    stage("freeScript");
}
int VS_CC evaluateFile(VSScript*, const char*) noexcept { stage("evaluate"); return 0; }
void VS_CC evalSetWorkingDir(VSScript*, int) noexcept {}
const char* VS_CC getError(VSScript*) noexcept { return "mock vsscript error"; }
VSNode* VS_CC getOutputNode(VSScript*, int) noexcept { stage("output"); return &node; }
VSCore* VS_CC getCore(VSScript*) noexcept { return &core; }
const VSAPI* VS_CC getVSAPI(int version) noexcept
{
    stage("api");
    if (version != VS_MAKE_VERSION(4, 0))
        return nullptr;
    static VSAPI api{};
    api.freeFrame = freeFrame;
    api.freeNode = freeNode;
    api.getCoreInfo = coreInfo;
    api.getNodeType = nodeType;
    api.getVideoInfo = videoInfo;
    api.getFrame = getFrame;
    api.getFrameAsync = getFrameAsync;
    api.getFramePropertiesRO = getProps;
    api.mapNumElements = propCount;
    api.getFrameHeight = frameDimension;
    api.getStride = frameStride;
    api.getReadPtr = readPtr;
    return &api;
}
}

const VSSCRIPTAPI* VS_CC getVSScriptAPI(int version) noexcept
{
#if _WIN32
    const auto pid = GetCurrentProcessId();
#else
    const auto pid = getpid();
#endif
    std::fprintf(stderr, "MOCK VS WORKER %lu\n", (unsigned long)pid);
    std::fflush(stderr);
    stage("init");
    if (version != VS_MAKE_VERSION(4, 1))
        return nullptr;
    frame.y.fill(64);
    frame.uv.fill(128);
    static VSSCRIPTAPI api{};
    api.getVSAPI = getVSAPI;
    api.createScript = createScript;
    api.getCore = getCore;
    api.evaluateFile = evaluateFile;
    api.getError = getError;
    api.getOutputNode = getOutputNode;
    api.freeScript = freeScript;
    api.evalSetWorkingDir = evalSetWorkingDir;
    return &api;
}
