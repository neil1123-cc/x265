/****************************************************************************
 * Copyright (C) 2026 x265 project
 *
 * This program is free software: you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation, either version 2 of the License, or
 * at your option any later version.
 *****************************************************************************/

#include "common.h"
#include "md5.h"
#include "staging.h"

#include <algorithm>
#include <cerrno>
#include <cstring>
#include <set>
#include <sstream>
#include <string_view>

#if _WIN32
#include <io.h>
#include <windows.h>
#else
#include <fcntl.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

using namespace X265_NS;
namespace fs = std::filesystem;

namespace {

constexpr const char* lockName = ".x265-abr.lock";
constexpr const char* markerName = ".x265-abr-recovery";
constexpr const char* transactionPrefix = ".x265-abr-transaction-";
constexpr const char* stagePrefix = ".x265-abr-";
constexpr size_t maxParticipants = 4096;
constexpr size_t maxArtifacts = 100000;
constexpr size_t maxRecord = 32 * 1024 * 1024;

std::string utf8Path(const fs::path& path)
{
    const std::u8string bytes = path.u8string();
    return std::string(reinterpret_cast<const char*>(bytes.data()), bytes.size());
}

#if _WIN32
fs::path ioPath(const fs::path& path)
{
    const auto& name = path.native();
    // Leave canonical keys and recovery records in ordinary absolute form.
    if (name.size() < MAX_PATH - 12 || !path.is_absolute() ||
        name.starts_with(LR"(\\?\)") || name.starts_with(LR"(\\.\)"))
        return path;
    const auto full = path.lexically_normal().make_preferred().native();
    if (full.starts_with(LR"(\\)"))
        return LR"(\\?\UNC\)" + full.substr(2);
    return LR"(\\?\)" + full;
}
#else
const fs::path& ioPath(const fs::path& path)
{
    return path;
}
#endif

bool readPath(const char* filename, fs::path& path)
{
#if _WIN32
    const int size = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, filename, -1, nullptr, 0);
    if (!size)
    {
        x265_log(nullptr, X265_LOG_ERROR, "ABR invalid output path '%s'\n", filename);
        return false;
    }
    std::wstring name(size, L'\0');
    if (!MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, filename, -1, name.data(), size))
        return false;
    name.resize(size - 1);
    path = fs::path(std::move(name));
#else
    path = fs::path(filename);
#endif
    return true;
}

bool pathError(const char* operation, const fs::path& path, const std::error_code& error)
{
    x265_log(nullptr, X265_LOG_ERROR, "ABR %s '%s': %s\n", operation,
        utf8Path(path).c_str(), error.message().c_str());
    return false;
}

bool pathLess(const fs::path& a, const fs::path& b)
{
#if _WIN32
    return CompareStringOrdinal(a.c_str(), -1, b.c_str(), -1, TRUE) == CSTR_LESS_THAN;
#else
    return a < b;
#endif
}

bool samePath(const fs::path& a, const fs::path& b)
{
    return !pathLess(a, b) && !pathLess(b, a);
}

using Paths = std::set<fs::path, decltype(&pathLess)>;

bool directoryError(const char* operation, const fs::path& path)
{
    x265_log(nullptr, X265_LOG_ERROR, "ABR %s '%s'\n", operation, utf8Path(path).c_str());
    return false;
}

bool numbers(const std::string& value)
{
    return !value.empty() && std::all_of(value.begin(), value.end(), [](char ch) { return ch >= '0' && ch <= '9'; });
}

bool matchesInternalName(std::string_view value, std::string_view lowercaseName)
{
    return value.size() == lowercaseName.size() &&
        std::equal(value.begin(), value.end(), lowercaseName.begin(), [](char actual, char expected) {
            if (actual >= 'A' && actual <= 'Z')
                actual = (char)(actual + ('a' - 'A'));
            return expected == actual;
        });
}

bool ownedName(const fs::path& name, const char* prefix)
{
    const std::string value = utf8Path(name);
    const size_t length = std::strlen(prefix);
    if (!matchesInternalName(std::string_view(value).substr(0, length), prefix))
        return false;
    const std::string tail = value.substr(length);
    const size_t split = tail.find('-');
    return tail.size() <= 32 && split != std::string::npos &&
        numbers(tail.substr(0, split)) && numbers(tail.substr(split + 1));
}

bool isReserved(const fs::path& name)
{
    const auto value = utf8Path(name);
    return matchesInternalName(value, lockName) || matchesInternalName(value, markerName) || ownedName(name, transactionPrefix) ||
        ownedName(name, stagePrefix);
}

bool plainName(const fs::path& name)
{
    return !name.empty() && name == name.filename() && name != "." && name != ".."
#if _WIN32
        && name.native().find(L':') == std::wstring::npos && name.native().back() != L'.' && name.native().back() != L' '
#endif
        && !isReserved(name);
}

bool outputParent(const fs::path& path, fs::path& parent)
{
    std::error_code error;
    parent = fs::canonical(ioPath(path.has_parent_path() ? path.parent_path() : fs::path(".")), error);
    return !error || pathError("could not resolve output directory", path, error);
}

bool outputPath(const char* filename, fs::path& target)
{
    fs::path path;
    if (!readPath(filename, path))
        return false;
    const fs::path name = path.filename();
    if (!plainName(name))
        return directoryError("invalid or reserved output path", path);
    fs::path parent;
    if (!outputParent(path, parent))
        return false;
    target = parent / name;
    return true;
}

bool isGopSideFile(const fs::path& name, const fs::path& manifest)
{
    const auto& file = name.native();
    const auto& fullName = manifest.native();
    const auto prefix = fullName.substr(0, fullName.size() - 4);
    if (samePath(name, fs::path(prefix) += ".options") || samePath(name, fs::path(prefix) += ".headers"))
        return true;

    const fs::path suffix(".hevc-gop-data");
    const size_t firstDigit = prefix.size() + 1;
    if (file.size() < firstDigit + 6 + suffix.native().size())
        return false;
    const size_t endDigits = file.size() - suffix.native().size();
    return samePath(fs::path(file.substr(0, firstDigit)), fs::path(prefix) += "-") &&
        samePath(fs::path(file.substr(endDigits)), suffix) &&
        std::all_of(file.begin() + firstDigit, file.begin() + endDigits,
            [](fs::path::value_type ch) { return ch >= '0' && ch <= '9'; });
}

bool createStageDirectory(const fs::path& directory, std::error_code& error)
{
#if _WIN32
    return fs::create_directory(ioPath(directory), error);
#else
    if (mkdir(directory.c_str(), 0700) == 0)
        return true;
    error = std::error_code(errno, std::generic_category());
    return false;
#endif
}

#if _WIN32
bool possibleDosAlias(const fs::path& name)
{
    const auto stem = name.stem().native();
    const auto extension = name.extension().native();
    const auto tilde = stem.rfind(L'~');
    return stem.size() <= 8 && extension.size() <= 4 && stem.find(L'.') == std::wstring::npos &&
        tilde != std::wstring::npos && tilde + 1 < stem.size() &&
        std::all_of(stem.begin() + tilde + 1, stem.end(), [](wchar_t ch) { return ch >= L'0' && ch <= L'9'; });
}
#endif

bool checkTarget(const fs::path& target, fs::path& key)
{
    std::error_code error;
    const fs::file_status status = fs::symlink_status(ioPath(target), error);
    if (status.type() == fs::file_type::not_found)
    {
#if _WIN32
        // A later rename in this directory can synthesize a short name that did not exist here.
        if (possibleDosAlias(target.filename()))
            return directoryError("not-yet-existing DOS short-name output is ambiguous at", target);
#endif
        key = target;
        return true;
    }
    if (error)
        return pathError("could not inspect output", target, error);
    if (!fs::is_regular_file(status))
    {
        x265_log(nullptr, X265_LOG_ERROR, "ABR output '%s' must be a regular file\n", utf8Path(target).c_str());
        return false;
    }
#if _WIN32
    key = fs::canonical(ioPath(target), error);
    if (error)
        return pathError("could not resolve existing output", target, error);
#else
    key = target;
#endif
    return true;
}

bool syncDirectory(const fs::path& path)
{
#if _WIN32
    // Windows has no supported directory fsync. Renames request WRITE_THROUGH.
    (void)path;
    return true;
#else
    const int fd = open(path.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW);
    if (fd < 0)
        return pathError("could not open directory for sync", path, { errno, std::generic_category() });
    const int result = fsync(fd);
    const int error = errno;
    close(fd);
    return !result || pathError("could not sync directory", path, { error, std::generic_category() });
#endif
}

bool publish(const fs::path& source, const fs::path& target)
{
    std::error_code error;
#if _WIN32
    if (!MoveFileExW(ioPath(source).c_str(), ioPath(target).c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH))
        error = std::error_code(GetLastError(), std::system_category());
#else
    fs::rename(source, target, error);
#endif
    if (error)
        return pathError("could not publish output", target, error);
    return syncDirectory(target.parent_path()) &&
        (samePath(source.parent_path(), target.parent_path()) || syncDirectory(source.parent_path()));
}

bool fileStatus(const fs::path& path, bool& present, bool directory = false)
{
    std::error_code error;
    const auto status = fs::symlink_status(ioPath(path), error);
    present = status.type() != fs::file_type::not_found;
    if (!present)
        return true;
    if (error)
        return pathError("could not inspect transaction path", path, error);
#if _WIN32
    const DWORD attributes = GetFileAttributesW(ioPath(path).c_str());
    if (attributes == INVALID_FILE_ATTRIBUTES)
        return pathError("could not inspect transaction path", path, { (int)GetLastError(), std::system_category() });
    if (attributes & FILE_ATTRIBUTE_REPARSE_POINT)
        return directoryError("unexpected reparse point at", path);
#endif
    return (directory ? fs::is_directory(status) : fs::is_regular_file(status)) ||
        directoryError("unexpected transaction path type at", path);
}

bool privatePath(const fs::path& path, bool& present, bool directory = false)
{
    if (!fileStatus(path, present, directory))
        return false;
#if !_WIN32
    if (present)
    {
        struct stat status;
        if (lstat(path.c_str(), &status))
            return pathError("could not inspect recovery ownership", path, { errno, std::generic_category() });
        if (status.st_uid != geteuid() || (status.st_mode & 0022) ||
            (directory ? !S_ISDIR(status.st_mode) : (!S_ISREG(status.st_mode) || status.st_nlink != 1)))
            return directoryError("recovery path is not private to this user", path);
    }
#endif
    return true;
}

bool removePath(const fs::path& path, bool directory = false)
{
    bool present;
    if (!fileStatus(path, present, directory))
        return false;
    if (!present)
        return true;
    std::error_code error;
    fs::remove(ioPath(path), error);
    return error ? pathError("could not remove transaction path", path, error) : syncDirectory(path.parent_path());
}

bool flushFile(FILE* stream)
{
#if _WIN32
    return FlushFileBuffers(reinterpret_cast<HANDLE>(_get_osfhandle(_fileno(stream)))) != 0;
#else
    return fsync(fileno(stream)) == 0;
#endif
}

bool syncFile(const fs::path& path)
{
#if _WIN32
    const char* mode = "rb+";
#else
    const char* mode = "rb";
#endif
    FILE* stream = x265_fopen(utf8Path(ioPath(path)).c_str(), mode);
    if (!stream)
        return directoryError("could not open file for sync", path);
    const bool flushed = flushFile(stream);
    const bool closed = std::fclose(stream) == 0;
    return (flushed && closed) || directoryError("could not sync file", path);
}

std::string hexEncode(std::string_view bytes)
{
    static constexpr char hex[] = "0123456789abcdef";
    std::string result;
    result.reserve(bytes.size() * 2);
    for (unsigned char byte : bytes)
    {
        result += hex[byte >> 4];
        result += hex[byte & 15];
    }
    return result;
}

std::string finishDigest(MD5& md5)
{
    unsigned char bytes[16];
    md5.finalize(bytes);
    return hexEncode({ reinterpret_cast<const char*>(bytes), sizeof(bytes) });
}

std::string recordDigest(std::string& record)
{
    MD5 md5;
    md5.update(reinterpret_cast<unsigned char*>(record.data()), (unsigned)record.size());
    return finishDigest(md5);
}

bool pathDecode(const std::string& encoded, fs::path& path)
{
    if (encoded.empty() || (encoded.size() & 1) || encoded.size() > 262144)
        return false;
    const std::string_view digits = "0123456789abcdef";
    std::string bytes;
    bytes.reserve(encoded.size() / 2);
    for (size_t i = 0; i < encoded.size(); i += 2)
    {
        const auto high = digits.find(encoded[i]);
        const auto low = digits.find(encoded[i + 1]);
        if (high == digits.npos || low == digits.npos || (high == 0 && low == 0))
            return false;
        bytes += (char)((high << 4) | low);
    }
    return readPath(bytes.c_str(), path);
}

bool fingerprint(const fs::path& path, std::string& digest)
{
    bool present;
    if (!fileStatus(path, present))
        return false;
    if (!present)
    {
        digest = "-";
        return true;
    }
    FILE* stream = x265_fopen(utf8Path(ioPath(path)).c_str(), "rb");
    if (!stream)
        return directoryError("could not open file for transaction", path);
    MD5 md5;
    unsigned char buffer[65536];
    size_t read;
    while ((read = std::fread(buffer, 1, sizeof(buffer), stream)) != 0)
        md5.update(buffer, (unsigned)read);
    const bool failed = std::ferror(stream) != 0;
    if (std::fclose(stream) || failed)
        return directoryError("could not read file for transaction", path);
    digest = finishDigest(md5);
    return true;
}

bool recordText(const fs::path& path, std::string& text, bool& present)
{
    if (!privatePath(path, present))
        return false;
    if (!present)
        return true;
    FILE* stream = x265_fopen(utf8Path(ioPath(path)).c_str(), "rb");
    if (!stream)
        return directoryError("could not open recovery record", path);
    char buffer[8192];
    size_t read;
    while (text.size() <= maxRecord && (read = std::fread(buffer, 1, sizeof(buffer), stream)) != 0)
        text.append(buffer, read);
    const bool failed = std::ferror(stream) != 0 || text.size() > maxRecord;
    return (!std::fclose(stream) && !failed) || directoryError("unreadable or oversized recovery record", path);
}

bool writeRecord(const fs::path& temporary, const fs::path& path, const std::string& text)
{
    FILE* stream = x265_fopen(utf8Path(ioPath(temporary)).c_str(), "wbx");
    if (!stream)
        return directoryError("could not create recovery record", temporary);
    const bool written =
#if !_WIN32
        fchmod(fileno(stream), 0600) == 0 &&
#endif
        std::fwrite(text.data(), 1, text.size(), stream) == text.size() &&
        std::fflush(stream) == 0 && flushFile(stream);
    if (std::fclose(stream) || !written)
        return directoryError("could not sync recovery record", temporary);
    return publish(temporary, path);
}

struct Artifact
{
    fs::path source;
    fs::path target;
    fs::path targetKey;
    bool manifest;
    std::string oldDigest;
    std::string newDigest;
};

struct Transaction
{
    fs::path coordinator;
    std::vector<fs::path> parents;
    std::vector<Artifact> artifacts;
    std::string planDigest;

    fs::path directory(const fs::path& parent) const { return parent / coordinator.filename(); }
    fs::path scratch(const char* type, size_t index) const
    {
        return directory(artifacts[index].target.parent_path()) / (type + std::to_string(index));
    }
    std::string marker() const
    {
        return "x265-abr-recovery-v1 " + hexEncode(utf8Path(coordinator)) + ' ' + planDigest + '\n';
    }
};

bool checkOutputNames(const Transaction& tx)
{
    std::vector<fs::path> directories;
    bool valid = true;
    for (const auto& parent : tx.parents)
    {
        const auto directory = tx.directory(parent) / "names";
        std::error_code error;
        if (!createStageDirectory(directory, error))
        {
            valid = pathError("could not create output name check directory", directory, error);
            break;
        }
        directories.push_back(directory);
    }

    // Test the filesystem's name rules before touching any final output, including absent files.
    if (valid)
    {
        for (const auto& file : tx.artifacts)
        {
            const auto path = tx.directory(file.target.parent_path()) / "names" / file.target.filename();
            FILE* placeholder = x265_fopen(utf8Path(ioPath(path)).c_str(), "wbx");
            if (!placeholder)
            {
                const int error = errno;
                valid = error == EEXIST ? directoryError("duplicate output path", file.target) :
                    pathError("could not check output name", file.target, { error, std::generic_category() });
                break;
            }
            if (std::fclose(placeholder))
            {
                valid = pathError("could not close output name check file", path, { errno, std::generic_category() });
                break;
            }
        }
    }

    for (const auto& directory : directories)
    {
        std::error_code error;
        for (fs::directory_iterator it(ioPath(directory), error), end; !error && it != end; it.increment(error))
            fs::remove(ioPath(it->path()), error);
        if (!error)
            fs::remove(ioPath(directory), error);
        if (error)
            valid = pathError("could not clear output name check directory", directory, error);
    }
    return valid;
}

bool validDigest(const std::string& digest)
{
    return digest.size() == 32 && digest.find_first_not_of("0123456789abcdef") == std::string::npos;
}

bool writePlan(Transaction& tx)
{
    std::ostringstream data;
    data << "x265-abr-plan-v1 " << tx.parents.size() << ' ' << tx.artifacts.size() << '\n';
    for (const auto& parent : tx.parents)
        data << hexEncode(utf8Path(parent)) << '\n';
    for (const auto& file : tx.artifacts)
    {
        const auto parent = std::find_if(tx.parents.begin(), tx.parents.end(), [&](const fs::path& path) {
            return samePath(path, file.target.parent_path());
        });
        data << (parent - tx.parents.begin()) << ' ' << hexEncode(utf8Path(file.source.parent_path().filename())) << ' '
             << hexEncode(utf8Path(file.target.filename())) << ' ' << file.oldDigest << ' ' << file.newDigest << '\n';
    }
    data << "end\n";
    auto record = std::move(data).str();
    if (record.size() > maxRecord)
        return directoryError("transaction plan is too large at", tx.coordinator);
    tx.planDigest = recordDigest(record);
    return writeRecord(tx.coordinator / "plan.tmp", tx.coordinator / "plan", record);
}

bool canonicalDirectory(const fs::path& directory)
{
    if (!directory.is_absolute() || directory.lexically_normal() != directory)
        return false;
    std::error_code error;
    const auto canonical = fs::canonical(ioPath(directory), error);
    return !error && samePath(canonical, directory);
}

bool readPlan(Transaction& tx, bool parentsOnly = false)
{
    bool present;
    std::string text;
    if (!privatePath(tx.coordinator, present, true) || !present ||
        !recordText(tx.coordinator / "plan", text, present) || !present)
        return false;
    if (recordDigest(text) != tx.planDigest)
        return directoryError("transaction plan checksum mismatch at", tx.coordinator);
    std::istringstream data(std::move(text));
    size_t parents, artifacts;
    std::string token;
    if (!(data >> token >> parents >> artifacts) || token != "x265-abr-plan-v1" || !parents ||
        parents > maxParticipants || !artifacts || artifacts > maxArtifacts)
        return false;

    for (size_t i = 0; i < parents; ++i)
    {
        fs::path parent;
        if (!(data >> token) || !pathDecode(token, parent) || !canonicalDirectory(parent) ||
            (i && !pathLess(tx.parents.back(), parent)))
            return false;
        tx.parents.push_back(std::move(parent));
    }
    if (!samePath(tx.parents.front(), tx.coordinator.parent_path()))
        return false;
    if (parentsOnly)
        return true;

    Paths targets(pathLess);
    std::vector<bool> used(parents);
    for (size_t i = 0; i < artifacts; ++i)
    {
        size_t parent;
        std::string encodedDirectory, encodedName, oldDigest, newDigest;
        fs::path directory, name;
        if (!(data >> parent >> encodedDirectory >> encodedName >> oldDigest >> newDigest) || parent >= parents ||
            !pathDecode(encodedDirectory, directory) || directory != directory.filename() || !ownedName(directory, stagePrefix) ||
            !pathDecode(encodedName, name) || !plainName(name) ||
            (oldDigest != "-" && !validDigest(oldDigest)) || !validDigest(newDigest))
            return false;
        const fs::path target = tx.parents[parent] / name;
        fs::path key;
        if (!checkTarget(target, key) || !samePath(target, key) || !targets.insert(key).second)
            return false;
        used[parent] = true;
        tx.artifacts.push_back({ tx.parents[parent] / directory / name, target, key, false, oldDigest, newDigest });
    }
    return (data >> token) && token == "end" && !(data >> token) && data.eof() &&
        std::all_of(used.begin(), used.end(), [](bool value) { return value; });
}

bool stateRecord(const Transaction& tx, const char* name, bool& present)
{
    std::string text;
    const fs::path path = tx.coordinator / name;
    return recordText(path, text, present) &&
        (!present || text == tx.marker() || directoryError("invalid transaction state record", path));
}

bool writeState(const Transaction& tx, const char* name)
{
    return writeRecord(tx.coordinator / (std::string(name) + ".tmp"), tx.coordinator / name, tx.marker());
}

bool copyDurable(const fs::path& source, const fs::path& target, const std::string& expected)
{
    std::error_code error;
    if (!fs::copy_file(ioPath(source), ioPath(target), fs::copy_options::none, error))
        return pathError("could not copy transaction backup", target, error);
    std::string copied;
    return syncFile(target) && fingerprint(target, copied) &&
        (copied == expected || directoryError("file changed while copying transaction backup", source)) &&
        syncDirectory(target.parent_path());
}

bool rollback(const Transaction& tx)
{
    std::vector<bool> restore(tx.artifacts.size());
    for (size_t i = 0; i < tx.artifacts.size(); ++i)
    {
        const Artifact& file = tx.artifacts[i];
        std::string actual;
        if (!fingerprint(file.target, actual))
            return false;
        if (actual == file.oldDigest)
            continue;
        if (actual != file.newDigest)
            return directoryError("refusing to overwrite an externally modified output during recovery", file.target);
        restore[i] = true;
        if (file.oldDigest != "-")
        {
            const auto backup = tx.scratch("old.", i);
            std::string old;
            if (!fingerprint(backup, old) || old != file.oldDigest)
                return directoryError("missing or changed recovery backup", backup);
        }
    }

    bool restored = true;
    for (size_t i = tx.artifacts.size(); i-- > 0;)
    {
        if (!restore[i])
            continue;
        const Artifact& file = tx.artifacts[i];
        std::string actual;
        if (!fingerprint(file.target, actual) || actual != file.newDigest)
        {
            directoryError("output changed or became inaccessible during rollback", file.target);
            restored = false;
            continue;
        }
        if (file.oldDigest == "-")
        {
            if (!removePath(file.target))
                restored = false;
            continue;
        }
        const auto temporary = tx.scratch("restore.", i);
        if (!removePath(temporary) || !copyDurable(tx.scratch("old.", i), temporary, file.oldDigest) ||
            !publish(temporary, file.target))
            restored = false;
    }

    for (const auto& parent : tx.parents)
        if (!syncDirectory(parent))
            restored = false;
    return restored && removePath(tx.coordinator / "ROLLED_BACK.tmp") && writeState(tx, "ROLLED_BACK");
}

bool verifyScratchDirectories(const Transaction& tx, const Paths& participants)
{
    for (const auto& parent : participants)
    {
        bool present;
        if (!privatePath(tx.directory(parent), present, true))
            return false;
    }
    Paths seen(pathLess);
    for (const auto& file : tx.artifacts)
    {
        const auto path = file.source.parent_path();
        bool present;
        if (participants.contains(path.parent_path()) && seen.insert(path).second && !privatePath(path, present, true))
            return false;
    }
    return true;
}

bool cleanTransaction(const Transaction& tx, const Paths& participants)
{
    Paths stages(pathLess);
    for (size_t i = 0; i < tx.artifacts.size(); ++i)
    {
        const Artifact& file = tx.artifacts[i];
        if (!participants.contains(file.target.parent_path()))
            continue;
        if (!removePath(file.source) || !removePath(tx.scratch("old.", i)) || !removePath(tx.scratch("restore.", i)))
            return false;
        stages.insert(file.source.parent_path());
    }
    for (const auto& stage : stages)
        if (!removePath(stage, true))
            return false;

    for (auto it = tx.parents.rbegin(); it != tx.parents.rend(); ++it)
    {
        if (!participants.contains(*it))
        {
            if (!syncDirectory(*it))
                return false;
            continue;
        }
        const auto directory = tx.directory(*it);
        if (!removePath(directory / "marker.tmp"))
            return false;
        if (!samePath(directory, tx.coordinator) && !removePath(directory, true))
            return false;
        const auto marker = *it / markerName;
        std::string text;
        bool present;
        if (!recordText(marker, text, present) || (present && text == tx.marker() && !removePath(marker)) ||
            !syncDirectory(*it))
            return false;
    }

    for (const char* name : { "plan", "plan.tmp", "READY", "READY.tmp", "COMMITTED", "COMMITTED.tmp", "ROLLED_BACK",
                              "ROLLED_BACK.tmp", "DISCARDED", "DISCARDED.tmp" })
        if (!removePath(tx.coordinator / name))
            return false;
    return removePath(tx.coordinator, true);
}

bool recoverTransaction(const Transaction& tx)
{
    bool ready, committed, rolledBack, discarded;
    if (!stateRecord(tx, "READY", ready) || !stateRecord(tx, "COMMITTED", committed) ||
        !stateRecord(tx, "ROLLED_BACK", rolledBack) || !stateRecord(tx, "DISCARDED", discarded) ||
        ((!ready && (committed || rolledBack)) || (ready && discarded) || (committed && rolledBack)))
        return directoryError("invalid recovery state at", tx.coordinator);

    const bool active = ready && !committed && !rolledBack;
    const auto expected = tx.marker();
    Paths participants(pathLess);
    for (const auto& parent : tx.parents)
    {
        const auto marker = parent / markerName;
        std::string text;
        bool present;
        if (!recordText(marker, text, present))
            return false;
        if (present && text == expected)
            participants.insert(parent);
        else if (active || samePath(parent, tx.coordinator.parent_path()))
            return directoryError("missing or inconsistent participant recovery record", marker);
    }
    if (!verifyScratchDirectories(tx, participants) || (active && !rollback(tx)))
        return false;
    if (!ready && !discarded)
    {
        for (const auto& file : tx.artifacts)
        {
            if (!participants.contains(file.target.parent_path()))
                continue;
            std::string old, staged;
            if (!fingerprint(file.target, old) || old != file.oldDigest ||
                !fingerprint(file.source, staged) || staged != file.newDigest)
                return directoryError("transaction readiness is uncertain; preserving recovery data at", tx.coordinator);
        }
        if (!removePath(tx.coordinator / "DISCARDED.tmp") || !writeState(tx, "DISCARDED"))
            return false;
    }
    return syncDirectory(tx.coordinator) && cleanTransaction(tx, participants);
}

}

OutputStaging::~OutputStaging()
{
    if (!m_keepStaging)
    {
        for (const Output& output : m_outputs)
        {
            std::error_code error;
            for (fs::directory_iterator it(ioPath(output.directory), error), end; !error && it != end; it.increment(error))
                fs::remove(ioPath(it->path()), error);
            if (!error)
                fs::remove(ioPath(output.directory), error);
            if (error)
                x265_log(nullptr, X265_LOG_WARNING, "ABR could not remove output staging directory '%s': %s\n",
                    utf8Path(output.directory).c_str(), error.message().c_str());
        }
    }
    for (const auto& lock : m_locks)
#if _WIN32
        CloseHandle(reinterpret_cast<HANDLE>(lock.second));
#else
        close((int)lock.second);
#endif
}

bool OutputStaging::lockDirectory(const fs::path& directory)
{
    for (const auto& lock : m_locks)
        if (samePath(lock.first, directory))
            return true;

    const auto path = directory / lockName;
#if _WIN32
    HANDLE lock = CreateFileW(ioPath(path).c_str(), GENERIC_READ | GENERIC_WRITE, 0, nullptr, OPEN_ALWAYS,
        FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
    if (lock == INVALID_HANDLE_VALUE)
        return pathError("could not lock output directory", directory, { (int)GetLastError(), std::system_category() });
    BY_HANDLE_FILE_INFORMATION info;
    if (!GetFileInformationByHandle(lock, &info) || info.nNumberOfLinks != 1 ||
        (info.dwFileAttributes & (FILE_ATTRIBUTE_REPARSE_POINT | FILE_ATTRIBUTE_DIRECTORY)))
    {
        CloseHandle(lock);
        return directoryError("invalid output directory lock", path);
    }
    m_locks.emplace_back(directory, reinterpret_cast<intptr_t>(lock));
#else
    const int lock = open(path.c_str(), O_RDWR | O_CREAT | O_NOFOLLOW | O_CLOEXEC | O_NONBLOCK, 0666);
    if (lock < 0)
        return pathError("could not open output directory lock", path, { errno, std::generic_category() });
    struct stat status;
    if (fstat(lock, &status) || !S_ISREG(status.st_mode) || status.st_nlink != 1 || flock(lock, LOCK_EX | LOCK_NB))
    {
        const int error = errno;
        close(lock);
        return pathError("could not lock output directory", directory, { error ? error : EINVAL, std::generic_category() });
    }
    m_locks.emplace_back(directory, lock);
#endif
    return true;
}

bool OutputStaging::begin(const std::vector<std::string>& paths)
{
    Paths directories(pathLess);
    for (const auto& filename : paths)
    {
        fs::path path, parent;
        if (!readPath(filename.c_str(), path) || !outputParent(path, parent))
            return false;
        directories.insert(std::move(parent));
    }
    for (const auto& dir : directories)
        if (!lockDirectory(dir))
            return false;

    for (const auto& dir : directories)
    {
        const auto marker = dir / markerName;
        std::string text, token, encoded;
        bool present;
        if (!recordText(marker, text, present))
            return false;
        if (!present)
            continue;
        Transaction tx;
        std::istringstream data(text);
        if (!(data >> token >> encoded >> tx.planDigest) || token != "x265-abr-recovery-v1" ||
            !validDigest(tx.planDigest) || (data >> token) || !data.eof() ||
            !pathDecode(encoded, tx.coordinator) || !ownedName(tx.coordinator.filename(), transactionPrefix) ||
            !canonicalDirectory(tx.coordinator.parent_path()) || text != tx.marker() || !readPlan(tx, true) ||
            std::none_of(tx.parents.begin(), tx.parents.end(), [&](const fs::path& parent) { return samePath(parent, dir); }))
            return directoryError("invalid recovery record; preserved for manual recovery at", marker);

        for (const auto& parent : tx.parents)
            if (!lockDirectory(parent))
                return false;
        const auto lockedParents = std::move(tx.parents);
        tx.parents.clear();
        if (!readPlan(tx) || tx.parents != lockedParents)
            return directoryError("recovery plan changed while locking output directories at", tx.coordinator);
        if (!recoverTransaction(tx))
            return directoryError("recovery incomplete; recovery data preserved at", tx.coordinator);
        x265_log(nullptr, X265_LOG_INFO, "ABR recovered interrupted output transaction '%s'\n", utf8Path(tx.coordinator).c_str());
    }
    return true;
}

bool OutputStaging::prepare(const char* filename, std::string& staged, bool primary)
{
    if (primary && std::strcmp(filename, "-") == 0)
    {
        if (m_stdout)
        {
            x265_log(nullptr, X265_LOG_ERROR, "ABR cannot write more than one output to stdout\n");
            return false;
        }
        m_stdout = true;
        staged = filename;
        return true;
    }

    fs::path target;
    if (!outputPath(filename, target))
        return false;
    const fs::path parent = target.parent_path();
    if (std::none_of(m_locks.begin(), m_locks.end(), [&](const auto& lock) { return samePath(parent, lock.first); }))
        return directoryError("output directory was not locked", parent);
    fs::path targetKey;
    if (!checkTarget(target, targetKey))
        return false;
    // Replacing a DOS alias directly would remove the existing long name.
    if (!samePath(target, targetKey))
    {
        if (!samePath(parent, targetKey.parent_path()) || !plainName(targetKey.filename()))
            return directoryError("invalid resolved output path", targetKey);
        target = targetKey;
    }
    const fs::path name = target.filename();
    for (const Output& output : m_outputs)
    {
        if (samePath(output.targetKey, targetKey))
        {
            x265_log(nullptr, X265_LOG_ERROR, "Duplicate ABR output path '%s'\n", filename);
            return false;
        }
    }

    std::error_code error;
    const std::string prefix = stagePrefix + std::to_string(x265_mdate()) + "-";
    for (unsigned attempt = 0; attempt < 100; ++attempt)
    {
        fs::path directory = parent / (prefix + std::to_string(attempt));
        if (createStageDirectory(directory, error))
        {
            m_outputs.push_back({ target, targetKey, directory, primary && utf8Path(name).ends_with(".gop") });
            staged = utf8Path(ioPath(directory / name));
            return true;
        }
        if (error && error != std::errc::file_exists)
            return pathError("could not create output staging directory", directory, error);
    }
    return pathError("could not create output staging directory", parent, std::make_error_code(std::errc::file_exists));
}

bool OutputStaging::checkAuxiliary(const char* filename) const
{
    if (!filename || !*filename || m_outputs.empty())
        return true;

    fs::path path;
    if (!readPath(filename, path))
        return false;
#if _WIN32
    if (path.filename().native().find(L':') != std::wstring::npos)
    {
        x265_log(nullptr, X265_LOG_ERROR, "ABR invalid auxiliary output path '%s'\n", filename);
        return false;
    }
#endif
    std::error_code error;
    const fs::path absolute = fs::absolute(path, error);
    if (error)
        return pathError("could not resolve auxiliary output", path, error);
    const fs::path auxiliary = fs::weakly_canonical(ioPath(absolute), error);
    if (error)
        return pathError("could not resolve auxiliary output", path, error);
    for (const auto& lock : m_locks)
    {
        for (fs::path candidate = auxiliary; candidate.has_relative_path(); candidate = candidate.parent_path())
        {
            if (samePath(candidate.parent_path(), lock.first) && isReserved(candidate.filename()))
                return directoryError("auxiliary output uses a reserved transaction path", auxiliary);
        }
    }
    const bool exists = fs::exists(ioPath(auxiliary), error);
    if (error)
        return pathError("could not inspect auxiliary output", path, error);
    if (!exists)
    {
        if (fs::is_symlink(fs::symlink_status(ioPath(absolute), error)))
        {
            x265_log(nullptr, X265_LOG_ERROR, "ABR auxiliary output '%s' is a dangling symbolic link\n", filename);
            return false;
        }
        if (error && error != std::errc::no_such_file_or_directory)
            return pathError("could not inspect auxiliary output", path, error);
    }

    const auto conflict = [filename]() {
        x265_log(nullptr, X265_LOG_ERROR, "ABR auxiliary output '%s' conflicts with a protected output\n", filename);
        return false;
    };
    for (const Output& output : m_outputs)
    {
        const fs::path parent = output.target.parent_path();
        const fs::path manifest = output.target.filename();
        if (samePath(auxiliary, output.targetKey) || (output.gop && samePath(auxiliary.parent_path(), parent) &&
            isGopSideFile(auxiliary.filename(), manifest)))
            return conflict();
        if (!exists)
            continue;

        if (fs::exists(ioPath(output.target), error) && fs::equivalent(ioPath(auxiliary), ioPath(output.target), error))
            return conflict();
        if (error)
            return pathError("could not compare auxiliary output with", output.target, error);
        if (!output.gop)
            continue;

        for (fs::directory_iterator it(ioPath(parent), error), end; !error && it != end; it.increment(error))
        {
            if (isGopSideFile(it->path().filename(), manifest) && fs::equivalent(ioPath(auxiliary), ioPath(it->path()), error))
                return conflict();
        }
        if (error)
            return pathError("could not compare auxiliary output with GOP files in", parent, error);
    }
    return true;
}

bool OutputStaging::commit(bool (*isInterrupted)())
{
    const auto interrupted = [isInterrupted]() {
        if (!isInterrupted || !isInterrupted())
            return false;
        x265_log(nullptr, X265_LOG_INFO, "ABR output publication interrupted\n");
        return true;
    };
    if (interrupted())
        return false;

    Transaction tx;
    auto& artifacts = tx.artifacts;
    Paths parents(pathLess);
    for (const Output& output : m_outputs)
    {
        const fs::path name = output.target.filename();
        parents.insert(output.target.parent_path());
        artifacts.push_back({ output.directory / name, output.target, {}, output.gop, {}, {} });
        if (!output.gop)
            continue;

        std::error_code error;
        for (fs::directory_iterator it(ioPath(output.directory), error), end; !error && it != end; it.increment(error))
        {
            const fs::path sideFile = it->path().filename();
            if (sideFile != name)
            {
                if (!plainName(sideFile) || !isGopSideFile(sideFile, name))
                    return directoryError("unexpected staged GOP file", it->path());
                if (artifacts.size() >= maxArtifacts)
                    return directoryError("too many files in output transaction at", output.directory);
                artifacts.push_back({ output.directory / sideFile, output.target.parent_path() / sideFile, {}, false, {}, {} });
            }
        }
        if (error)
            return pathError("could not read staged GOP outputs", output.directory, error);
    }

    if (artifacts.empty())
        return true;
    if (artifacts.size() > maxArtifacts || parents.size() > maxParticipants)
        return directoryError("too many outputs in transaction at", *parents.begin());
    tx.parents.assign(parents.begin(), parents.end());

    for (Artifact& artifact : artifacts)
    {
        if (interrupted())
            return false;
        std::error_code error;
        if (!fs::is_regular_file(fs::symlink_status(ioPath(artifact.source), error)))
        {
            if (!error)
                error = std::make_error_code(std::errc::invalid_argument);
            return pathError("could not read staged output", artifact.source, error);
        }
        if (!checkTarget(artifact.target, artifact.targetKey))
            return false;
        if (!samePath(artifact.target, artifact.targetKey))
            return directoryError("output resolved to a different path after staging at", artifact.target);
        if (!fingerprint(artifact.target, artifact.oldDigest) ||
            !syncFile(artifact.source) || !fingerprint(artifact.source, artifact.newDigest) ||
            !validDigest(artifact.newDigest) || !syncDirectory(artifact.source.parent_path()) ||
            !syncDirectory(artifact.target.parent_path()))
            return false;
    }

    std::sort(artifacts.begin(), artifacts.end(), [](const Artifact& a, const Artifact& b) {
        return pathLess(a.targetKey, b.targetKey);
    });
    for (size_t i = 1; i < artifacts.size(); ++i)
    {
        if (!samePath(artifacts[i - 1].targetKey, artifacts[i].targetKey))
            continue;
        x265_log(nullptr, X265_LOG_ERROR, "Duplicate ABR output path '%s'\n", utf8Path(artifacts[i].target).c_str());
        return false;
    }
    std::stable_partition(artifacts.begin(), artifacts.end(), [](const Artifact& file) { return !file.manifest; });

    std::vector<fs::path> created;
    const auto discardCreated = [&]() {
        for (auto it = created.rbegin(); it != created.rend(); ++it)
            removePath(*it, true);
    };
    const std::string prefix = transactionPrefix + std::to_string(x265_mdate()) + "-";
    for (unsigned attempt = 0; attempt < 100; ++attempt)
    {
        tx.coordinator = tx.parents.front() / (prefix + std::to_string(attempt));
        std::error_code error;
        if (createStageDirectory(tx.coordinator, error))
        {
            created.push_back(tx.coordinator);
            break;
        }
        if (error && error != std::errc::file_exists)
            return pathError("could not create recovery directory", tx.coordinator, error);
    }
    if (created.empty())
        return directoryError("could not allocate recovery directory", tx.coordinator);
    for (size_t i = 1; i < tx.parents.size(); ++i)
    {
        const auto dir = tx.directory(tx.parents[i]);
        std::error_code error;
        if (!createStageDirectory(dir, error))
        {
            discardCreated();
            return pathError("could not create participant recovery directory", dir, error);
        }
        created.push_back(dir);
    }
    for (const auto& dir : created)
    {
        if (!syncDirectory(dir.parent_path()))
        {
            discardCreated();
            return false;
        }
    }
    if (!checkOutputNames(tx))
    {
        discardCreated();
        return false;
    }

    m_keepStaging = true;
    const auto failedBeforePublication = [&](bool planWritten) {
        if ((planWritten && !writeState(tx, "DISCARDED")) || !cleanTransaction(tx, parents))
            directoryError("transaction cleanup incomplete; recovery data preserved at", tx.coordinator);
        return false;
    };
    if (interrupted() || !writePlan(tx))
        return failedBeforePublication(false);
    for (const auto& parent : tx.parents)
    {
        if (interrupted() || !writeRecord(tx.directory(parent) / "marker.tmp", parent / markerName, tx.marker()))
            return failedBeforePublication(true);
    }
    for (size_t i = 0; i < artifacts.size(); ++i)
    {
        const Artifact& file = artifacts[i];
        if (interrupted() || (file.oldDigest != "-" && !copyDurable(file.target, tx.scratch("old.", i), file.oldDigest)))
            return failedBeforePublication(true);
    }
    if (interrupted())
        return failedBeforePublication(true);
    if (!writeState(tx, "READY"))
        return directoryError("could not make transaction ready; recovery data preserved at", tx.coordinator);

    const auto failedPublication = [&]() {
        if (!rollback(tx) || !cleanTransaction(tx, parents))
            directoryError("rollback incomplete; recovery data preserved at", tx.coordinator);
        return false;
    };
    for (const Artifact& file : artifacts)
    {
        if (interrupted())
            return failedPublication();
        std::string actual;
        if (!fingerprint(file.target, actual) || actual != file.oldDigest)
        {
            if (actual != file.oldDigest)
                directoryError("output changed before publication at", file.target);
            return failedPublication();
        }
        if (interrupted() || !publish(file.source, file.target))
            return failedPublication();
    }

    if (interrupted())
        return failedPublication();
    if (!writeState(tx, "COMMITTED"))
    {
        bool committed;
        if (!stateRecord(tx, "COMMITTED", committed) || committed || !rollback(tx) || !cleanTransaction(tx, parents))
            directoryError("could not confirm transaction outcome; recovery data preserved at", tx.coordinator);
        return false;
    }
    if (!cleanTransaction(tx, parents))
        x265_log(nullptr, X265_LOG_WARNING, "ABR committed output but recovery cleanup is incomplete at '%s'\n",
            utf8Path(tx.coordinator).c_str());
    return true;
}
