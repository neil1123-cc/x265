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

#ifndef X265_RINGMEM_H
#define X265_RINGMEM_H

#include "common.h"
#include "threading.h"

#if _MSC_VER
#define snprintf _snprintf
#define strdup _strdup
#endif

namespace X265_NS {

#define MAX_SHR_NAME_LEN                         256

    class RingMem {
    public:
        RingMem();
        ~RingMem();
        RingMem(const RingMem&) = delete;
        RingMem& operator=(const RingMem&) = delete;

        bool skipRead(int32_t cnt);

        bool skipWrite(int32_t cnt);

        // One producer and one consumer may share the ring. Without semaphores,
        // reads on an empty ring and writes on a full ring fail immediately.
        bool init(int32_t itemSize, int32_t itemCnt, const char *name, bool protectRW = false);
        ///< finalize
        void release();

        using fnRWSharedData = void (*)(void *dst, void *src, int32_t size);

        ///< data read
        bool readNext(void* dst, fnRWSharedData callback);
        ///< data write
        bool writeData(void *data, fnRWSharedData callback);

    private:
        bool transfer(uint32_t count, bool reading, void* data, fnRWSharedData callback);

        bool    m_initialized;

        int32_t m_itemSize;
        int32_t m_itemCnt;
        size_t  m_mappingSize;
        struct ShrMemCtrl
        {
            uint32_t write;
            uint32_t read;
            uint32_t itemSize;
            uint32_t capacityAndMode;
        };

        ShrMemCtrl *m_shrMem;
#ifdef _WIN32
        void       *m_handle;
#else // _WIN32
        char       *m_filepath;
#endif // _WIN32

        ///< Semaphores
        NamedSemaphore *m_writeSem;
        NamedSemaphore *m_readSem;
    };
};

#endif // ifndef X265_RINGMEM_H
