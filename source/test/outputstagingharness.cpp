/****************************************************************************
 * Copyright (C) 2026 x265 project
 *
 * This program is free software: you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation, either version 2 of the License, or
 * at your option any later version.
 *****************************************************************************/

#include "common.h"

#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <string_view>
#include <windows.h>

// Release_4.1 logging expects the executable to supply this counter.
volatile int numErrorsDuringEncoding;

namespace fs = std::filesystem;

namespace {

std::string_view testFault;
bool injectedInterruption = false;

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
    if (to == "READY" && testFault == "crash-before-ready")
        crash("before READY");
    if (from == to && to == "b.hevc" && (testFault == "fail-second" || testFault == "fail-rollback"))
        return fail("publish b.hevc", ERROR_ACCESS_DENIED);
    if (from == to && to == "c.yuv" && testFault == "fail-third")
        return fail("publish c.yuv", ERROR_ACCESS_DENIED);
    if (from != to && to == "a.hevc" && testFault == "fail-rollback")
        return fail("restore a.hevc", ERROR_ACCESS_DENIED);

    const BOOL result = MoveFileExW(existing, destination, flags);
    if (result && from == to && to == "a.hevc" && testFault == "crash-after-first")
        crash("after publishing a.hevc");
    if (result && from == to && to == "b.hevc" && testFault == "crash-after-second")
        crash("after publishing b.hevc");
    if (result && from == to && to == "c.yuv" && testFault == "crash-after-last")
        crash("after publishing c.yuv");
    if (result && from == to && to == "a.y4m" && testFault == "crash-y4m")
        crash("after publishing a.y4m");
    if (result && to == "COMMITTED" && testFault == "crash-after-committed")
        crash("after COMMITTED");
    if (result && from.native().compare(0, 8, L"restore.") == 0 && to == "b.hevc" && testFault == "crash-rollback")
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
    if (testFault == "fail-backup")
    {
        wchar_t path[32768];
        const DWORD length = GetFinalPathNameByHandleW(handle, path, sizeof(path) / sizeof(*path), FILE_NAME_NORMALIZED);
        if (length && length < sizeof(path) / sizeof(*path) && fs::path(path).filename().native().compare(0, 4, L"old.") == 0)
            return fail("flush backup", ERROR_DISK_FULL);
    }
    return FlushFileBuffers(handle);
}

}

// Build the real transaction implementation with faults confined to this executable.
#define MoveFileExW moveFile
#define FlushFileBuffers flushFile
#include "../output/staging.cpp"
#undef MoveFileExW
#undef FlushFileBuffers

int main(int argc, char** argv)
{
    if (argc < 2 || argc > 3)
        return 2;
    testFault = argv[1];
    std::vector<std::string> targets = { "first/a.hevc", "second/b.hevc", "second/c.yuv" };
    if (testFault == "crash-y4m")
        targets.front() = "first/a.y4m";
    if (testFault == "case-alias")
        targets.back() = "second/B.HEVC";
    if (testFault == "missing-dos-name")
        targets.back() = "second/OUTPUT~2.YUV";
    if (argc == 3)
        targets.front() = argv[2];
    X265_NS::OutputStaging staging;
    if (testFault == "recover-coordinator")
        return staging.begin({ targets[0] }) ? 0 : 1;
    if (testFault == "recover-remote" || testFault == "crash-rollback" || testFault == "crash-after-rolled-back")
        return staging.begin({ targets[1] }) ? 0 : 1;
    if (!staging.begin(targets))
        return 1;
    if (testFault == "recover")
        return 0;
    if (testFault == "hold")
    {
        std::puts("locked");
        std::fflush(stdout);
        return std::getchar() == EOF ? 2 : 0;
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
