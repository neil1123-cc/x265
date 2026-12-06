/****************************************************************************
 * Copyright (C) 2026 x265 project
 *
 * This program is free software; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation; either version 2 of the License, or
 * (at your option) any later version.
 *****************************************************************************/

#include "ringmem.h"

#include <cstdio>
#include <cstring>
#include <string>

#ifndef _WIN32
#include <unistd.h>
#endif

using namespace X265_NS;

namespace {

bool checkRingMemory(bool value, const char* message)
{
    if (!value)
        std::fprintf(stderr, "RingMem: %s\n", message);
    return value;
}

void copyItem(void* dst, void* src, int32_t size)
{
    std::memcpy(dst, src, size);
}

struct InFlight
{
    RingMem& peer;
    uint32_t item;
    bool stayedUnavailable;
};

void inspectDuringWrite(void* dst, void* src, int32_t size)
{
    auto& test = *static_cast<InFlight*>(src);
    uint32_t item = 0;
    test.stayedUnavailable = !test.peer.readNext(&item, copyItem) && !item;
    copyItem(dst, &test.item, size);
}

void inspectDuringRead(void* dst, void* src, int32_t size)
{
    auto& test = *static_cast<InFlight*>(dst);
    test.stayedUnavailable = !test.peer.writeData(&test.item, copyItem);
    copyItem(&test.item, src, size);
}

} // namespace

bool testRingMemory()
{
#ifdef _WIN32
    const auto pid = GetCurrentProcessId();
#else
    const auto pid = getpid();
#endif
    const std::string name = "x265-test-" + std::to_string(pid) + "-" + std::to_string(x265_mdate());
    constexpr int32_t itemSize = sizeof(uint32_t);
    constexpr int32_t capacity = 3;
    RingMem writer, reader;
    if (!checkRingMemory(writer.init(itemSize, capacity, name.c_str()) && reader.init(itemSize, capacity, name.c_str()),
                         "both peers must open the named ring"))
        return false;

    RingMem mismatch;
    if (!checkRingMemory(!mismatch.init(itemSize / 2, capacity * 2, name.c_str()) &&
                         !mismatch.init(itemSize, capacity + 1, name.c_str()), "mismatching item dimensions must fail"))
        return false;

    uint32_t item = 0;
    InFlight writing{ reader, 11, false };
    if (!checkRingMemory(!reader.readNext(&item, copyItem) && !item, "empty reads must fail without modifying the destination") ||
        !checkRingMemory(writer.writeData(&writing, inspectDuringWrite) && writing.stayedUnavailable,
                         "a write must stay invisible until its callback finishes"))
        return false;
    for (uint32_t value = 12; value < 14; ++value)
        if (!checkRingMemory(writer.writeData(&value, copyItem), "writing to a free slot must succeed"))
            return false;
    InFlight reading{ writer, 99, false };
    if (!checkRingMemory(!writer.writeData(&item, copyItem), "full writes must fail") ||
        !checkRingMemory(reader.readNext(&reading, inspectDuringRead) && reading.stayedUnavailable && reading.item == 11,
                         "a read must retain its slot until its callback finishes"))
        return false;
    for (uint32_t expected = 12; expected < 14; ++expected)
        if (!checkRingMemory(reader.readNext(&item, copyItem) && item == expected, "items must be read in write order"))
            return false;

    if (!checkRingMemory(writer.writeData(&item, copyItem), "recycled slot must accept a new write"))
        return false;
    reader.release();
    if (!checkRingMemory(reader.init(itemSize, capacity, name.c_str()) && reader.readNext(&item, copyItem) && item == 13,
                         "releasing an attachment must leave the named ring and pending item available"))
        return false;

    if (!checkRingMemory(writer.writeData(&item, copyItem), "a pending item must exist before releasing the ring"))
        return false;
    reader.release();
    writer.release();
    return checkRingMemory(writer.init(itemSize, capacity, name.c_str()) && !writer.readNext(&item, copyItem),
                           "releasing the creator and all attachments must allow a new empty ring");
}
