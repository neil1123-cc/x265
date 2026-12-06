/****************************************************************************
 * Copyright (C) 2026 x265 project
 *
 * This program is free software: you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation, either version 2 of the License, or
 * at your option any later version.
 *****************************************************************************/

#include "common.h"

#include <cerrno>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <new>
#include <stdio.h>
#include <string_view>
#include <thread>
#include <windows.h>

#include "../output/gop.h"

namespace fs = std::filesystem;

namespace {

std::string_view testFault;
bool injectedInterruption = false;
bool gopEnospc = false;
unsigned gopCancelChecks = 0;

void injectException(const char* operation)
{
    std::fprintf(stderr, "injected exception: %s\n", operation);
    throw std::bad_alloc();
}

bool isInterrupted()
{
    return injectedInterruption;
}

void crash(const char* operation)
{
    std::fprintf(stderr, "injected crash: %s\n", operation);
    std::fflush(stderr);
    TerminateProcess(GetCurrentProcess(), 90);
    std::abort();
}

BOOL fail(const char* operation, DWORD error)
{
    std::fprintf(stderr, "injected failure: %s\n", operation);
    SetLastError(error);
    return FALSE;
}

BOOL moveFile(LPCWSTR existing, LPCWSTR destination, DWORD flags)
{
    const fs::path from = fs::path(existing).filename();
    const fs::path to = fs::path(destination).filename();
    if (to == "READY" && testFault == "throw-before-ready")
        injectException("before READY");
    if (to == "READY" && testFault == "crash-before-ready")
        crash("before READY");
    if (from == to && to == "b.hevc" && (testFault == "fail-second" || testFault == "fail-rollback"))
        return fail("publish b.hevc", ERROR_ACCESS_DENIED);
    if (from == to && to == "b.hevc" && testFault == "disk-full-after-first")
        return fail("publish b.hevc", ERROR_DISK_FULL);
    if (from == to && to == "c.yuv" && testFault == "fail-third")
        return fail("publish c.yuv", ERROR_ACCESS_DENIED);
    if (from != to && to == "a.hevc" && testFault == "fail-rollback")
        return fail("restore a.hevc", ERROR_ACCESS_DENIED);
    if (from != to && to == "a.hevc" && testFault == "throw-rollback")
        injectException("restore a.hevc");

    const BOOL result = MoveFileExW(existing, destination, flags);
    if (result && from == to && to == "a.hevc" &&
        (testFault == "throw-after-first" || testFault == "throw-rollback"))
        injectException("after publishing a.hevc");
    if (result && to == "COMMITTED" && testFault == "throw-after-committed")
        injectException("after COMMITTED");
    if (result && from == to && to == "a.hevc" &&
        (testFault == "crash-after-first" || testFault == "crash-with-unused-stage"))
        crash("after publishing a.hevc");
    if (result && from == to && to == "b.hevc" && testFault == "crash-after-second")
        crash("after publishing b.hevc");
    if (result && from == to && to == "c.yuv" && testFault == "crash-after-last")
        crash("after publishing c.yuv");
    if (result && from == to && to == "a.y4m" && testFault == "crash-y4m")
        crash("after publishing a.y4m");
    if (result && to == "COMMITTED" && testFault == "crash-after-committed")
        crash("after COMMITTED");
    if (result && (from.native().compare(0, 4, L"old.") == 0 || from.native().compare(0, 8, L"restore.") == 0) &&
        to == "b.hevc" && testFault == "crash-rollback")
        crash("after restoring b.hevc");
    if (result && to == "ROLLED_BACK" && testFault == "crash-after-rolled-back")
        crash("after ROLLED_BACK");
    if (result && ((to == "plan" && testFault == "cancel-after-plan") ||
        (from == to && to == "a.hevc" && testFault == "cancel-after-first") ||
        (from == to && to == "c.yuv" && testFault == "cancel-after-last") ||
        (to == "COMMITTED" && testFault == "cancel-after-committed")))
    {
        std::fprintf(stderr, "injected interruption: %s\n", testFault.data());
        injectedInterruption = true;
    }
    return result;
}

BOOL flushFile(HANDLE handle)
{
    if (testFault == "fail-backup" || testFault == "throw-during-backup" || testFault == "disk-full-after-first")
    {
        wchar_t path[32768];
        const DWORD length = GetFinalPathNameByHandleW(handle, path, sizeof(path) / sizeof(*path), FILE_NAME_NORMALIZED);
        if (length && length < sizeof(path) / sizeof(*path))
        {
            const auto filename = fs::path(path).filename().native();
            if (testFault == "disk-full-after-first" && filename.compare(0, 8, L"restore.") == 0)
                return fail("flush restoration copy", ERROR_DISK_FULL);
            if ((testFault == "fail-backup" || testFault == "throw-during-backup") && filename.compare(0, 4, L"old.") == 0)
            {
                if (testFault == "throw-during-backup")
                    injectException("flush backup");
                return fail("flush backup", ERROR_DISK_FULL);
            }
        }
    }
    return FlushFileBuffers(handle);
}

bool cancelGopRetry()
{
    return gopEnospc && ++gopCancelChecks == 2;
}

FILE* openGopFile(const char* path, const char* mode)
{
    constexpr std::string_view suffix = ".hevc-gop-data";
    const std::string_view filename(path);
    if (testFault == "gop-open-enospc" && filename.size() >= suffix.size() &&
        filename.substr(filename.size() - suffix.size()) == suffix)
    {
        gopEnospc = true;
        std::fputs("injected disk full on GOP open\n", stderr);
        errno = ENOSPC;
        return nullptr;
    }
    return X265_NS::x265_fopen(path, mode);
}

std::size_t writeGopFile(const void*, std::size_t, std::size_t, FILE*)
{
    gopEnospc = true;
    std::fputs("injected disk full on GOP write\n", stderr);
    errno = ENOSPC;
    return 0;
}

}

// Build the real transaction implementation with faults confined to this executable.
#define MoveFileExW moveFile
#define FlushFileBuffers flushFile
#include "../output/staging.cpp"
#undef MoveFileExW
#undef FlushFileBuffers

#define x265_fopen openGopFile
#define fwrite writeGopFile
#include "../output/gop.cpp"
#undef x265_fopen
#undef fwrite

class GopRetryProbe : public GOPOutput
{
public:
    explicit GopRetryProbe(X265_NS::InputFileInfo& info) : GOPOutput("probe.gop", info) {}

    bool checkRetry()
    {
        if (isFail())
            return false;
        bool failed;
        if (testFault == "gop-open-enospc")
        {
            FILE* file = open_file_for_write("probe-000002.hevc-gop-data", true);
            failed = !file;
            if (file)
                std::fclose(file);
        }
        else
        {
            const char data = 'x';
            data_pos = 0;
            failed = !smart_fwrite(&data, sizeof(data), gop_file);
        }
        clean_up();
        return failed && isFail() && gopCancelChecks == 2;
    }
};

int commit(const std::vector<std::string>& targets)
{
    X265_NS::OutputStaging staging;
    if (!staging.begin(targets))
        return 1;
    if (testFault == "crash-with-unused-stage")
    {
        std::string staged;
        if (!staging.prepare("first/optional.cutree", staged, false, true))
            return 2;
    }
    for (const std::string& target : targets)
    {
        std::string staged;
        if (!staging.prepare(target.c_str(), staged))
            return 2;
        std::ofstream file(fs::u8path(staged), std::ios::binary);
        file << "replacement " << target << '\n';
        file.close();
        if (!file)
            return 2;
    }
    return staging.commit(isInterrupted) ? 0 : 3;
}

int main(int argc, char** argv)
{
    if (argc < 2 || argc > 3)
        return 2;
    testFault = argv[1];
    if (testFault == "gop-open-enospc" || testFault == "gop-write-enospc")
    {
        X265_NS::InputFileInfo info = {};
        info.isCancelled = cancelGopRetry;
        GopRetryProbe output(info);
        return output.checkRetry() ? 0 : 1;
    }
    std::vector<std::string> targets = { "first/a.hevc", "second/b.hevc", "second/c.yuv" };
    if (testFault == "crash-y4m")
        targets.front() = "first/a.y4m";
    if (testFault == "case-alias")
        targets.back() = "second/B.HEVC";
    if (testFault == "missing-dos-name")
        targets.back() = "second/OUTPUT~2.YUV";
    if (argc == 3)
        targets.front() = argv[2];
    if (testFault == "recover-coordinator")
    {
        X265_NS::OutputStaging staging;
        return staging.begin({ targets[0] }) ? 0 : 1;
    }
    if (testFault == "recover-remote" || testFault == "crash-rollback" || testFault == "crash-after-rolled-back")
    {
        X265_NS::OutputStaging staging;
        return staging.begin({ targets[1] }) ? 0 : 1;
    }
    if (testFault == "recover")
    {
        X265_NS::OutputStaging staging;
        return staging.begin(targets) ? 0 : 1;
    }
    if (testFault == "hold")
    {
        X265_NS::OutputStaging staging;
        if (!staging.begin(targets))
            return 1;
        std::puts("locked");
        std::fflush(stdout);
        return std::getchar() == EOF ? 2 : 0;
    }
    const int status = commit(targets);
    if (testFault.compare(0, 6, "throw-") == 0)
    {
        // Check in this process so normal process exit cannot conceal a leaked lock.
        for (const wchar_t* path : { L"first/.x265-abr.lock", L"second/.x265-abr.lock" })
        {
            HANDLE lock = CreateFileW(path, GENERIC_READ | GENERIC_WRITE, 0, nullptr, OPEN_EXISTING, 0, nullptr);
            if (lock == INVALID_HANDLE_VALUE)
                return 5;
            CloseHandle(lock);
        }
    }
    return status;
}
