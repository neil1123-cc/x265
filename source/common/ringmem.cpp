/*****************************************************************************
 * Copyright (C) 2013-2017 MulticoreWare, Inc
 *
 * Authors: liwei <liwei@multicorewareinc.com>
 *
 * This program is free software; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation; either version 2 of the License, or
 * (at your option) any later version.
 *
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License
 * along with this program; if not, write to the Free Software
 * Foundation, Inc., 51 Franklin Street, Fifth Floor, Boston, MA  02111, USA.
 *
 * This program is also available under a commercial proprietary license.
 * For more information, contact us at license @ x265.com
 *****************************************************************************/

#include "ringmem.h"

#include <chrono>
#include <cstdlib>
#include <cstdio>
#include <cstring>
#include <new>
#include <thread>

#ifndef _WIN32
#include <cerrno>
#include <fcntl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>
#endif ////< _WIN32

#ifdef _WIN32
#define X265_SHARED_MEM_NAME                    "Local\\_x265_shr_mem_v2_"
#define X265_SEMAPHORE_RINGMEM_WRITER_NAME       "_x265_semW_v2_"
#define X265_SEMAPHORE_RINGMEM_READER_NAME       "_x265_semR_v2_"
#else /* POSIX / pthreads */
#define X265_SHARED_MEM_NAME                    "/tmp/_x265_shr_mem_v2_"
#define X265_SEMAPHORE_RINGMEM_WRITER_NAME       "/_x265_semW_v2_"
#define X265_SEMAPHORE_RINGMEM_READER_NAME       "/_x265_semR_v2_"
#endif

namespace X265_NS {
    namespace {
        using Clock = std::chrono::steady_clock;

        // Shared cursors retain their uint32_t layout across processes.
#ifndef _WIN32
        static_assert(__atomic_always_lock_free(sizeof(uint32_t), nullptr),
                      "shared ring cursors require lock-free atomics");
#endif

        uint32_t loadCursor(uint32_t& cursor)
        {
#ifdef _WIN32
            return static_cast<uint32_t>(InterlockedCompareExchange(reinterpret_cast<volatile LONG*>(&cursor), 0, 0));
#else
            return __atomic_load_n(&cursor, __ATOMIC_ACQUIRE);
#endif
        }

        void storeCursor(uint32_t& cursor, uint32_t value)
        {
#ifdef _WIN32
            InterlockedExchange(reinterpret_cast<volatile LONG*>(&cursor), static_cast<LONG>(value));
#else
            __atomic_store_n(&cursor, value, __ATOMIC_RELEASE);
#endif
        }

        bool formatRingMemName(char *buffer, size_t capacity, const char *prefix, const char *name, const char *label)
        {
            int written = std::snprintf(buffer, capacity, "%s%s", prefix, name);
            if (written < 0 || written >= (int)capacity)
            {
                x265_log(nullptr, X265_LOG_ERROR, "%s exceeds supported length\n", label);
                return false;
            }
            return true;
        }
    }

    RingMem::RingMem() 
        : m_initialized(false)
        , m_itemSize(0)
        , m_itemCnt(0)
        , m_mappingSize(0)
        , m_shrMem(nullptr)
#ifdef _WIN32
        , m_handle(nullptr)
#else //_WIN32
        , m_filepath(nullptr)
#endif //_WIN32
        , m_writeSem(nullptr)
        , m_readSem(nullptr)
    {
    }


    RingMem::~RingMem()
    {
        release();
    }

    bool RingMem::skipRead(int32_t cnt)
    {
        return cnt >= 0 && transfer(cnt, true, nullptr, nullptr);
    }

    bool RingMem::skipWrite(int32_t cnt)
    {
        return cnt >= 0 && transfer(cnt, false, nullptr, nullptr);
    }

    ///< initialize
    bool RingMem::init(int32_t itemSize, int32_t itemCnt, const char *name, bool protectRW)
    {
        if (itemSize <= 0 || itemCnt <= 0 || !name)
            return false;

        const uint64_t mappingSize = sizeof(ShrMemCtrl) + uint64_t(itemSize) * itemCnt;
        if (mappingSize > INT32_MAX)
            return false;
        const uint32_t capacityAndMode = uint32_t(itemCnt) | (protectRW ? 0x80000000u : 0u);
        if (m_initialized)
            return m_itemSize == itemSize && m_itemCnt == itemCnt && (m_writeSem != nullptr) == protectRW;

        char nameBuf[MAX_SHR_NAME_LEN] = { 0 };
        if (!formatRingMemName(nameBuf, sizeof(nameBuf), X265_SHARED_MEM_NAME, name, "shared memory object name"))
            return false;

        const auto deadline = Clock::now() + std::chrono::seconds(2);
#ifdef _WIN32
        HANDLE h = CreateFileMappingA(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE, 0, DWORD(mappingSize), nameBuf);
        if (!h)
            return false;
        const bool newCreated = GetLastError() != ERROR_ALREADY_EXISTS;
        void* pool = MapViewOfFile(h, FILE_MAP_ALL_ACCESS, 0, 0, size_t(mappingSize));
        if (!pool)
        {
            CloseHandle(h);
            return false;
        }
        m_handle = h;
#else
        const int flags = O_RDWR | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK;
        int shrfd = open(nameBuf, flags | O_CREAT | O_EXCL, 0666);
        const bool newCreated = shrfd >= 0;
        if (!newCreated && errno == EEXIST)
            shrfd = open(nameBuf, flags);
        if (shrfd < 0)
            return false;

        if (newCreated)
        {
            m_filepath = strdup(nameBuf);
            if (!m_filepath || ftruncate(shrfd, off_t(mappingSize)) != 0)
            {
                close(shrfd);
                unlink(nameBuf);
                std::free(m_filepath);
                m_filepath = nullptr;
                return false;
            }
        }
        else
        {
            // An attaching process can open the file before its creator sets the size.
            struct stat status;
            while (true)
            {
                if (fstat(shrfd, &status) != 0 || !S_ISREG(status.st_mode) ||
                    (status.st_size != off_t(mappingSize) && (status.st_size || Clock::now() >= deadline)))
                {
                    close(shrfd);
                    return false;
                }
                if (status.st_size)
                    break;
                std::this_thread::sleep_for(std::chrono::milliseconds(1));
            }
        }

        void* pool = mmap(nullptr, size_t(mappingSize), PROT_READ | PROT_WRITE, MAP_SHARED, shrfd, 0);
        close(shrfd);
        if (pool == MAP_FAILED)
        {
            release();
            return false;
        }
#endif

        m_shrMem = static_cast<ShrMemCtrl*>(pool);
        m_mappingSize = size_t(mappingSize);
        m_itemSize = itemSize;
        m_itemCnt = itemCnt;

        if (!newCreated)
        {
            uint32_t actual = loadCursor(m_shrMem->capacityAndMode);
            while (!actual && Clock::now() < deadline)
            {
                std::this_thread::sleep_for(std::chrono::milliseconds(1));
                actual = loadCursor(m_shrMem->capacityAndMode);
            }
            if (actual != capacityAndMode || m_shrMem->itemSize != uint32_t(itemSize))
            {
                release();
                return false;
            }
        }

        if (protectRW)
        {
            m_writeSem = new (std::nothrow) NamedSemaphore;
            if (!m_writeSem)
            {
                release();
                return false;
            }
            if (!formatRingMemName(nameBuf, sizeof(nameBuf), X265_SEMAPHORE_RINGMEM_WRITER_NAME, name, "ringmem writer semaphore name"))
            {
                release();
                return false;
            }
            if (!m_writeSem->create(nameBuf, itemCnt, itemCnt))
            {
                release();
                return false;
            }

            m_readSem = new (std::nothrow) NamedSemaphore;
            if (!m_readSem)
            {
                release();
                return false;
            }
            if (!formatRingMemName(nameBuf, sizeof(nameBuf), X265_SEMAPHORE_RINGMEM_READER_NAME, name, "ringmem reader semaphore name"))
            {
                release();
                return false;
            }
            if (!m_readSem->create(nameBuf, 0, itemCnt))
            {
                release();
                return false;
            }
        }

        if (newCreated)
        {
            m_shrMem->itemSize = uint32_t(itemSize);
            storeCursor(m_shrMem->capacityAndMode, capacityAndMode);
        }
        m_initialized = true;
        return true;
    }

    void RingMem::release()
    {
        m_initialized = false;
        if (m_readSem)
        {
            m_readSem->release();
            delete m_readSem;
            m_readSem = nullptr;
        }
        if (m_writeSem)
        {
            m_writeSem->release();
            delete m_writeSem;
            m_writeSem = nullptr;
        }
#ifdef _WIN32
        if (m_shrMem)
        {
            UnmapViewOfFile(m_shrMem);
            CloseHandle(m_handle);
            m_handle = nullptr;
        }
#else
        if (m_shrMem)
            munmap(m_shrMem, m_mappingSize);
        if (m_filepath)
        {
            unlink(m_filepath);
            std::free(m_filepath);
            m_filepath = nullptr;
        }
#endif
        m_shrMem = nullptr;
    }

    bool RingMem::readNext(void* dst, fnRWSharedData callback)
    {
        return dst && callback && transfer(1, true, dst, callback);
    }

    bool RingMem::writeData(void* data, fnRWSharedData callback)
    {
        return data && callback && transfer(1, false, data, callback);
    }

    bool RingMem::transfer(uint32_t count, bool reading, void* data, fnRWSharedData callback)
    {
        const uint32_t capacity = uint32_t(m_itemCnt);
        if (!m_initialized || count > capacity)
            return false;
        if (!count)
            return true;

        NamedSemaphore* takeSem = reading ? m_readSem : m_writeSem;
        NamedSemaphore* giveSem = reading ? m_writeSem : m_readSem;
        uint32_t taken = 0;
        if (takeSem)
        {
            while (taken < count && takeSem->take())
                ++taken;
            if (taken != count)
            {
                if (taken)
                    takeSem->give(taken);
                return false;
            }
        }

        uint32_t& local = reading ? m_shrMem->read : m_shrMem->write;
        uint32_t& peer = reading ? m_shrMem->write : m_shrMem->read;
        const uint32_t position = loadCursor(local);
        const uint32_t peerPosition = loadCursor(peer);
        // Wrap at a multiple of capacity to keep the slot sequence contiguous.
        const uint32_t period = (UINT32_MAX / capacity) * capacity;
        const uint32_t read = reading ? position : peerPosition;
        const uint32_t write = reading ? peerPosition : position;
        const uint32_t used = write >= read ? write - read : period - read + write;
        if (position >= period || peerPosition >= period || used > capacity ||
            count > (reading ? used : capacity - used))
        {
            if (taken)
                takeSem->give(taken);
            return false;
        }

        if (callback)
        {
            auto* slot = reinterpret_cast<uint8_t*>(m_shrMem + 1) + size_t(position % capacity) * m_itemSize;
            if (reading)
                callback(data, slot, m_itemSize);
            else
                callback(slot, data, m_itemSize);
        }
        // Each side publishes its cursor after completing the slot access.
        const uint32_t next = position >= period - count ? position - (period - count) : position + count;
        storeCursor(local, next);
        return !giveSem || giveSem->give(count);
    }
}
