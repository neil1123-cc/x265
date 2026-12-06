#include "vpyprocess.h"
#include "vpy.h"

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <climits>
#include <cstdlib>
#include <cstring>
#include <cwchar>
#include <iterator>
#include <memory>
#include <new>
#include <thread>

#if _WIN32
#include <fcntl.h>
#include <io.h>
#else
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <spawn.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>
extern char** environ;
#endif

using namespace X265_NS;

namespace {

constexpr const char workerOption[] = "--internal-vpy-source";
constexpr uint32_t workerMagic = 0x31595056;
constexpr unsigned char workerDone = 1;

#if !_WIN32 || _WIN32_WINNT >= 0x0600

// The pipe carries only tightly packed integer planes and this private header.
struct VideoHeader
{
    uint32_t magic;
    int32_t width, height, csp, depth, fpsNum, fpsDenom, sarWidth, sarHeight, frameCount;
};

struct FrameLayout
{
    int planes = 0;
    int rowBytes[3]{};
    int height[3]{};
    size_t size = 0;

    bool set(const VideoHeader& video)
    {
        if (video.width <= 0 || video.width > MAX_FRAME_WIDTH ||
            video.height <= 0 || video.height > MAX_FRAME_HEIGHT ||
            video.csp < X265_CSP_I400 || video.csp > X265_CSP_I444 ||
            video.depth < 8 || video.depth > 16)
            return false;
        const auto& csp = x265_cli_csps[video.csp];
        planes = csp.planes;
        for (int i = 0; i < planes; ++i)
        {
            rowBytes[i] = (video.width >> csp.width[i]) * (video.depth > 8 ? 2 : 1);
            height[i] = video.height >> csp.height[i];
            if (!rowBytes[i] || !height[i])
                return false;
            size += (size_t)rowBytes[i] * height[i];
        }
        return true;
    }

    bool write(FILE* pipe, const x265_picture& pic) const
    {
        for (int i = 0; i < planes; ++i)
        {
            const auto* row = static_cast<const uint8_t*>(pic.planes[i]);
            if (!row || pic.stride[i] < rowBytes[i])
                return false;
            if (pic.stride[i] == rowBytes[i])
            {
                if (std::fwrite(row, rowBytes[i], height[i], pipe) != (size_t)height[i])
                    return false;
            }
            else
            {
                for (int y = 0; y < height[i]; ++y)
                    if (std::fwrite(row + (size_t)y * pic.stride[i], 1, rowBytes[i], pipe) != (size_t)rowBytes[i])
                        return false;
            }
        }
        return true;
    }
};

int framesRequested(const VideoHeader& video, int seek, int frames)
{
    const int available = video.frameCount - seek;
    return frames ? X265_MIN(frames, available) : available;
}

#if _WIN32

// Quote a UTF-16 argument for CommandLineToArgvW, including trailing backslashes.
bool appendQuoted(wchar_t*& cursor, const wchar_t* end, const wchar_t* argument)
{
    auto append = [&](size_t count, wchar_t value) {
        if (count >= size_t(end - cursor))
            return false;
        cursor = std::fill_n(cursor, count, value);
        return true;
    };
    if (!append(1, L'"'))
        return false;
    size_t slashes = 0;
    for (; *argument; ++argument)
    {
        const wchar_t ch = *argument;
        if (ch == L'\\')
        {
            ++slashes;
            continue;
        }
        if (!append(ch == L'"' ? 2 * slashes + 1 : slashes, L'\\') || !append(1, ch))
            return false;
        slashes = 0;
    }
    return append(2 * slashes, L'\\') && append(1, L'"');
}

class WorkerProcess
{
    HANDLE process = nullptr;
    HANDLE job = nullptr;
    HANDLE pipe = nullptr;

public:
    ~WorkerProcess()
    {
        if (job)
            CloseHandle(job);
        if (process)
        {
            if (WaitForSingleObject(process, 0) == WAIT_TIMEOUT)
                TerminateProcess(process, 4);
            WaitForSingleObject(process, 1000);
            CloseHandle(process);
        }
        if (pipe)
            CloseHandle(pipe);
    }

    bool start(const InputFileInfo& info)
    {
        constexpr int commandCapacity = 32767;
        wchar_t exe[commandCapacity];
        DWORD length = GetModuleFileNameW(nullptr, exe, (DWORD)std::size(exe));
        if (!length || length == std::size(exe))
            return false;
        int filenameSize = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, info.filename, -1, nullptr, 0);
        if (!filenameSize || filenameSize >= commandCapacity)
            return false;
        std::unique_ptr<wchar_t[]> filename(new (std::nothrow) wchar_t[filenameSize]);
        std::unique_ptr<wchar_t[]> command(new (std::nothrow) wchar_t[commandCapacity]);
        if (!filename || !command ||
            !MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, info.filename, -1, filename.get(), filenameSize))
            return false;
        wchar_t* cursor = command.get();
        const wchar_t* end = cursor + commandCapacity;
        if (!appendQuoted(cursor, end, exe))
            return false;
        int written = std::swprintf(cursor, end - cursor, L" --internal-vpy-source %d %d ",
                                    info.skipFrames, info.encodeToFrame);
        if (written < 0 || written >= end - cursor)
            return false;
        cursor += written;
        if (!appendQuoted(cursor, end, filename.get()))
            return false;

        HANDLE self = GetCurrentProcess();
        HANDLE parent = nullptr, writer = nullptr, childIn = nullptr, childLog = nullptr;
        auto duplicate = [&](DWORD standard, DWORD access, HANDLE& target)
        {
            HANDLE source = GetStdHandle(standard);
            if (source && source != INVALID_HANDLE_VALUE &&
                DuplicateHandle(self, source, self, &target, 0, TRUE, DUPLICATE_SAME_ACCESS))
                return true;
            SECURITY_ATTRIBUTES inherit = { sizeof(inherit), nullptr, TRUE };
            target = CreateFileW(L"NUL", access, FILE_SHARE_READ | FILE_SHARE_WRITE, &inherit,
                                 OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
            if (target == INVALID_HANDLE_VALUE)
                target = nullptr;
            return target != nullptr;
        };
        SECURITY_ATTRIBUTES inherit = { sizeof(inherit), nullptr, TRUE };
        STARTUPINFOEXW startup{};
        startup.StartupInfo.cb = sizeof(startup);
        startup.StartupInfo.dwFlags = STARTF_USESTDHANDLES;
        PROCESS_INFORMATION child{};
        size_t attributeBytes = 0;
        InitializeProcThreadAttributeList(nullptr, 1, 0, &attributeBytes);
        std::unique_ptr<unsigned char[]> attributes(new (std::nothrow) unsigned char[attributeBytes]);
        if (!attributeBytes || !attributes)
            return false;
        startup.lpAttributeList = reinterpret_cast<LPPROC_THREAD_ATTRIBUTE_LIST>(attributes.get());
        if (!InitializeProcThreadAttributeList(startup.lpAttributeList, 1, 0, &attributeBytes))
            return false;

        bool launched = false;
        if (CreatePipe(&pipe, &writer, &inherit, 1 << 20) &&
            SetHandleInformation(pipe, HANDLE_FLAG_INHERIT, 0) &&
            DuplicateHandle(self, self, self, &parent, SYNCHRONIZE | PROCESS_QUERY_INFORMATION, TRUE, 0) &&
            duplicate(STD_INPUT_HANDLE, GENERIC_READ, childIn) &&
            duplicate(STD_ERROR_HANDLE, GENERIC_WRITE, childLog))
        {
            HANDLE handles[] = { parent, writer, childIn, childLog };
            startup.StartupInfo.hStdInput = childIn;
            startup.StartupInfo.hStdOutput = childLog;
            startup.StartupInfo.hStdError = childLog;
            written = std::swprintf(cursor, end - cursor, L" %llu %llu",
                                    (unsigned long long)reinterpret_cast<uintptr_t>(writer),
                                    (unsigned long long)reinterpret_cast<uintptr_t>(parent));
            DWORD consoleMode;
            // Console handles are only usable by a worker attached to the same console.
            DWORD consoleFlags = GetConsoleMode(childLog, &consoleMode) || GetConsoleMode(childIn, &consoleMode)
                ? CREATE_NEW_PROCESS_GROUP : CREATE_NO_WINDOW;
            launched = written > 0 && written < end - cursor &&
                       UpdateProcThreadAttribute(startup.lpAttributeList, 0, PROC_THREAD_ATTRIBUTE_HANDLE_LIST,
                                                 handles, sizeof(handles), nullptr, nullptr) &&
                       CreateProcessW(exe, command.get(), nullptr, nullptr, TRUE,
                                      EXTENDED_STARTUPINFO_PRESENT | consoleFlags,
                                      nullptr, nullptr, &startup.StartupInfo, &child);
        }
        DeleteProcThreadAttributeList(startup.lpAttributeList);
        for (HANDLE handle : { parent, writer, childIn, childLog })
            if (handle)
                CloseHandle(handle);
        if (!launched)
            return false;

        process = child.hProcess;
        CloseHandle(child.hThread);
        job = CreateJobObjectW(nullptr, nullptr);
        if (job)
        {
            JOBOBJECT_EXTENDED_LIMIT_INFORMATION limits{};
            limits.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
            if (!SetInformationJobObject(job, JobObjectExtendedLimitInformation, &limits, sizeof(limits)) ||
                !AssignProcessToJobObject(job, process))
            {
                // The worker still watches the parent handle if a host job prevents nesting.
                CloseHandle(job);
                job = nullptr;
            }
        }
        return true;
    }

    size_t read(void* data, size_t size)
    {
        DWORD bytes = 0;
        if (!PeekNamedPipe(pipe, nullptr, 0, nullptr, &bytes, nullptr))
            return 0;
        if (!bytes)
        {
            DWORD waited = WaitForSingleObject(process, 1);
            if (waited == WAIT_TIMEOUT)
                return SIZE_MAX;
            if (waited != WAIT_OBJECT_0 || !PeekNamedPipe(pipe, nullptr, 0, nullptr, &bytes, nullptr) || !bytes)
                return 0;
        }
        return ReadFile(pipe, data, (DWORD)X265_MIN(size, (size_t)bytes), &bytes, nullptr) ? bytes : 0;
    }

    int exitStatus()
    {
        DWORD status = 0;
        DWORD waited = WaitForSingleObject(process, 20);
        if (waited == WAIT_TIMEOUT)
            return -1;
        return waited == WAIT_OBJECT_0 && GetExitCodeProcess(process, &status) && !status ? 0 : 1;
    }
};

HANDLE argumentHandle(const char* value)
{
    errno = 0;
    char* end = nullptr;
    unsigned long long number = std::strtoull(value, &end, 10);
    return errno || end == value || *end || !number || number >= UINTPTR_MAX
        ? nullptr : reinterpret_cast<HANDLE>((uintptr_t)number);
}

DWORD WINAPI watchParent(void* data)
{
    HANDLE parent = static_cast<HANDLE>(data);
    if (WaitForSingleObject(parent, INFINITE) == WAIT_OBJECT_0)
        TerminateProcess(GetCurrentProcess(), 4);
    CloseHandle(parent);
    return 0;
}

FILE* workerPipe(int argc, char** argv)
{
    if (argc != 7)
        return nullptr;
    HANDLE writer = argumentHandle(argv[5]);
    HANDLE parent = argumentHandle(argv[6]);
    DWORD parentId = GetProcessId(parent);
    if (!parentId || parentId == GetCurrentProcessId() ||
        WaitForSingleObject(parent, 0) != WAIT_TIMEOUT || GetFileType(writer) != FILE_TYPE_PIPE ||
        !SetHandleInformation(parent, HANDLE_FLAG_INHERIT, 0) ||
        !SetHandleInformation(writer, HANDLE_FLAG_INHERIT, 0))
        return nullptr;
    int fd = _open_osfhandle(reinterpret_cast<intptr_t>(writer), _O_BINARY | _O_WRONLY);
    if (fd < 0)
    {
        CloseHandle(writer);
        CloseHandle(parent);
        return nullptr;
    }
    FILE* file = _fdopen(fd, "wb");
    if (!file)
        _close(fd);
    else
    {
        HANDLE watcher = CreateThread(nullptr, 0, watchParent, parent, 0, nullptr);
        if (watcher)
        {
            CloseHandle(watcher);
            return file;
        }
        std::fclose(file);
    }
    CloseHandle(parent);
    return nullptr;
}

#else

const char* executable = nullptr;
constexpr int lifeFd = 3;

bool workerFds(int fds[2])
{
    if (pipe(fds))
        return false;
    for (int i = 0; i < 2; ++i)
    {
        int privateFd = fcntl(fds[i], F_DUPFD_CLOEXEC, lifeFd + 1);
        if (privateFd < 0)
        {
            close(fds[0]);
            close(fds[1]);
            return false;
        }
        close(fds[i]);
        fds[i] = privateFd;
    }
    return true;
}

class WorkerProcess
{
    pid_t pid = -1;
    int output = -1;
    int life = -1;
    int result = -1;

    int probeExit()
    {
        if (result >= 0)
            return result;
        int status = 0;
        pid_t waited = waitpid(pid, &status, WNOHANG);
        if (!waited || (waited < 0 && errno == EINTR))
            return -1;
        pid = -1;
        result = waited > 0 && WIFEXITED(status) && WEXITSTATUS(status) == 0 ? 0 : 1;
        return result;
    }

public:
    ~WorkerProcess()
    {
        if (pid > 0)
        {
            pid_t waited;
            do
                waited = waitpid(pid, nullptr, WNOHANG);
            while (waited < 0 && errno == EINTR);
            if (!waited)
            {
                kill(pid, SIGKILL);
                for (int attempt = 0; attempt < 50 && !waited; ++attempt)
                {
                    std::this_thread::sleep_for(std::chrono::milliseconds(20));
                    do
                        waited = waitpid(pid, nullptr, WNOHANG);
                    while (waited < 0 && errno == EINTR);
                }
            }
            // A worker stuck in uninterruptible kernel I/O must not delay CLI cleanup.
            if (!waited)
            {
                pthread_t cleanup;
                auto reap = [](void* data) -> void* {
                    pid_t child = (pid_t)reinterpret_cast<intptr_t>(data);
                    while (waitpid(child, nullptr, 0) < 0 && errno == EINTR)
                    {}
                    return nullptr;
                };
                if (!pthread_create(&cleanup, nullptr, reap, reinterpret_cast<void*>((intptr_t)pid)))
                    pthread_detach(cleanup);
            }
        }
        if (life >= 0)
            close(life);
        if (output >= 0)
            close(output);
    }

    bool start(const InputFileInfo& info)
    {
        char skip[32], count[32];
        std::snprintf(skip, sizeof(skip), "%d", info.skipFrames);
        std::snprintf(count, sizeof(count), "%d", info.encodeToFrame);
        int frames[2], parent[2];
        if (!executable || !workerFds(frames))
            return false;
        if (!workerFds(parent))
        {
            close(frames[0]);
            close(frames[1]);
            return false;
        }
        output = frames[0];
        life = parent[1];
        posix_spawn_file_actions_t actions;
        bool initialized = posix_spawn_file_actions_init(&actions) == 0;
        int error = EINVAL;
        char* argv[] = { const_cast<char*>(executable), const_cast<char*>(workerOption), skip,
                         count, const_cast<char*>(info.filename), nullptr };
        if (initialized &&
            !posix_spawn_file_actions_adddup2(&actions, frames[1], STDOUT_FILENO) &&
            !posix_spawn_file_actions_adddup2(&actions, parent[0], lifeFd))
            error = posix_spawnp(&pid, executable, &actions, nullptr, argv, environ);
        if (initialized)
            posix_spawn_file_actions_destroy(&actions);
        close(frames[1]);
        close(parent[0]);
        if (error)
            pid = -1;
        return !error;
    }

    size_t read(void* data, size_t size)
    {
        pollfd ready = { output, POLLIN, 0 };
        int available = poll(&ready, 1, result < 0 ? 20 : 0);
        if (available < 0 && errno == EINTR)
            return SIZE_MAX;
        if (!available)
        {
            if (probeExit() < 0)
                return SIZE_MAX;
            // A forked plugin child can hold the pipe open after the worker exits.
            // Read anything the worker wrote in its last timeslice before returning EOF.
            available = poll(&ready, 1, 0);
        }
        if (available <= 0)
            return 0;
        ssize_t bytes = ::read(output, data, X265_MIN(size, (size_t)INT_MAX));
        if (bytes < 0 && errno == EINTR)
            return SIZE_MAX;
        return bytes > 0 ? (size_t)bytes : 0;
    }

    int exitStatus()
    {
        int status = probeExit();
        if (status < 0)
            std::this_thread::sleep_for(std::chrono::milliseconds(20));
        return status;
    }
};

FILE* workerPipe(int argc, char**)
{
    struct stat status;
    if (argc != 5 || fstat(STDOUT_FILENO, &status) || !S_ISFIFO(status.st_mode) ||
        fstat(lifeFd, &status) || !S_ISFIFO(status.st_mode) || fcntl(lifeFd, F_SETFD, FD_CLOEXEC))
        return nullptr;
    int writer = fcntl(STDOUT_FILENO, F_DUPFD_CLOEXEC, lifeFd + 1);
    if (writer < 0)
        return nullptr;
    if (dup2(STDERR_FILENO, STDOUT_FILENO) < 0)
        close(STDOUT_FILENO);
    FILE* file = fdopen(writer, "wb");
    if (!file)
    {
        close(writer);
        return nullptr;
    }
    auto watchParent = [](void*) -> void* {
        char byte;
        while (read(lifeFd, &byte, 1) < 0 && errno == EINTR)
        {}
        kill(getpid(), SIGKILL);
        return nullptr;
    };
    pthread_t watcher;
    if (pthread_create(&watcher, nullptr, watchParent, nullptr))
    {
        std::fclose(file);
        return nullptr;
    }
    pthread_detach(watcher);
    return file;
}

#endif

class VPYProcessInput : public InputFile
{
    WorkerProcess worker;
    bool (*isCancelled)();
    std::atomic<bool> stopped{false};
    VideoHeader video{};
    FrameLayout layout;
    uint8_t* frame = nullptr;
    int remaining = 0;
    bool failed = true;

    bool cancelled() const { return stopped.load() || (isCancelled && isCancelled()); }

    bool receive(void* data, size_t size)
    {
        auto* bytes = static_cast<uint8_t*>(data);
        while (size && !cancelled())
        {
            size_t received = worker.read(bytes, size);
            if (received == SIZE_MAX)
                continue;
            if (!received)
                return false;
            bytes += received;
            size -= received;
        }
        return !size && !cancelled();
    }

    bool finish()
    {
        unsigned char done = 0;
        if (!receive(&done, sizeof(done)) || done != workerDone)
            return false;
        int result = -1;
        while (!cancelled() && result < 0)
            result = worker.exitStatus();
        return result == 0;
    }

public:
    explicit VPYProcessInput(InputFileInfo& info) : isCancelled(info.isCancelled)
    {
        if (cancelled())
            return;
        if (!worker.start(info) || !receive(&video, sizeof(video)) || video.magic != workerMagic ||
            info.skipFrames >= video.frameCount || video.fpsNum <= 0 || video.fpsDenom <= 0 ||
            !layout.set(video))
        {
            if (!cancelled())
                general_log(nullptr, "vpy", X265_LOG_ERROR, "VapourSynth input worker did not initialize\n");
            return;
        }
        remaining = framesRequested(video, info.skipFrames, info.encodeToFrame);
        frame = X265_MALLOC(uint8_t, layout.size);
        if (!frame)
        {
            general_log(nullptr, "vpy", X265_LOG_ERROR, "VapourSynth frame buffer allocation failed\n");
            return;
        }
        info.width = video.width;
        info.height = video.height;
        info.csp = video.csp;
        info.depth = video.depth;
        info.fpsNum = video.fpsNum;
        info.fpsDenom = video.fpsDenom;
        info.sarWidth = video.sarWidth;
        info.sarHeight = video.sarHeight;
        info.frameCount = video.frameCount;
        failed = false;
    }

    ~VPYProcessInput() override { X265_FREE(frame); }
    void startReader() override {}
    void stopReader() override { stopped.store(true); }
    void release() override { delete this; }
    bool isEof() const override { return !remaining; }
    bool isFail() override { return failed; }
    const char* getName() const override { return "vpy"; }
    int getWidth() const override { return video.width; }
    int getHeight() const override { return video.height; }

    bool readPicture(x265_picture& pic) override
    {
        if (failed || cancelled() || isEof())
            return false;
        if (!receive(frame, layout.size) || (remaining == 1 && !finish()))
        {
            failed = !cancelled();
            if (failed)
                general_log(nullptr, "vpy", X265_LOG_ERROR, "VapourSynth input worker ended before completing the requested frames\n");
            return false;
        }
        --remaining;
        pic.width = video.width;
        pic.height = video.height;
        pic.colorSpace = video.csp;
        pic.bitDepth = video.depth;
        pic.framesize = layout.size;
        uint8_t* plane = frame;
        for (int i = 0; i < layout.planes; ++i)
        {
            pic.planes[i] = plane;
            pic.stride[i] = layout.rowBytes[i];
            plane += (size_t)layout.rowBytes[i] * layout.height[i];
        }
        return true;
    }
};

bool parseNumber(const char* value, int& number)
{
    errno = 0;
    char* end = nullptr;
    long result = std::strtol(value, &end, 10);
    if (errno || end == value || *end || result < 0 || result > INT_MAX)
        return false;
    number = (int)result;
    return true;
}

int runWorker(int argc, char** argv)
{
    if (argc < 5)
        return 1;
    InputFileInfo info{};
    if (!parseNumber(argv[2], info.skipFrames) || !parseNumber(argv[3], info.encodeToFrame))
        return 1;
    info.filename = argv[4];
    std::unique_ptr<FILE, decltype(&std::fclose)> pipe(workerPipe(argc, argv), std::fclose);
    if (!pipe)
        return 1;
    std::unique_ptr<VPYInput> input(new (std::nothrow) VPYInput(info));
    if (!input)
        return 1;
    VideoHeader video{
        workerMagic, info.width, info.height, info.csp, info.depth, info.fpsNum, info.fpsDenom,
        info.sarWidth, info.sarHeight, info.frameCount
    };
    FrameLayout layout;
    bool ok = !input->isFail() && info.skipFrames < video.frameCount && layout.set(video) &&
              std::fwrite(&video, sizeof(video), 1, pipe.get()) == 1 && !std::fflush(pipe.get());
    if (ok)
    {
        input->startReader();
        x265_picture pic{};
        int remaining = framesRequested(video, info.skipFrames, info.encodeToFrame);
        while (ok && remaining-- > 0)
            ok = input->readPicture(pic) && layout.write(pipe.get(), pic);
    }
    input.reset();
    if (ok)
        ok = std::fputc(workerDone, pipe.get()) != EOF;
    return std::fclose(pipe.release()) || !ok ? 1 : 0;
}

#endif

}

InputFile* X265_NS::openVPYInput(InputFileInfo& info)
{
#if _WIN32 && _WIN32_WINNT < 0x0600
    // shortcut: XP lacks the handle allowlist needed to isolate a worker safely.
    return new (std::nothrow) VPYInput(info);
#else
    return new (std::nothrow) VPYProcessInput(info);
#endif
}

int X265_NS::runVPYWorker(int argc, char** argv)
{
#if !_WIN32 || _WIN32_WINNT >= 0x0600
#if !_WIN32
    executable = argv[0];
#endif
    if (argc > 1 && !std::strcmp(argv[1], workerOption))
        return runWorker(argc, argv);
#else
    (void)argc;
    (void)argv;
#endif
    return -1;
}
