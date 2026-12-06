/****************************************************************************
 * Copyright (C) 2026 x265 project
 *
 * This program is free software; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation; either version 2 of the License, or
 * at your option any later version.
 *****************************************************************************/

#include "common.h"

#if _WIN32
#include <windows.h>

#include <cerrno>
#include <cstdio>
#include <filesystem>
#include <string>
#include <vector>

namespace {
bool testFileRoundTrip(const std::filesystem::path& path)
{
    using namespace X265_NS;

    std::u8string oldName = path.u8string();
    std::u8string newName = oldName + u8".renamed";
    const char* oldPath = reinterpret_cast<const char*>(oldName.c_str());
    const char* newPath = reinterpret_cast<const char*>(newName.c_str());

    FILE* file = x265_fopen(oldPath, "wb");
    if (!file)
        return false;
    bool ok = std::fputc(42, file) == 42;
    ok &= std::fclose(file) == 0;
    if (x265_rename(oldPath, newPath))
    {
        x265_unlink(oldPath);
        return false;
    }

    file = x265_fopen(newPath, "rb");
    if (file)
    {
        ok &= std::fgetc(file) == 42;
        ok &= std::fclose(file) == 0;
    }
    else
        ok = false;
    ok &= x265_unlink(newPath) == 0;
    file = x265_fopen(newPath, "rb");
    if (file)
    {
        std::fclose(file);
        ok = false;
    }
    else
        ok &= errno == ENOENT;
    return ok;
}
}
#endif

bool testFileIO()
{
#if _WIN32
    using namespace X265_NS;
    namespace fs = std::filesystem;

    std::error_code ec;
    fs::path current = fs::current_path(ec);
    if (ec)
        return false;
    std::wstring absolute = current.make_preferred().native();
    if (!absolute.starts_with(LR"(\\?\)"))
    {
        if (absolute.starts_with(LR"(\\)"))
            absolute = LR"(\\?\UNC\)" + absolute.substr(2);
        else
            absolute = LR"(\\?\)" + absolute;
    }

    const fs::path name = L".tmp-x265-fileio-" + std::to_wstring(GetCurrentProcessId());
    const fs::path root = fs::path(absolute) / name;
    if (!CreateDirectoryW(root.c_str(), nullptr))
        return false;
    std::vector<fs::path> directories { root };

    bool ok = testFileRoundTrip(name / "ordinary.bin");
    ok &= testFileRoundTrip(name / L"\u8DEF\u5F84\U0001F4C4.bin");
    while (directories.back().native().size() < MAX_PATH * 2)
    {
        fs::path child = directories.back() / std::wstring(120, L'a');
        if (!CreateDirectoryW(child.c_str(), nullptr))
        {
            ok = false;
            break;
        }
        directories.push_back(child);
    }
    if (directories.back().native().size() >= MAX_PATH * 2)
        ok &= testFileRoundTrip(directories.back() / L"\u8DEF\u5F84\U0001F4C4.bin");

    for (auto iter = directories.rbegin(); iter != directories.rend(); ++iter)
        ok &= RemoveDirectoryW(iter->c_str()) != 0;

    const char invalid[] = "\xC0\xAF";
    FILE* file = x265_fopen(invalid, "rb");
    ok &= file == nullptr && errno == EILSEQ;
    if (file)
        std::fclose(file);
    ok &= x265_unlink(invalid) == -1 && errno == EILSEQ;
    ok &= x265_rename("unused", invalid) == -1 && errno == EILSEQ;
    file = x265_fopen("unused", invalid);
    ok &= file == nullptr && errno == EINVAL;
    if (file)
        std::fclose(file);
    return ok;
#else
    return true;
#endif
}
