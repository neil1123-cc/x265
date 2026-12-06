/****************************************************************************
 * Copyright (C) 2026 x265 project
 *
 * This program is free software: you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation, either version 2 of the License, or
 * at your option any later version.
 *****************************************************************************/

#include "common.h"
#include "staging.h"

#include <chrono>
#include <cstring>
#include <memory>
#include <thread>
#include <type_traits>

#ifdef _WIN32
#include <windows.h>
#ifndef PROC_THREAD_ATTRIBUTE_JOB_LIST
#define PROC_THREAD_ATTRIBUTE_JOB_LIST ProcThreadAttributeValue(13, FALSE, TRUE, FALSE)
#endif
#else
#include <cerrno>
#include <csignal>
#include <fcntl.h>
#include <spawn.h>
#include <sys/wait.h>
#include <unistd.h>
extern char** environ;
#endif

using namespace X265_NS;

namespace {
#if defined(_WIN32) && _WIN32_WINNT >= 0x0600
struct ReaderHandles
{
    std::vector<HANDLE> inherited;
    HANDLE process = nullptr;
    HANDLE thread = nullptr;
    HANDLE job = nullptr;
    ~ReaderHandles()
    {
        if (job) CloseHandle(job);
        if (thread) CloseHandle(thread);
        if (process) CloseHandle(process);
        for (HANDLE handle : inherited) CloseHandle(handle);
    }
    HANDLE copy(HANDLE handle)
    {
        HANDLE duplicate = nullptr;
        if (handle && handle != INVALID_HANDLE_VALUE &&
            DuplicateHandle(GetCurrentProcess(), handle, GetCurrentProcess(), &duplicate,
                            0, TRUE, DUPLICATE_SAME_ACCESS))
            inherited.push_back(duplicate);
        return duplicate;
    }
};

bool appendArgument(std::wstring& command, const char* argument)
{
    const int size = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, argument, -1, nullptr, 0);
    if (!size) return false;
    std::wstring value(size, L'\0');
    if (!MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, argument, -1, value.data(), size)) return false;
    value.pop_back();
    if (!command.empty()) command += L' ';
    command += L'"';
    size_t slashes = 0;
    for (wchar_t ch : value)
    {
        if (ch == L'\\') { ++slashes; continue; }
        command.append(ch == L'"' ? 2 * slashes + 1 : slashes, L'\\');
        slashes = 0;
        command += ch;
    }
    command.append(2 * slashes, L'\\');
    command += L'"';
    return true;
}
#endif
}

int OutputStaging::runReader(char* const argv[], bool (*isInterrupted)())
try
{
    if (!argv || !argv[0] || m_locks.empty()) return 1;
    if (isInterrupted && isInterrupted()) return 4;
#ifdef _WIN32
#if _WIN32_WINNT < 0x0600
    x265_log(nullptr, X265_LOG_ERROR, "Locked readers require a Windows 10 or later build and runtime\n");
    return 3;
#else
    ReaderHandles handles;
    handles.inherited.reserve(m_locks.size() + 3);
    // Keep the lock in the reader too, even if its supervising CLI is killed.
    for (const auto& lock : m_locks)
        if (!handles.copy(reinterpret_cast<HANDLE>(lock.second))) return 3;
    STARTUPINFOEXW startup = {};
    startup.StartupInfo.cb = sizeof(startup);
    startup.StartupInfo.dwFlags = STARTF_USESTDHANDLES;
    HANDLE* streams[] = { &startup.StartupInfo.hStdInput, &startup.StartupInfo.hStdOutput, &startup.StartupInfo.hStdError };
    const DWORD ids[] = { STD_INPUT_HANDLE, STD_OUTPUT_HANDLE, STD_ERROR_HANDLE };
    for (int i = 0; i < 3; ++i)
    {
        *streams[i] = handles.copy(GetStdHandle(ids[i]));
        if (!*streams[i])
        {
            SECURITY_ATTRIBUTES security = { sizeof(security), nullptr, TRUE };
            *streams[i] = CreateFileW(L"NUL", i ? GENERIC_WRITE : GENERIC_READ,
                FILE_SHARE_READ | FILE_SHARE_WRITE, &security, OPEN_EXISTING, 0, nullptr);
            if (*streams[i] == INVALID_HANDLE_VALUE) return 3;
            handles.inherited.push_back(*streams[i]);
        }
    }
    std::wstring command;
    for (size_t i = 0; argv[i]; ++i)
        if (!appendArgument(command, argv[i])) return 1;
    SIZE_T size = 0;
    InitializeProcThreadAttributeList(nullptr, 2, 0, &size);
    std::vector<unsigned char> attributes(size);
    startup.lpAttributeList = reinterpret_cast<LPPROC_THREAD_ATTRIBUTE_LIST>(attributes.data());
    if (!InitializeProcThreadAttributeList(startup.lpAttributeList, 2, 0, &size)) return 3;
    std::unique_ptr<std::remove_pointer_t<LPPROC_THREAD_ATTRIBUTE_LIST>, decltype(&DeleteProcThreadAttributeList)> attributeList(
        startup.lpAttributeList, DeleteProcThreadAttributeList);
    bool ok = UpdateProcThreadAttribute(startup.lpAttributeList, 0, PROC_THREAD_ATTRIBUTE_HANDLE_LIST,
        handles.inherited.data(), handles.inherited.size() * sizeof(HANDLE), nullptr, nullptr) != 0;
    handles.job = CreateJobObjectW(nullptr, nullptr);
    JOBOBJECT_EXTENDED_LIMIT_INFORMATION limits = {};
    limits.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
    ok = ok && handles.job && SetInformationJobObject(handles.job, JobObjectExtendedLimitInformation, &limits, sizeof(limits));
    // Joining at creation leaves no suspended orphan if this process is killed.
    if (ok && !UpdateProcThreadAttribute(startup.lpAttributeList, 0, PROC_THREAD_ATTRIBUTE_JOB_LIST,
        &handles.job, sizeof(handles.job), nullptr, nullptr))
    {
        x265_log(nullptr, X265_LOG_ERROR, "Locked readers require Windows 10 or later with job-list support\n");
        return 3;
    }
    PROCESS_INFORMATION process = {};
    if (ok)
        ok = CreateProcessW(nullptr, command.data(), nullptr, nullptr, TRUE,
            EXTENDED_STARTUPINFO_PRESENT, nullptr, nullptr, &startup.StartupInfo, &process) != 0;
    const DWORD launchError = GetLastError();
    if (!ok)
    {
        x265_log(nullptr, X265_LOG_ERROR, "Could not start locked reader (Windows error %lu)\n", (unsigned long)launchError);
        return 3;
    }
    handles.process = process.hProcess;
    handles.thread = process.hThread;
    bool cancelled = false;
    for (;;)
    {
        const DWORD wait = WaitForSingleObject(handles.process, 50);
        if (wait == WAIT_OBJECT_0) break;
        if (wait != WAIT_TIMEOUT || (isInterrupted && isInterrupted()))
        {
            cancelled = isInterrupted && isInterrupted();
            TerminateJobObject(handles.job, cancelled ? 4 : 3);
            WaitForSingleObject(handles.process, INFINITE);
            if (!cancelled) return 3;
            break;
        }
    }
    DWORD status = 3;
    if (!GetExitCodeProcess(handles.process, &status)) return 3;
    return cancelled ? 4 : (int)status;
#endif
#else
    std::vector<int> locks;
    locks.reserve(m_locks.size());
    for (const auto& lock : m_locks)
    {
        const int copy = fcntl((int)lock.second, F_DUPFD, 3);
        if (copy < 0)
        {
            for (int fd : locks) close(fd);
            return 3;
        }
        locks.push_back(copy);
    }
    posix_spawnattr_t attributes;
    int error = posix_spawnattr_init(&attributes);
    if (error)
    {
        for (int fd : locks) close(fd);
        return 3;
    }
    sigset_t defaults, mask;
    sigemptyset(&defaults);
    sigaddset(&defaults, SIGINT);
    sigaddset(&defaults, SIGTERM);
    sigemptyset(&mask);
    error = posix_spawnattr_setsigdefault(&attributes, &defaults);
    if (!error) error = posix_spawnattr_setsigmask(&attributes, &mask);
    const bool ownGroup = !isatty(STDIN_FILENO);
    if (!error && ownGroup) error = posix_spawnattr_setpgroup(&attributes, 0);
    if (!error) error = posix_spawnattr_setflags(&attributes, POSIX_SPAWN_SETSIGDEF | POSIX_SPAWN_SETSIGMASK |
        (ownGroup ? POSIX_SPAWN_SETPGROUP : 0));
    pid_t pid = -1;
    if (!error) error = posix_spawnp(&pid, argv[0], nullptr, &attributes, argv, environ);
    posix_spawnattr_destroy(&attributes);
    for (int fd : locks) close(fd);
    if (error)
    {
        x265_log(nullptr, X265_LOG_ERROR, "Could not start locked reader: %s\n", std::strerror(error));
        return 3;
    }
    bool cancelled = false;
    int status = 0;
    try
    {
        for (;;)
        {
            const pid_t result = waitpid(pid, &status, WNOHANG);
            if (result == pid) break;
            if (result < 0 && errno != EINTR) return 3;
            if (!cancelled && isInterrupted && isInterrupted())
            {
                cancelled = true;
                kill(ownGroup ? -pid : pid, SIGKILL);
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(50));
        }
    }
    catch (...)
    {
        kill(ownGroup ? -pid : pid, SIGKILL);
        while (waitpid(pid, nullptr, 0) < 0 && errno == EINTR)
        {}
        throw;
    }
    return cancelled ? 4 : WIFEXITED(status) ? WEXITSTATUS(status) : 128 + WTERMSIG(status);
#endif
}
catch (...)
{
    x265_log(nullptr, X265_LOG_ERROR, "ABR locked reader interrupted by an exception\n");
    return 3;
}
