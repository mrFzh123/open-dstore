/*
 * Copyright (C) 2026 Huawei Technologies Co.,Ltd.
 *
 * dstore is free software; you can redistribute it and/or modify it
 * under the terms of the GNU General Public License as published by
 * the Free Software Foundation; either version 2 of the License, or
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
 * dstore_btree.h
 *
 * IDENTIFICATION
 *        dstore/include/index/dstore_btree.h
 *
 * ---------------------------------------------------------------------------------------
 */

#ifndef SRC_GAUSSKERNEL_INCLUDE_INDEX_DSTORE_BTREE_H
#define SRC_GAUSSKERNEL_INCLUDE_INDEX_DSTORE_BTREE_H

#include "common/log/dstore_log.h"
#include "systable/systable_relation.h"
#include "index/dstore_scankey.h"
#include "tablespace/dstore_tablespace.h"
#include "tablespace/dstore_index_normal_segment.h"
#include "page/dstore_index_page.h"
#include "wal/dstore_wal_write_context.h"
#include "framework/dstore_instance.h"
#include "errorcode/dstore_index_error_code.h"
#include "lock/dstore_s_lock.h"

#ifdef UT
#define private public
#define protected public
#endif

namespace DSTORE {

/*
 * BtrOverlayNode: overlay cache node mirroring a single B-tree internal node.
 * Stores a VIP page data copy (BtrPage*) allocated from BtreeStorageMgr's memory context.
 * VIP pages are immune to buffer pool eviction — no staleness or TOCTOU issues.
 * Children are indexed by offset number, matching pivot tuple ordering in the real page.
 *
 * Layout: [pageType][m_childCount][padding][vipPage][vipPageId][child[0]]...[child[N-1]]
 * Allocated as a single contiguous block via DstoreMemoryContextAlloc.
 */
struct BtrOverlayNode {
    BtrPageType pageType;              // INTERNAL_PAGE or LEAF_PAGE
    uint16 m_childCount;               // Number of child slots (0 for leaf)
    BtrPage *vipPage;                  // VIP page data copy (never evicted). nullptr if not populated.
    PageId vipPageId;                  // PageId corresponding to vipPage.

    // Variable-size array: child[i] corresponds to the (i+1)-th pivot tuple's downlink.
    // nullptr means not yet populated (lazy). Empty for leaf nodes.
    std::atomic<BtrOverlayNode *> child[];

    // Allocate a new overlay node with the given page type and `numChildSlots` slots.
    // If ctx is provided, allocates from that context; otherwise uses DstorePalloc.
    static BtrOverlayNode *Allocate(BtrPageType type, uint16 numChildSlots, DstoreMemoryContext ctx = nullptr)
    {
        // Use offsetof to account for compiler-inserted padding between struct members.
        // Manual field-by-field sizeof sum misses padding after m_childCount (2 bytes on 64-bit).
        size_t totalSize = offsetof(BtrOverlayNode, child) +
                           numChildSlots * sizeof(std::atomic<BtrOverlayNode *>);
        void *mem = ctx ? DstoreMemoryContextAlloc(ctx, totalSize) : DstorePalloc(totalSize);
        if (STORAGE_VAR_NULL(mem)) {
            storage_set_error(INDEX_ERROR_MEMORY_ALLOC);
            return nullptr;
        }
        BtrOverlayNode *node = static_cast<BtrOverlayNode *>(mem);
        node->pageType = type;
        node->m_childCount = numChildSlots;
        node->vipPage = nullptr;
        node->vipPageId = INVALID_PAGE_ID;
        for (uint16 i = 0; i < numChildSlots; ++i) {
            (void)new (&node->child[i]) std::atomic<BtrOverlayNode *>(nullptr);
        }
        return node;
    }

    // Set child at index `off` (1-based offset number).
    inline void SetChild(uint16 off, BtrOverlayNode *childNode)
    {
        child[off - 1].store(childNode, std::memory_order_relaxed);
    }

    // Get child at index `off` (1-based). Returns nullptr if not yet populated.
    inline BtrOverlayNode *GetChild(uint16 off) const
    {
        return child[off - 1].load(std::memory_order_acquire);
    }

    // VIP page accessors
    inline bool HasVipPage() const { return vipPage != nullptr; }
    inline BtrPage *GetVipPage() const { return vipPage; }
    inline PageId GetVipPageId() const { return vipPageId; }

    // Returns true if this overlay node represents a leaf page.
    inline bool IsLeaf() const
    {
        return pageType == BtrPageType::LEAF_PAGE;
    }
};

// Global GUC: enable/disable the B-tree overlay cache (internal + leaf nodes).
// Default: true. When false, all overlay operations become no-ops.
extern bool g_btreeInternalOverlayCache;

constexpr int PERCENTAGE_DIVIDER = 100;
/* Index options */
constexpr int16 INDEX_OPTION_DESC = 0x0001;             /* values are in reverse order */
constexpr int16 INDEX_OPTION_NULLS_FIRST = 0x0002;      /* NULLs are first instead of last */
/* Scan key flag: 16-31 bits. the upper 16 bits are conrresponding to index options (indoption[]) */

/* If an index tuple fail to match the scankey, the flag means it can stop the forward scan. */
constexpr uint32 SCANKEY_STOP_FORWARD = 0x00010000;
/* If an index tuple fail to match the scankey, the flag means it can stop the backward scan. */
constexpr uint32 SCANKEY_STOP_BACKWARD = 0x00020000;
/* scan key flag is uint32 while index option is int16, need to shift and clear the above bits first */
constexpr int16 SCANKEY_INDEX_OPTION_SHIFT = 24;
/* Is index rank desc? */
constexpr uint32 SCANKEY_DESC = INDEX_OPTION_DESC << SCANKEY_INDEX_OPTION_SHIFT;
/* Is Nulls rank first in index? */
constexpr uint32 SCANKEY_NULLS_FIRST = INDEX_OPTION_NULLS_FIRST << SCANKEY_INDEX_OPTION_SHIFT;
using StrategyNumber = uint16;

#define BTREEINT4CMP   351
#define BTREEINT8CMP   842
#define BTREEINT48CMP  2188
#define BTREEINT84CMP  2189

struct BtrStackData {
    ItemPointerData      currItem;
    struct BtrStackData *parentStack;

    static BtrStackData *SaveNewStack(const PageId currPageId, OffsetNumber currOffset, BtrStackData *higherLevelStack)
    {
        BtrStackData *newStack = static_cast<BtrStackData *>(DstorePalloc(sizeof(BtrStackData)));
        if (unlikely(newStack == nullptr)) {
            ErrLog(DSTORE_ERROR, MODULE_INDEX, ErrMsg("DstorePalloc fail when SaveNewStack."));
            storage_set_error(INDEX_ERROR_MEMORY_ALLOC);
            return nullptr;
        }
        newStack->currItem.SetPageId(currPageId);
        newStack->currItem.SetOffset(currOffset);
        newStack->parentStack = higherLevelStack;
        return newStack;
    }
};
using BtrStack = BtrStackData *;

struct BtrScanKeyValues {
    bool        cmpFastFlag;
    ItemPointerData heapCtid;                     /* tiebreaker for scankeys */
    uint16      keySize;                      /* Size of scankeys array */
    void       *values;                       /* all pass by value data */
    Datum       fastKeys[INDEX_MAX_KEY_NUM];
    ScanKeyData scankeys[INDEX_MAX_KEY_NUM];     /* Scankey are used to descend the tree */
    Oid         tableOid;                      /* partition oid for global pratition index */

    inline void Init()
    {
        cmpFastFlag = true;
        heapCtid = INVALID_ITEM_POINTER;
        keySize = 0;
        values = 0;
        tableOid = DSTORE_INVALID_OID;
        /* fastKeys and scankeys are not initialized here, which is protect by keySize */
    }
};

/* Help structure for gather all the info for one page */
struct BtreePagePayload;

class BtreeStorageMgr : public BaseObject {
    friend class OverlayReadGuard;
public:
    explicit BtreeStorageMgr(PdbId pdbId, const int fillFactor, const RelationPersistence persistenceMethod);
    ~BtreeStorageMgr();

    bool IsBtrSmgrValid(BufMgrInterface *bufMgr, Xid *createdXid);
    static RetStatus InitBtrRecyclePartition(IndexSegment *segment, BufMgrInterface *bufMgr, Xid createdXid);

    RetStatus Init(const PageId segmentId, TablespaceId tablespaceId, DstoreMemoryContext context);

    BtrMeta *GetBtrMeta(LWLockMode access, BufferDesc **desc);

    RetStatus GetNewPage(BtreePagePayload &payload, uint8 tdcount = 0, Xid checkingXid = INVALID_XID);

    RetStatus PutIntoRecycleQueue(const RecyclablePage recyclablePage);
    RetStatus PutIntoFreeQueue(const PageId pageId);
    RetStatus GetFromRecycleQueue(PageId &recyclablePageId, CommitSeqNo minCsn, uint64 *numSkippedPage = nullptr);
    PageId GetFromFreeQueue(Xid checkingXid = INVALID_XID);
    RetStatus GetSlotFromFreeQueue(FreeQueueSlot &slot, const PageId emptyPage);
    RetStatus WriteSlotToFreeQueue(const FreeQueueSlot slot, const PageId emptyPage);

    inline PageId GetSegMetaPageId() const
    {
        return m_segMetaPageId;
    }
    inline PageId GetBtrMetaPageId() const
    {
        return m_btrMetaPageId;
    }
    inline TablespaceId GetTablespaceId() const
    {
        return m_segment->GetTablespaceId();
    }
    inline uint64 GetIndexBlockCount() const
    {
        return m_segment->GetDataBlockCount();
    }
    inline PageId GetLastInsertionPageId() const
    {
        return m_lastInsertionPageId;
    }
    inline void SetLastInsertionPageId(const PageId pageId)
    {
        m_lastInsertionPageId = pageId;
    }
    /* ---- m_btrMetaCache accessors (SeqLock-protected) ---- */

    inline bool HasMetaCache() const
    {
        return m_btrMetaCache != nullptr && (m_metaCacheSeq.load(std::memory_order_acquire) & 1) == 0;
    }
    inline PageId GetRootPageIdFromMetaCache() const
    {
        BtrMeta snapshot;
        if (!ReadMetaCacheSeqLock(snapshot)) {
            return INVALID_PAGE_ID;
        }
        return snapshot.GetRootPageId();
    }
    inline BufferDesc *GetLowestSinglePageDescFromCache() const
    {
        return m_lowestSingleDescCache;
    }
    inline PageId GetLowestSinglePageIdFromMetaCache() const
    {
        BtrMeta snapshot;
        if (!ReadMetaCacheSeqLock(snapshot)) {
            return INVALID_PAGE_ID;
        }
        return snapshot.GetLowestSinglePage();
    }
    inline uint32 GetRootLevelFromMetaCache() const
    {
        BtrMeta snapshot;
        if (!ReadMetaCacheSeqLock(snapshot)) {
            return BTREE_HIGHEST_LEVEL;
        }
        return snapshot.GetRootLevel();
    }
    inline uint32 GetLowestSingleLevelFromMetaCache() const
    {
        BtrMeta snapshot;
        if (!ReadMetaCacheSeqLock(snapshot)) {
            return BTREE_HIGHEST_LEVEL;
        }
        return snapshot.GetLowestSinglePageLevel();
    }
    inline RetStatus SetMetaCache(BtrMeta *btrMeta)
    {
        if (m_btrMetaCache == nullptr) {
            /* First-time allocation — no concurrent readers yet */
            if (STORAGE_VAR_NULL(m_ctx)) {
                storage_set_error(INDEX_ERROR_MEMORY_ALLOC);
                ErrLog(DSTORE_ERROR, MODULE_INDEX, ErrMsg("SetMetaCache m_ctx is nullptr."));
                return DSTORE_FAIL;
            }
            m_btrMetaCache = static_cast<BtrMeta *>(DstoreMemoryContextAlloc(m_ctx, sizeof(BtrMeta)));
            if (STORAGE_VAR_NULL(m_btrMetaCache)) {
                storage_set_error(INDEX_ERROR_MEMORY_ALLOC);
                ErrLog(DSTORE_ERROR, MODULE_INDEX, ErrMsg("Failed to allocate size %lu.", sizeof(BtrMeta)));
                return DSTORE_FAIL;
            }
            error_t rc = memcpy_s(m_btrMetaCache, sizeof(BtrMeta), btrMeta, sizeof(BtrMeta));
            storage_securec_check(rc, "\0", "\0");
            std::atomic_thread_fence(std::memory_order_release);
            m_metaCacheSeq.store(2, std::memory_order_release);
            return DSTORE_SUCC;
        }
        /* In-place update under SeqLock — pointer stays stable */
        m_metaCacheSeq.fetch_add(1, std::memory_order_release);
        std::atomic_thread_fence(std::memory_order_release);
        error_t rc = memcpy_s(m_btrMetaCache, sizeof(BtrMeta), btrMeta, sizeof(BtrMeta));
        storage_securec_check(rc, "\0", "\0");
        std::atomic_thread_fence(std::memory_order_release);
        m_metaCacheSeq.fetch_add(1, std::memory_order_release);
        return DSTORE_SUCC;
    }
    inline void UpdateLowestSinglePageCache(BufferDesc *bufDesc)
    {
        m_lowestSingleDescCache = bufDesc;
    }
    inline void ReleaseLowestSinglePageCache()
    {
        m_lowestSingleDescCache = nullptr;
    }
    inline void ReleaseMetaCache() noexcept
    {
        if (m_btrMetaCache == nullptr) {
            return;
        }
        /* Mark invalid — do NOT free memory (reused by next SetMetaCache) */
        m_metaCacheSeq.store(1, std::memory_order_release);
    }
    inline void DestroyMetaCache() noexcept
    {
        /* Only called from destructor — no concurrent access */
        if (m_btrMetaCache == nullptr) {
            return;
        }
        DstorePfree(m_btrMetaCache);
        m_btrMetaCache = nullptr;
        m_metaCacheSeq.store(0, std::memory_order_relaxed);
    }
#ifdef UT
    inline void SetMetaCacheLowestSinglePageId(PageId pageId)
    {
        m_btrMetaCache->lowestSinglePage = pageId;
    }
#endif
    inline int GetFillFactor() const
    {
        return m_fillFactor;
    }
    inline void SetFillFactor(int fillFactor)
    {
        m_fillFactor = fillFactor;
    }
    inline RelationPersistence GetPersistenceMethod() const
    {
        return m_persistenceMethod;
    }
    inline bool IsGlobalTempIndex() const
    {
        return m_persistenceMethod == SYS_RELPERSISTENCE_GLOBAL_TEMP;
    }
    inline IndexSegment* GetSegment()
    {
        return m_segment;
    }

    inline void SetBuildingXid(Xid creatingXid)
    {
        StorageAssert(m_btrMetaCache == nullptr);
        m_buildingXid = creatingXid;
    }

    inline Xid GetMetaCreateXid()
    {
        if (unlikely(m_buildingXid != INVALID_XID)) {
            return m_buildingXid;
        }
        /* Try single SeqLock read attempt */
        if (m_btrMetaCache != nullptr) {
            uint64_t seq1 = m_metaCacheSeq.load(std::memory_order_acquire);
            if ((seq1 & 1) == 0) {
                Xid cachedXid = m_btrMetaCache->GetCreateXid();
                std::atomic_thread_fence(std::memory_order_acquire);
                uint64_t seq2 = m_metaCacheSeq.load(std::memory_order_acquire);
                if (seq1 == seq2) {
                    return cachedXid;
                }
            }
        }
        /* Cache empty, invalidated, or write in progress — fall back to disk */
        ErrLog(DSTORE_ERROR, MODULE_INDEX,
            ErrMsg("m_btrMetaCache null metaPageId(%hu, %u)", m_segMetaPageId.m_fileId, m_segMetaPageId.m_blockId));
        BufferDesc *btrMetaBuf = INVALID_BUFFER_DESC;
        BtrMeta *btrMeta = GetBtrMeta(LW_SHARED, &btrMetaBuf);
        StorageReleasePanic(btrMeta == nullptr, MODULE_INDEX, ErrMsg("Can not get btrMeta when GetMetaCreateXid."));
        Xid metaCreateXid = btrMeta->GetCreateXid();
        /* We don't care if meta cache set successful or not for now. */
        (void)SetMetaCache(btrMeta);
        BufMgrInterface *bufMgr =
            IsGlobalTempIndex() ? thrd->GetTmpLocalBufMgr() : g_storageInstance->GetBufferMgr();
        bufMgr->UnlockAndRelease(btrMetaBuf);
        PrintBackTrace();
        return metaCreateXid;
    }

    /* Overlay cache: root pointer with lock-free access.
     * Persists across BtreeScan instances for the same index. */
    BtrOverlayNode *GetRootOverlay() const
    {
        return m_rootOverlay.load(std::memory_order_acquire);
    }

    bool TryInstallRootOverlay(BtrOverlayNode *&expected, BtrOverlayNode *desired)
    {
        return m_rootOverlay.compare_exchange_strong(
            expected, desired, std::memory_order_acq_rel, std::memory_order_acquire);
    }

    void OverlayTeardown();

    /* Overlay reader accounting — called by OverlayReadGuard */
    inline void EnterOverlayRead()
    {
        m_overlayActiveReaders.fetch_add(1, std::memory_order_acquire);
    }
    inline void ExitOverlayRead()
    {
        m_overlayActiveReaders.fetch_sub(1, std::memory_order_release);
    }
    /* Spin until all active overlay readers finish — called by writers before freeing nodes */
    void WaitOverlayReadersDrain();

    DstoreMemoryContext GetMemoryContext() const { return m_ctx; }

    void RecordBtreeOperInLevel(BtreeOperType type, uint32 level);

#ifdef DSTORE_COLLECT_INDEX_RECYCLE_INFO
    void SetRecycleFailReason(BtrPageRecycleFailReason recycleFailReasonCode);
#endif

    IndexSegment         *m_segment;
    PageId                m_segMetaPageId;
    BufferDesc           *m_lowestSingleDescCache;
    PdbId   m_pdbId;
protected:
    BtreeStorageMgr(const BtreeStorageMgr &) = delete;
    BtreeStorageMgr &operator=(const BtreeStorageMgr &) = delete;
private:
    /* SeqLock read helper: snapshot m_btrMetaCache into outMeta.
     * Returns true if a consistent snapshot was obtained. */
    inline bool ReadMetaCacheSeqLock(BtrMeta &outMeta) const
    {
        if (m_btrMetaCache == nullptr) {
            return false;
        }
        for (int retry = 0; retry < 64; ++retry) {
            uint64_t seq1 = m_metaCacheSeq.load(std::memory_order_acquire);
            if ((seq1 & 1) != 0) {
                SpinDelay();
                continue;
            }
            error_t rc = memcpy_s(&outMeta, sizeof(BtrMeta), m_btrMetaCache, sizeof(BtrMeta));
            storage_securec_check(rc, "\0", "\0");
            std::atomic_thread_fence(std::memory_order_acquire);
            uint64_t seq2 = m_metaCacheSeq.load(std::memory_order_acquire);
            if (seq1 == seq2) {
                return true;
            }
        }
        return false;
    }

    PageId m_btrMetaPageId;
    PageId m_lastInsertionPageId;
    BtrMeta *m_btrMetaCache;
    std::atomic<uint64_t> m_metaCacheSeq{0};  /* SeqLock: even=stable, odd=writing/invalidated */
    int m_fillFactor;
    const RelationPersistence m_persistenceMethod;
    DstoreMemoryContext m_ctx;
    Xid m_buildingXid; /* Only used when btree is under building, or has no root. Btree does not have a valid
                        * BtreeMeta in these cases to support the CreatedXid getting */
    std::atomic<BtrOverlayNode *> m_rootOverlay{nullptr};
    std::atomic<uint32_t> m_overlayActiveReaders{0};  /* Active overlay traversal count */
};

/*
 * OverlayReadGuard: RAII guard for safe overlay tree traversal.
 * Increments active reader count on construction, decrements on destruction
 * (all exit paths including early returns). Ensures OverlayTeardown waits
 * for in-progress traversals to complete before freeing overlay nodes.
 */
class OverlayReadGuard {
public:
    explicit OverlayReadGuard(BtreeStorageMgr *smgr) : m_smgr(smgr)
    {
        if (m_smgr != nullptr) {
            m_smgr->EnterOverlayRead();
        }
    }
    ~OverlayReadGuard()
    {
        if (m_smgr != nullptr) {
            m_smgr->ExitOverlayRead();
        }
    }
    OverlayReadGuard(const OverlayReadGuard &) = delete;
    OverlayReadGuard &operator=(const OverlayReadGuard &) = delete;
    OverlayReadGuard(OverlayReadGuard &&other) noexcept : m_smgr(other.m_smgr)
    {
        other.m_smgr = nullptr;
    }
private:
    BtreeStorageMgr *m_smgr;
};

class Btree : public BaseObject {
public:
    Btree() = delete;
    explicit Btree(StorageRelation indexRel);
    Btree(StorageRelation indexRel, IndexInfo *indexInfo);
    Btree(StorageRelation indexRel, IndexInfo *indexInfo, ScanKey scanKeyInfo);
    virtual ~Btree();

    static BufferDesc *ReadAndCheckBtrPage(
        const PageId pageId, LWLockMode access, BufMgrInterface *bufMgr, PdbId pdbId, bool checkBtrPage = true);

    static IndexInfo *CopyIndexInfo(IndexInfo *oldInfo);

    /* Copy multiple ScanKeyData */
    static ScanKeyData *CopyScanKeys(ScanKeyData* scanKeys, uint16_t nKeys);

    static void DumpDamagedTuple(IndexTuple *tuple, BtrPage *page = nullptr,
                                 OffsetNumber offset = INVALID_ITEM_OFFSET_NUMBER);
    RetStatus GetFirstLeafPage(PageId &firstLeafPageId);

    inline BtreeStorageMgr *GetBtreeSmgr() const
    {
        return m_indexRel->btreeSmgr;
    }

    inline virtual PdbId GetPdbId()
    {
        return (m_indexRel != nullptr) ? m_indexRel->m_pdbId : INVALID_PDB_ID;
    }

    uint64                m_btrMagicNum;
    StorageRelation       m_indexRel;
    IndexInfo            *m_indexInfo;
    BtrScanKeyValues      m_scanKeyValues;

    // Recursively frees an overlay subtree. Called from BtreeStorageMgr::OverlayTeardown and CreateNewInternalRoot.
    static void FreeOverlayNode(BtrOverlayNode *node);

protected:
    void SetScanKeyWithVals(BtrScanKeyValues *scanKeyValues);

    BufferDesc *ReleaseOldGetNewBuf(BufferDesc *old, const PageId newPage, LWLockMode access, bool needCheck = true);

    IndexTuple *CreateTruncateInternalTuple(IndexTuple *left, IndexTuple *right, bool needTruncateHikey = true);
    int32 CompareKeyToTuple(BtrPage *btrPage, BtrPageLinkAndStatus *linkAndStatus, OffsetNumber offsetNumber,
                            bool isInternalPage);

    RetStatus GetRoot(BufferDesc **bufDesc, bool forUpdate);
    virtual RetStatus SearchBtree(BufferDesc **leafBuf, bool strictlyGreaterThanKey, bool forceUpdate,
                                  bool needWriteLock, bool needCheckCreatedXid);
    virtual RetStatus StepRightIfNeeded(BufferDesc **buf, LWLockMode access, bool strictlyGreaterThanKey,
                                        bool needCheckCreatedXid);

    void InitScanKey(ScanKey scanKeyInfo);
    bool UpdateScanKeyWithValues(IndexTuple *comparingKeyTuple);
    OffsetNumber BinarySearchOnPage(BtrPage *btrPage, bool strictlyGreaterThanKey = false);
    void GenerateAllocTdWal(BufferDesc *bufferDesc, TDAllocContext &tdContext);
    void GenerateRollbackTdWal(BufferDesc *bufferDesc, TDAllocContext &tdContext);

    bool IsGlobalIndex() const
    {
        return m_indexInfo->relKind == static_cast<char>(SYS_RELKIND_GLOBAL_INDEX);
    }

    bool NeedWal()
    {
        return (!(m_indexRel && GetBtreeSmgr() && GetBtreeSmgr()->IsGlobalTempIndex()));
    }

    BufMgrInterface      *m_bufMgr;

    // Populate a child overlay entry after successful disk read.
    RetStatus OverlayPopulateChild(BtrOverlayNode *parentOverlay, uint16 childOff, BufferDesc *childBuf);
    // Invalidate the overlay entry for a child that has been replaced (split/merge).
    void OverlayInvalidateChild(BufferDesc *parentBuf, const PageId oldChildPageId);

protected:
    // Pin/UnpinBuffer are used by BtreeScan for overlay-aware descent.
    void PinBuffer(BufferDesc *bufDesc)
    {
        if (unlikely(GetBtreeSmgr()->IsGlobalTempIndex())) {
            bufDesc->Pin<true>();
        } else {
            bufDesc->Pin<false>();
        }
    }
    void UnpinBuffer(BufferDesc *bufDesc)
    {
        if (unlikely(GetBtreeSmgr()->IsGlobalTempIndex())) {
            bufDesc->Unpin<true>();
        } else {
            bufDesc->Unpin<false>();
        }
    }

private:
    RetStatus GetRootFromMetaCache(BufferDesc **bufDesc);
    RetStatus CreateFirstNewRoot(BufferDesc *btrMetaBuf, BufferDesc **newRootBuf);
    void GenerateNewLeafRootWal(BufferDesc *leafRootBuf, BufferDesc *btrMetaBuf);

    int CompareNIntKeyWithoutNulls(IndexTuple *cmpTuple, int numCmpAtts);
    int CompareNKeys(IndexTuple *cmpTuple, int numCmpAtts);
};

/* Help structure for gather all the info for one page */
struct BtreePagePayload {
    PageId pageId;
    BufferDesc *buffDesc;
    BtrPage *page;
    BtrPageLinkAndStatus *linkAndStatus;

    BtreePagePayload() : pageId(INVALID_PAGE_ID), buffDesc(nullptr), page(nullptr), linkAndStatus(nullptr)
    {}

    inline BtrPageLinkAndStatus *GetLinkAndStatus()
    {
        return linkAndStatus;
    }

    inline BtrPage *GetPage()
    {
        return page;
    }

    inline BufferDesc *GetBuffDesc()
    {
        return buffDesc;
    }

    inline PageId GetPageId() const
    {
        return pageId;
    }

    inline RetStatus Init(PdbId pdbId, const PageId btrPageId, const LWLockMode mode, BufMgrInterface *bufMgr,
                     bool needCheckBtrPage = true)
    {
        BufferDesc *buf = Btree::ReadAndCheckBtrPage(btrPageId, mode, bufMgr, pdbId, needCheckBtrPage);
        if (STORAGE_VAR_NULL(buf)) {
            return DSTORE_FAIL;
        }
        InitByBuffDesc(buf);
        return DSTORE_SUCC;
    }

    inline void InitByBuffDesc(BufferDesc *srcBuffDesc)
    {
        if (unlikely(srcBuffDesc == INVALID_BUFFER_DESC)) {
            PrintBackTrace();
            ErrLog(DSTORE_PANIC, MODULE_INDEX, ErrMsg("srcBuffDesc is nullptr when InitByBuffDesc"));
            return;
        }
        buffDesc = srcBuffDesc;
        pageId = buffDesc->GetPageId();
        page = static_cast<BtrPage *>(buffDesc->GetPage());
        linkAndStatus = page->GetLinkAndStatus();
    }

    inline void Drop(BufMgrInterface *bufMgr, bool checkCrc = true)
    {
        if (buffDesc != INVALID_BUFFER_DESC) {
            bufMgr->UnlockAndRelease(
                buffDesc, checkCrc ? BufferPoolUnlockContentFlag() : BufferPoolUnlockContentFlag::DontCheckCrc());
        }
        pageId = INVALID_PAGE_ID;
        buffDesc = INVALID_BUFFER_DESC;
        page = nullptr;
        linkAndStatus = nullptr;
    }
};

}

#endif /* SRC_GAUSSKERNEL_INCLUDE_INDEX_STORAGE_BTREE_H */
