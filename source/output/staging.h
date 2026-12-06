/****************************************************************************
 * Copyright (C) 2026 x265 project
 *
 * This program is free software: you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation, either version 2 of the License, or
 * at your option any later version.
 *****************************************************************************/

#ifndef X265_OUTPUT_STAGING_H
#define X265_OUTPUT_STAGING_H

#include <cstdint>
#include <filesystem>
#include <string>
#include <utility>
#include <vector>

namespace X265_NS {

class OutputStaging
{
public:
    OutputStaging() = default;
    ~OutputStaging() noexcept;
    OutputStaging(const OutputStaging&) = delete;
    OutputStaging& operator=(const OutputStaging&) = delete;

    bool begin(const std::vector<std::string>& paths);
    bool prepare(const char* filename, std::string& staged, bool primary = false, bool optional = false);
    bool checkAuxiliary(const char* filename) const;
    bool protectInput(const char* filename);
    bool commit(bool (*isInterrupted)() = nullptr);
    int runReader(char* const argv[], bool (*isInterrupted)());

private:
    struct Output
    {
        std::filesystem::path target;
        std::filesystem::path targetKey;
        std::filesystem::path directory;
        std::filesystem::path nativeDirectory;
        bool gop;
        bool optional;
    };

    std::vector<Output> m_outputs;
    std::vector<std::filesystem::path> m_inputs;
    std::vector<std::pair<std::filesystem::path, intptr_t>> m_locks;
    bool m_stdout = false;
    bool m_keepStaging = false;

    bool lockDirectory(const std::filesystem::path& directory);
};

}

#endif
