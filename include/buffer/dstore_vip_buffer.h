/*
 * Copyright (C) 2026 Huawei Technologies Co.,Ltd.
 *
 * dstore is free software; you can redistribute it and/or modify it
 * under the terms of the GNU General Public License as published by the
 * Free Software Foundation; either version 2 of the License, or
 * (at your option) any later version.
 *
 * dstore is distributed in the hope that it will be useful, but
 * WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License
 * along with this program. if not, see <https://www.gnu.org/licenses/>.
 *
 * ---------------------------------------------------------------------------------------
 *
 * dstore_vip_buffer.h
 *      VIP Buffer for B-tree non-leaf node caching.
 *      Provides a dedicated memory region that caches all non-leaf nodes
 *      with no eviction, no pin/unpin, and no LRU overhead.
 *
 * IDENTIFICATION
 *      include/buffer/dstore_vip_buffer.h
 *
 * ---------------------------------------------------------------------------------------
 */

#ifndef DSTORE_VIP_BUFFER_H
#define DSTORE_VIP_BUFFER_H

#include "buffer/dstore_buf.h"
#include "buffer/dstore_buf_memchunk.h"

namespace DSTORE {

/*
 * VIP HashTable entry: maps PageId -> BufferDesc*
 * Used for lock-free lookup of cached non-leaf pages.
 */
struct VipHashEntry {
    PageId      pageId;    /* key: page identifier */
    BufferDesc* desc;      /* value: pointer to BufferDesc in VIP memory */
    bool        occupied;  /* whether this slot is in use */
};

/*
 * VIP Buffer: dedicated memory region for B-tree non-leaf nodes.
 *
 * Pre-allocated at startup (2GB), never evicts pages.
 * No pin/unpin, no LRU management, no hashtable with partition locks.
 * Uses a lock-free linear-probing hash table for page lookup.
 */
class VipBuffer : public BaseObject {
public:
    VipBuffer();
    ~VipBuffer();

    /* Allocate 2GB memory and initialize layout */
    RetStatus Init();

    /* Release all memory */
    void Destroy();

    /* Core read: lookup in hash table, load from disk if not cached */
    BufferDesc* Read(PdbId pdbId, PageId pageId);

    /* Allocate a free slot (used during B-tree split for new internal pages) */
    BufferDesc* AllocSlot();

    /* Insert page mapping into hash table using CAS.
     * Returns true if this thread won the race, false if another thread inserted first. */
    bool HashTableInsertCAS(PageId pageId, BufferDesc* desc);

    /* Lookup page in hash table (lock-free read) */
    BufferDesc* HashTableLookup(PageId pageId);

    /* Check if a BufferDesc belongs to this VIP buffer */
    bool IsVipBufferDesc(BufferDesc* desc) const;

    /* Flush all dirty pages to disk (called during shutdown) */
    RetStatus FlushAllDirtyPages();

    /* Get total number of allocated slots */
    uint32 GetAllocatedCount() const;

private:
    /* Hash function for PageId */
    uint32 HashPageId(PageId pageId) const;

    /* Read a page from disk into the given buffer block */
    RetStatus ReadPageFromDisk(PdbId pdbId, PageId pageId, BufBlock block);

    char*                 m_rawMemory;       /* 2GB contiguous memory start */
    VipHashEntry*         m_hashTable;       /* hash table for page_id -> desc mapping */
    uint32                m_hashTableSize;   /* hash table capacity (1M entries) */
    BufferDesc*           m_bufferDescs;     /* BufferDesc array */
    char*                 m_bufferBlocks;    /* page data start (BufBlock = char*) */
    BufferDescController* m_controllers;     /* controller array */
    uint32                m_totalSlots;      /* total number of buffer slots */
    std::atomic<uint32>   m_nextFree;        /* next free slot index (atomic) */
    bool                  m_initialized;     /* whether Init() has been called */
};

/* Global singleton */
extern VipBuffer* g_vipBuffer;

} /* namespace DSTORE */

#endif /* DSTORE_VIP_BUFFER_H */
