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
 * dstore_vip_buffer.cpp
 *      VIP Buffer for B-tree non-leaf node caching.
 *      Provides a dedicated memory region that caches all non-leaf nodes
 *      with no eviction, no pin/unpin, and no LRU overhead.
 *
 * IDENTIFICATION
 *      src/buffer/dstore_vip_buffer.cpp
 *
 * ---------------------------------------------------------------------------------------
 */

#include "common/log/dstore_log.h"
#include "common/memory/dstore_mctx.h"
#include "buffer/dstore_vip_buffer.h"
#include "buffer/dstore_buf_mgr.h"
#include "framework/dstore_instance.h"

namespace DSTORE {

/* Global singleton */
VipBuffer* g_vipBuffer = nullptr;

/* Total memory allocated for VIP buffer: 2GB */
static constexpr uint64 VIP_BUFFER_TOTAL_SIZE = 2ULL * 1024 * 1024 * 1024;

/* Hash table capacity: 1M entries */
static constexpr uint32 VIP_HASH_TABLE_SIZE = 1024 * 1024;

/***
 *** Constructor / Destructor
 ***/

VipBuffer::VipBuffer()
    : m_rawMemory(nullptr),
      m_hashTable(nullptr),
      m_hashTableSize(0),
      m_bufferDescs(nullptr),
      m_bufferBlocks(nullptr),
      m_controllers(nullptr),
      m_totalSlots(0),
      m_nextFree(0),
      m_initialized(false)
{}

VipBuffer::~VipBuffer()
{
    if (m_initialized) {
        Destroy();
    }
}

/***
 *** Init and Destroy
 ***/

RetStatus VipBuffer::Init()
{
    const uint32 hashTableSize = VIP_HASH_TABLE_SIZE;
    const uint64 hashTableBytes = static_cast<uint64>(hashTableSize) * sizeof(VipHashEntry);

    /*
     * Calculate sizes for each region:
     *   [HashTable][BufferDesc array (aligned)][BufBlock array (aligned)][Controller array (aligned)]
     */
    const uint64 descAlignPad = DSTORE_CACHELINE_SIZE;
    const uint64 blockAlignPad = ALIGNOF_BUFFER;
    const uint64 ctrlAlignPad = DSTORE_CACHELINE_SIZE;

    /* We compute m_totalSlots from remaining space after hash table and alignment padding.
     * Let totalDataBytes = VIP_BUFFER_TOTAL_SIZE - hashTableBytes.
     * That must fit: descAlignPad + numSlots * sizeof(BufferDesc)
     *              + blockAlignPad + numSlots * BLCKSZ
     *              + ctrlAlignPad + numSlots * sizeof(BufferDescController)
     * Solving for numSlots:
     *   numSlots = (totalDataBytes - descAlignPad - blockAlignPad - ctrlAlignPad)
     *              / (sizeof(BufferDesc) + BLCKSZ + sizeof(BufferDescController))
     */
    const uint64 totalDataBytes = VIP_BUFFER_TOTAL_SIZE - hashTableBytes;
    const uint64 slotOverhead = static_cast<uint64>(sizeof(BufferDesc)) + BLCKSZ + sizeof(BufferDescController);
    const uint64 totalPadding = descAlignPad + blockAlignPad + ctrlAlignPad;

    StorageReleasePanic(totalDataBytes <= totalPadding, MODULE_BUFMGR,
        ErrMsg("VIP buffer: insufficient memory after hash table allocation"));

    const uint32 numSlots = static_cast<uint32>((totalDataBytes - totalPadding) / slotOverhead);

    /* Allocate the full 2GB memory block */
    m_rawMemory = static_cast<char *>(DstoreMemoryContextAllocHugeSize(g_dstoreCurrentMemoryContext, VIP_BUFFER_TOTAL_SIZE));
    if (m_rawMemory == nullptr) {
        ErrLog(DSTORE_ERROR, MODULE_BUFMGR, ErrMsg("VIP buffer: failed to allocate %lu bytes", VIP_BUFFER_TOTAL_SIZE));
        return DSTORE_FAIL;
    }

    /* Zero the entire memory region */
    errno_t rc = memset_s(m_rawMemory, VIP_BUFFER_TOTAL_SIZE, 0, VIP_BUFFER_TOTAL_SIZE);
    storage_securec_check_ss(rc);

    /* Layout: [HashTable][BufferDesc array (TYPEALIGN DSTORE_CACHELINE_SIZE)]
     *         [BufBlock array (TYPEALIGN ALIGNOF_BUFFER)]
     *         [Controller array (TYPEALIGN DSTORE_CACHELINE_SIZE)]
     */
    char *currentPtr = m_rawMemory;

    /* Hash table region */
    m_hashTable = reinterpret_cast<VipHashEntry *>(currentPtr);
    m_hashTableSize = hashTableSize;
    currentPtr += hashTableBytes;

    /* BufferDesc array region, aligned to cache line */
    m_bufferDescs = reinterpret_cast<BufferDesc *>(TYPEALIGN(DSTORE_CACHELINE_SIZE, currentPtr));
    currentPtr = reinterpret_cast<char *>(m_bufferDescs + numSlots);

    /* Buffer blocks region, aligned to ALIGNOF_BUFFER */
    m_bufferBlocks = reinterpret_cast<char *>(TYPEALIGN(ALIGNOF_BUFFER, currentPtr));
    currentPtr = m_bufferBlocks + static_cast<uint64>(numSlots) * BLCKSZ;

    /* Controller array region, aligned to cache line */
    m_controllers = reinterpret_cast<BufferDescController *>(TYPEALIGN(DSTORE_CACHELINE_SIZE, currentPtr));

    m_totalSlots = numSlots;
    m_nextFree.store(0, std::memory_order_release);
    m_initialized = true;

    ErrLog(DSTORE_DEBUG1, MODULE_BUFMGR,
        ErrMsg("VIP buffer initialized: hashTable=%u entries, totalSlots=%u, totalSize=%lu bytes",
               m_hashTableSize, m_totalSlots, VIP_BUFFER_TOTAL_SIZE));

    return DSTORE_SUCC;
}

void VipBuffer::Destroy()
{
    if (!m_initialized) {
        return;
    }

    DstorePfreeExt(m_rawMemory);

    m_hashTable = nullptr;
    m_hashTableSize = 0;
    m_bufferDescs = nullptr;
    m_bufferBlocks = nullptr;
    m_controllers = nullptr;
    m_totalSlots = 0;
    m_nextFree.store(0, std::memory_order_release);
    m_initialized = false;
}

/***
 *** HashTable operations
 ***/

uint32 VipBuffer::HashPageId(PageId pageId) const
{
    uint32 hash = static_cast<uint32>(pageId.m_fileId) * 31 + pageId.m_blockId;
    hash ^= (hash >> 16);
    return hash;
}

BufferDesc* VipBuffer::HashTableLookup(PageId pageId)
{
    uint32 startIndex = HashPageId(pageId) % m_hashTableSize;

    for (uint32 i = 0; i < m_hashTableSize; i++) {
        uint32 slotIdx = (startIndex + i) % m_hashTableSize;
        VipHashEntry &entry = m_hashTable[slotIdx];

        if (!entry.occupied) {
            /* Empty slot: page not in table */
            return nullptr;
        }

        if (entry.pageId == pageId) {
            return entry.desc;
        }
        /* Collision: continue linear probing */
    }

    /* Table is full and key not found */
    return nullptr;
}

bool VipBuffer::HashTableInsertCAS(PageId pageId, BufferDesc* desc)
{
    uint32 startIndex = HashPageId(pageId) % m_hashTableSize;

    for (uint32 i = 0; i < m_hashTableSize; i++) {
        uint32 slotIdx = (startIndex + i) % m_hashTableSize;
        VipHashEntry &entry = m_hashTable[slotIdx];

        /* Check if this pageId already exists */
        if (entry.occupied && entry.pageId == pageId) {
            /* Another thread already inserted this page */
            return false;
        }

        if (!entry.occupied) {
            /* Try to claim this slot with CAS on the occupied field */
            bool expected = false;
            bool success = __atomic_compare_exchange_n(&entry.occupied, &expected, true,
                                                        false, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST);
            if (success) {
                /* We won the race: fill in the entry */
                entry.pageId = pageId;
                entry.desc = desc;
                return true;
            }
            /* CAS failed: another thread claimed this slot, re-check it */
            if (entry.pageId == pageId) {
                return false;
            }
            /* Different key, continue probing */
        }
    }

    /* Hash table is full */
    ErrLog(DSTORE_ERROR, MODULE_BUFMGR,
        ErrMsg("VIP buffer hash table is full, cannot insert pageId (%hu, %u)",
               pageId.m_fileId, pageId.m_blockId));
    return false;
}

/***
 *** AllocSlot
 ***/

BufferDesc* VipBuffer::AllocSlot()
{
    uint32 slotIndex = m_nextFree.fetch_add(1, std::memory_order_acquire);

    StorageReleasePanic(slotIndex >= m_totalSlots, MODULE_BUFMGR,
        ErrMsg("VIP buffer: out of free slots, slotIndex=%u, totalSlots=%u", slotIndex, m_totalSlots));

    BufferDesc *desc = &m_bufferDescs[slotIndex];
    BufBlock block = &m_bufferBlocks[static_cast<uint64>(slotIndex) * BLCKSZ];
    BufferDescController *controller = &m_controllers[slotIndex];

    controller->InitController();
    desc->InitBufferDesc(block, controller);

    return desc;
}

/***
 *** IsVipBufferDesc + GetAllocatedCount
 ***/

bool VipBuffer::IsVipBufferDesc(BufferDesc* desc) const
{
    if (desc == nullptr) {
        return false;
    }

    const BufferDesc *begin = &m_bufferDescs[0];
    const BufferDesc *end = &m_bufferDescs[m_totalSlots];

    return (desc >= begin && desc < end);
}

uint32 VipBuffer::GetAllocatedCount() const
{
    uint32 nextFree = m_nextFree.load(std::memory_order_acquire);
    return (nextFree < m_totalSlots) ? nextFree : m_totalSlots;
}

/***
 *** Read + ReadPageFromDisk + FlushAllDirtyPages
 ***/

BufferDesc* VipBuffer::Read(PdbId pdbId, PageId pageId)
{
    /* Step 1: Lookup in hash table */
    BufferDesc *desc = HashTableLookup(pageId);
    if (desc != nullptr) {
        /* Page is cached: spin-wait until BUF_VALID is set (IO may be in progress) */
        while (!(GsAtomicReadU64(&desc->state) & Buffer::BUF_VALID)) {
            /* Spin briefly */
        }
        return desc;
    }

    /* Step 2: Allocate a new slot */
    desc = AllocSlot();

    /* Set the buffer tag */
    BufferTag tag(pdbId, pageId);
    desc->bufTag = tag;

    /* Mark IO in progress and tag valid */
    GsAtomicFetchOrU64(&desc->state, Buffer::BUF_IO_IN_PROGRESS | Buffer::BUF_TAG_VALID);

    /* Step 3: Try to insert into hash table */
    bool inserted = HashTableInsertCAS(pageId, desc);
    if (!inserted) {
        /* Another thread won the race. Look up the winning entry. */
        /* Clear the flags we set on our allocated desc since we won't use it for this page */
        GsAtomicWriteU64(&desc->state, 0);
        desc->bufTag.SetInvalid();

        BufferDesc *winnerDesc = HashTableLookup(pageId);
        StorageReleasePanic(winnerDesc == nullptr, MODULE_BUFMGR,
            ErrMsg("VIP buffer: CAS failed but lookup returned null for pageId (%hu, %u)",
                   pageId.m_fileId, pageId.m_blockId));

        /* Spin-wait until the winner finishes IO */
        while (!(GsAtomicReadU64(&winnerDesc->state) & Buffer::BUF_VALID)) {
            /* Spin briefly */
        }
        return winnerDesc;
    }

    /* Step 4: We won the CAS. Read the page from disk into our buffer block. */
    RetStatus ret = ReadPageFromDisk(pdbId, pageId, desc->bufBlock);
    if (ret != DSTORE_SUCC) {
        ErrLog(DSTORE_ERROR, MODULE_BUFMGR,
            ErrMsg("VIP buffer: failed to read page (%hu, %u) from disk",
                   pageId.m_fileId, pageId.m_blockId));
        return INVALID_BUFFER_DESC;
    }

    /* Clear IO_IN_PROGRESS and set BUF_VALID */
    uint64 currentState = GsAtomicReadU64(&desc->state);
    currentState &= ~Buffer::BUF_IO_IN_PROGRESS;
    currentState |= Buffer::BUF_VALID;
    GsAtomicWriteU64(&desc->state, currentState);

    return desc;
}

RetStatus VipBuffer::ReadPageFromDisk(PdbId pdbId, PageId pageId, BufBlock block)
{
    /*
     * Read the page through the normal buffer manager, copy content to VIP block,
     * then release the temporary buffer.
     */
    BufMgrInterface *bufMgr = g_storageInstance->GetBufferMgr();
    StorageReleasePanic(bufMgr == nullptr, MODULE_BUFMGR,
        ErrMsg("VIP buffer: g_storageInstance->GetBufferMgr() returned null"));

    BufferDesc *tempBufDesc = bufMgr->Read(pdbId, pageId, LW_SHARED);
    StorageReleasePanic(tempBufDesc == nullptr, MODULE_BUFMGR,
        ErrMsg("VIP buffer: failed to read page (%hu, %u) from buffer manager",
               pageId.m_fileId, pageId.m_blockId));

    /* Copy the page content from temp buffer to VIP buffer block */
    errno_t rc = memcpy_s(block, BLCKSZ, tempBufDesc->bufBlock, BLCKSZ);
    storage_securec_check_ss(rc);

    /* Unlock and release the temp buffer */
    bufMgr->UnlockAndRelease(tempBufDesc);

    return DSTORE_SUCC;
}

RetStatus VipBuffer::FlushAllDirtyPages()
{
    uint32 count = GetAllocatedCount();

    for (uint32 i = 0; i < count; i++) {
        BufferDesc *desc = &m_bufferDescs[i];
        uint64 bufState = GsAtomicReadU64(&desc->state);

        if ((bufState & Buffer::BUF_VALID) && (bufState & Buffer::BUF_CONTENT_DIRTY)) {
            ErrLog(DSTORE_DEBUG1, MODULE_BUFMGR,
                ErrMsg("VIP buffer: dirty page found at slot %u, pageId (%hu, %u) - flush not yet implemented",
                       i, desc->bufTag.pageId.m_fileId, desc->bufTag.pageId.m_blockId));
            /* Actual write-back to disk is TODO for a future phase */
        }
    }

    return DSTORE_SUCC;
}

} /* namespace DSTORE */
