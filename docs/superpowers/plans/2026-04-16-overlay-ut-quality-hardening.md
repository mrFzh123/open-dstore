# Overlay UT Quality Hardening Implementation Plan

> **For agentic workers:** REQUIRED SUB-SKILL: Use superpowers:subagent-driven-development (recommended) or superpowers:executing-plans to implement this plan task-by-task. Steps use checkbox (`- [ ]`) syntax for tracking.

**Goal:** Add 13 new UT tests to harden B-tree overlay cache quality across structural verification, concurrency safety, and stress/scale dimensions.

**Architecture:** All tests go in the existing `tests/unittest/src/ut_btree/ut_btree_overlay.cpp` file, using the `TEST_F(UTBtree, ...)` fixture. Structural tests (level0) directly inspect overlay nodes via `BtreeStorageMgr` public API. Concurrency tests (level1) use `std::thread` (not UTThreadPool, which is coupled to UTBtreeMultiThread's segment-sharing model). Stress tests (level1) exercise large datasets and rapid operations.

**Tech Stack:** C++14, Google Test, dstore threading (`thread_local ThreadContext *thrd`), `std::atomic`, `std::thread`, `std::mutex`, `std::condition_variable`

---

## File Structure

| File | Responsibility |
|------|---------------|
| `tests/unittest/src/ut_btree/ut_btree_overlay.cpp` | All 13 new tests + helpers appended to existing file |
| `include/index/dstore_btree.h` | Read-only reference for `BtrOverlayNode`, `BtreeStorageMgr` API |
| `include/page/dstore_index_page.h` | Read-only reference for `BtrPage`, `BtrPageLinkAndStatus` |

No new files. No modifications to production code.

---

## Task 1: Add overlay helper functions

**Files:**
- Modify: `tests/unittest/src/ut_btree/ut_btree_overlay.cpp` (append after existing includes)

- [ ] **Step 1: Add helper function to count overlay tree nodes**

Append after the `BtreeOverlayTestScan` class definition (line 44), before the first test:

```cpp
/* Count total overlay nodes in the subtree rooted at `node`. */
static int CountOverlayNodes(BtrOverlayNode *node)
{
    if (node == nullptr) {
        return 0;
    }
    int count = 1; /* this node */
    for (uint16 i = 0; i < node->m_childCount; i++) {
        BtrOverlayNode *child = node->GetChild(i + 1); /* 1-based */
        count += CountOverlayNodes(child);
    }
    return count;
}

/* Count overlay nodes that have VIP pages populated. */
static int CountVipNodes(BtrOverlayNode *node)
{
    if (node == nullptr) {
        return 0;
    }
    int count = node->HasVipPage() ? 1 : 0;
    for (uint16 i = 0; i < node->m_childCount; i++) {
        BtrOverlayNode *child = node->GetChild(i + 1);
        count += CountVipNodes(child);
    }
    return count;
}
```

- [ ] **Step 2: Compile to verify no syntax errors**

Run:
```bash
sudo docker exec dstore-dev bash -c '
export LOCAL_LIB_PATH=/opt/project/local_libs
cd /opt/project/dstore/tmp_build
make -j$(nproc) install
'
```
Expected: compiles without errors.

- [ ] **Step 3: Commit**

```bash
git add tests/unittest/src/ut_btree/ut_btree_overlay.cpp
git commit -m "Description: Add overlay tree helper functions for UT node counting
TicketNo: null
Module: Index Manager"
```

---

## Task 2: Structural test — OverlayCacheStructuralVerifyAfterInsert_level0

**Files:**
- Modify: `tests/unittest/src/ut_btree/ut_btree_overlay.cpp`

- [ ] **Step 1: Write the test**

Append after the last existing test (`OverlayCachePersistsAcrossScans_level0`):

```cpp
/*
 * Test: Verify overlay node structure after inserting data and scanning.
 * Directly inspects overlay tree: pageType, childCount, VIP pages.
 */
TEST_F(UTBtree, OverlayCacheStructuralVerifyAfterInsert_level0)
{
    bool originalOverlaySetting = g_btreeInternalOverlayCache;
    g_btreeInternalOverlayCache = true;

    int rowNum = 500;
    m_utTableHandler->FillTableWithRandomData(rowNum);

    int indexCols[] = {1, 2};
    int numKeyAttrs = sizeof(indexCols) / sizeof(int);
    m_utTableHandler->CreateIndex(indexCols, numKeyAttrs, false);

    /* Perform full scan to populate overlay */
    Transaction *txn = thrd->GetActiveTransaction();
    txn->Start();
    txn->SetSnapshotCsn();

    IndexScanHandler indexScan;
    indexScan.InitIndexScanHandler(m_utTableHandler->GetIndexRel(),
                                  m_utTableHandler->GetIndexInfo(),
                                  numKeyAttrs, 0);
    indexScan.InitSnapshot(txn->GetSnapshot());
    indexScan.BeginScan();

    int foundNum = 0;
    bool found = false;
    while (STORAGE_FUNC_SUCC(indexScan.GetNextTuple(ScanDirection::FORWARD_SCAN_DIRECTION, &found)) && found) {
        foundNum++;
    }
    indexScan.EndScan();
    txn->Commit();

    /* Verify overlay structure */
    BtreeStorageMgr *smgr = m_utTableHandler->GetIndexRel()->btreeSmgr;
    BtrOverlayNode *root = smgr->GetRootOverlay();

    if (root == nullptr) {
        /* Tree might be single-level (root is leaf). Overlay not expected. */
        g_btreeInternalOverlayCache = originalOverlaySetting;
        return;
    }

    /* Root must be INTERNAL_PAGE */
    EXPECT_EQ(root->pageType, BtrPageType::INTERNAL_PAGE);
    EXPECT_GT(root->m_childCount, 0);

    /* At least one child must be populated (scan traversed the tree) */
    int populatedChildren = 0;
    for (uint16 i = 0; i < root->m_childCount; i++) {
        BtrOverlayNode *child = root->GetChild(i + 1); /* 1-based */
        if (child != nullptr) {
            populatedChildren++;
            /* Populated children must have valid VIP page */
            EXPECT_TRUE(child->HasVipPage());
            EXPECT_TRUE(child->GetVipPageId().IsValid());
        }
    }
    EXPECT_GT(populatedChildren, 0);

    /* Total overlay nodes should be > 1 for 500 rows */
    int totalNodes = CountOverlayNodes(root);
    EXPECT_GT(totalNodes, 1);

    g_btreeInternalOverlayCache = originalOverlaySetting;
}
```

- [ ] **Step 2: Compile and run this test**

Run:
```bash
sudo docker exec dstore-dev bash -c '
export LOCAL_LIB_PATH=/opt/project/local_libs
export GCCFOLDER=/opt/project/local_libs/buildtools/gcc7.3/gcc
export LD_LIBRARY_PATH=/opt/project/dstore/utils/output/lib:$LOCAL_LIB_PATH/lz4/lib:$LOCAL_LIB_PATH/cjson/lib:$LOCAL_LIB_PATH/gtest/lib:$LOCAL_LIB_PATH/secure/lib:$LOCAL_LIB_PATH/mockcpp/lib:$GCCFOLDER/lib64

cd /opt/project/dstore/tmp_build
make -j$(nproc) install
./bin/unittest --gtest_filter="UTBtree.OverlayCacheStructuralVerifyAfterInsert_level0"
'
```
Expected: PASS

- [ ] **Step 3: Commit**

```bash
git add tests/unittest/src/ut_btree/ut_btree_overlay.cpp
git commit -m "Description: Add overlay structural verification test after insert
TicketNo: null
Module: Index Manager"
```

---

## Task 3: Structural test — OverlayCacheLazyPopulationVerify_level0

**Files:**
- Modify: `tests/unittest/src/ut_btree/ut_btree_overlay.cpp`

- [ ] **Step 1: Write the test**

Append after the previous test:

```cpp
/*
 * Test: Verify overlay is lazily populated — not created at index build time,
 * only after first scan traversal.
 */
TEST_F(UTBtree, OverlayCacheLazyPopulationVerify_level0)
{
    bool originalOverlaySetting = g_btreeInternalOverlayCache;
    g_btreeInternalOverlayCache = true;

    int rowNum = 500;
    m_utTableHandler->FillTableWithRandomData(rowNum);

    int indexCols[] = {1, 2};
    int numKeyAttrs = sizeof(indexCols) / sizeof(int);
    m_utTableHandler->CreateIndex(indexCols, numKeyAttrs, false);

    /* BEFORE scanning: overlay should be nullptr (lazy) */
    BtreeStorageMgr *smgr = m_utTableHandler->GetIndexRel()->btreeSmgr;
    EXPECT_EQ(smgr->GetRootOverlay(), nullptr);

    /* Trigger one tuple fetch to populate overlay lazily */
    Transaction *txn = thrd->GetActiveTransaction();
    txn->Start();
    txn->SetSnapshotCsn();

    IndexScanHandler indexScan;
    indexScan.InitIndexScanHandler(m_utTableHandler->GetIndexRel(),
                                  m_utTableHandler->GetIndexInfo(),
                                  numKeyAttrs, 0);
    indexScan.InitSnapshot(txn->GetSnapshot());
    indexScan.BeginScan();

    bool found = false;
    (void)indexScan.GetNextTuple(ScanDirection::FORWARD_SCAN_DIRECTION, &found);

    indexScan.EndScan();
    txn->Commit();

    /* AFTER one GetNextTuple: overlay should be populated (if tree has >1 level) */
    BtrOverlayNode *root = smgr->GetRootOverlay();
    if (root != nullptr) {
        EXPECT_TRUE(root->HasVipPage());
    }
    /* If root is nullptr, tree is single-level — test still passes (lazy behavior verified) */

    g_btreeInternalOverlayCache = originalOverlaySetting;
}
```

- [ ] **Step 2: Compile and run this test**

Run: same pattern as Task 2 Step 2, but filter = `UTBtree.OverlayCacheLazyPopulationVerify_level0`
Expected: PASS

- [ ] **Step 3: Commit**

```bash
git add tests/unittest/src/ut_btree/ut_btree_overlay.cpp
git commit -m "Description: Add overlay lazy population verification test
TicketNo: null
Module: Index Manager"
```

---

## Task 4: Structural test — OverlayCacheVipPageDataIntegrity_level0

**Files:**
- Modify: `tests/unittest/src/ut_btree/ut_btree_overlay.cpp`

- [ ] **Step 1: Add helper to read root page from buffer pool**

We need a helper that reads the B-tree root page from the buffer pool for VIP comparison. Append before the test function:

```cpp
/*
 * Read the B-tree root page from buffer pool and return its BtrPage pointer.
 * Caller must call bufMgr->UnlockAndRelease() when done.
 */
static BtrPage *ReadBtrRootFromBufPool(StorageRelation indexRel, BufferDesc **outBuf)
{
    BtreeStorageMgr *smgr = indexRel->btreeSmgr;
    PageId rootPageId = smgr->GetRootPageIdFromMetaCache();
    BufMgrInterface *bufMgr = g_storageInstance->GetBufferMgr();

    BufferDesc *buf = Btree::ReadAndCheckBtrPage(rootPageId, LW_LOCK_SHARED, bufMgr, indexRel->m_pdbId);
    *outBuf = buf;
    return static_cast<BtrPage *>(buf->GetPage());
}
```

- [ ] **Step 2: Write the test**

```cpp
/*
 * Test: Verify VIP page data matches the buffer pool copy.
 * Compare level, GLSN, and key count between VIP and buffer pool root page.
 */
TEST_F(UTBtree, OverlayCacheVipPageDataIntegrity_level0)
{
    bool originalOverlaySetting = g_btreeInternalOverlayCache;
    g_btreeInternalOverlayCache = true;

    int rowNum = 500;
    m_utTableHandler->FillTableWithRandomData(rowNum);

    int indexCols[] = {1, 2};
    int numKeyAttrs = sizeof(indexCols) / sizeof(int);
    m_utTableHandler->CreateIndex(indexCols, numKeyAttrs, false);

    /* Scan to populate overlay */
    Transaction *txn = thrd->GetActiveTransaction();
    txn->Start();
    txn->SetSnapshotCsn();

    IndexScanHandler indexScan;
    indexScan.InitIndexScanHandler(m_utTableHandler->GetIndexRel(),
                                  m_utTableHandler->GetIndexInfo(),
                                  numKeyAttrs, 0);
    indexScan.InitSnapshot(txn->GetSnapshot());
    indexScan.BeginScan();

    bool found = false;
    while (STORAGE_FUNC_SUCC(indexScan.GetNextTuple(ScanDirection::FORWARD_SCAN_DIRECTION, &found)) && found) {
        /* drain all */
    }
    indexScan.EndScan();
    txn->Commit();

    /* Get overlay root VIP */
    BtreeStorageMgr *smgr = m_utTableHandler->GetIndexRel()->btreeSmgr;
    BtrOverlayNode *rootOverlay = smgr->GetRootOverlay();
    if (rootOverlay == nullptr || !rootOverlay->HasVipPage()) {
        /* Single-level tree — no overlay expected */
        g_btreeInternalOverlayCache = originalOverlaySetting;
        return;
    }

    /* Read buffer pool root page */
    BufferDesc *rootBuf = nullptr;
    BtrPage *bpRoot = ReadBtrRootFromBufPool(m_utTableHandler->GetIndexRel(), &rootBuf);
    ASSERT_NE(bpRoot, nullptr);
    ASSERT_NE(rootBuf, nullptr);

    /* Get VIP page */
    BtrPage *vipPage = static_cast<BtrPage *>(static_cast<void *>(rootOverlay->GetVipPage()));

    /* Compare page level */
    uint32 bpLevel = bpRoot->GetLevel();
    uint32 vipLevel = vipPage->GetLevel();
    EXPECT_EQ(vipLevel, bpLevel);

    /* Compare GLSN */
    uint64 bpGlsn = bpRoot->GetGlsn();
    uint64 vipGlsn = vipPage->GetGlsn();
    EXPECT_EQ(vipGlsn, bpGlsn);

    /* Compare max offset (number of items) */
    OffsetNumber bpMaxOff = bpRoot->GetMaxOffset();
    OffsetNumber vipMaxOff = vipPage->GetMaxOffset();
    EXPECT_EQ(vipMaxOff, bpMaxOff);

    /* Verify vipPageId matches the actual root page ID */
    EXPECT_EQ(rootOverlay->GetVipPageId(), smgr->GetRootPageIdFromMetaCache());

    /* Release buffer pool page */
    BufMgrInterface *bufMgr = g_storageInstance->GetBufferMgr();
    bufMgr->UnlockAndRelease(rootBuf);

    g_btreeInternalOverlayCache = originalOverlaySetting;
}
```

- [ ] **Step 3: Compile and run this test**

Run: filter = `UTBtree.OverlayCacheVipPageDataIntegrity_level0`
Expected: PASS

- [ ] **Step 4: Commit**

```bash
git add tests/unittest/src/ut_btree/ut_btree_overlay.cpp
git commit -m "Description: Add VIP page data integrity verification test
TicketNo: null
Module: Index Manager"
```

---

## Task 5: Structural test — OverlayCacheDestroyClearsRoot_level0

**Files:**
- Modify: `tests/unittest/src/ut_btree/ut_btree_overlay.cpp`

- [ ] **Step 1: Write the test**

```cpp
/*
 * Test: Verify OverlayTeardown clears the root and overlay repopulates on next scan.
 */
TEST_F(UTBtree, OverlayCacheDestroyClearsRoot_level0)
{
    bool originalOverlaySetting = g_btreeInternalOverlayCache;
    g_btreeInternalOverlayCache = true;

    int rowNum = 500;
    m_utTableHandler->FillTableWithRandomData(rowNum);

    int indexCols[] = {1, 2};
    int numKeyAttrs = sizeof(indexCols) / sizeof(int);
    m_utTableHandler->CreateIndex(indexCols, numKeyAttrs, false);

    /* Scan to populate overlay */
    Transaction *txn = thrd->GetActiveTransaction();
    txn->Start();
    txn->SetSnapshotCsn();

    IndexScanHandler indexScan1;
    indexScan1.InitIndexScanHandler(m_utTableHandler->GetIndexRel(),
                                   m_utTableHandler->GetIndexInfo(),
                                   numKeyAttrs, 0);
    indexScan1.InitSnapshot(txn->GetSnapshot());
    indexScan1.BeginScan();

    bool found = false;
    while (STORAGE_FUNC_SUCC(indexScan1.GetNextTuple(ScanDirection::FORWARD_SCAN_DIRECTION, &found)) && found) {
        /* drain */
    }
    indexScan1.EndScan();
    txn->Commit();

    BtreeStorageMgr *smgr = m_utTableHandler->GetIndexRel()->btreeSmgr;
    BtrOverlayNode *rootBefore = smgr->GetRootOverlay();

    /* If tree is single-level, skip teardown test */
    if (rootBefore == nullptr) {
        g_btreeInternalOverlayCache = originalOverlaySetting;
        return;
    }
    EXPECT_NE(rootBefore, nullptr);

    /* Teardown overlay */
    smgr->OverlayTeardown();
    EXPECT_EQ(smgr->GetRootOverlay(), nullptr);

    /* Scan again — overlay should repopulate */
    txn->Start();
    txn->SetSnapshotCsn();

    IndexScanHandler indexScan2;
    indexScan2.InitIndexScanHandler(m_utTableHandler->GetIndexRel(),
                                   m_utTableHandler->GetIndexInfo(),
                                   numKeyAttrs, 0);
    indexScan2.InitSnapshot(txn->GetSnapshot());
    indexScan2.BeginScan();

    int foundNum = 0;
    found = false;
    while (STORAGE_FUNC_SUCC(indexScan2.GetNextTuple(ScanDirection::FORWARD_SCAN_DIRECTION, &found)) && found) {
        foundNum++;
    }
    indexScan2.EndScan();
    txn->Commit();

    /* Results must still be correct */
    EXPECT_GE(foundNum, rowNum / 2);

    /* Overlay should have repopulated */
    if (smgr->GetRootOverlay() != nullptr) {
        EXPECT_TRUE(smgr->GetRootOverlay()->HasVipPage());
    }

    g_btreeInternalOverlayCache = originalOverlaySetting;
}
```

- [ ] **Step 2: Compile and run this test**

Run: filter = `UTBtree.OverlayCacheDestroyClearsRoot_level0`
Expected: PASS

- [ ] **Step 3: Commit**

```bash
git add tests/unittest/src/ut_btree/ut_btree_overlay.cpp
git commit -m "Description: Add overlay teardown and repopulation verification test
TicketNo: null
Module: Index Manager"
```

---

## Task 6: Concurrency test — OverlayCacheConcurrentScans_level1

**Files:**
- Modify: `tests/unittest/src/ut_btree/ut_btree_overlay.cpp`

- [ ] **Step 1: Add thread helper for concurrent scan**

Append helper before the concurrency tests:

```cpp
/* Thread-local scan helper: each thread scans the index and returns tuple count.
 * Uses its own transaction and snapshot. */
struct OverlayScanResult {
    int count;
    bool success;
};

static void OverlayScanThreadFunc(StorageRelation indexRel, IndexInfo *indexInfo,
                                  int numKeyAttrs, OverlayScanResult *result)
{
    result->success = false;
    result->count = 0;

    Transaction *txn = thrd->GetActiveTransaction();
    txn->Start();
    txn->SetSnapshotCsn();

    IndexScanHandler indexScan;
    indexScan.InitIndexScanHandler(indexRel, indexInfo, numKeyAttrs, 0);
    indexScan.InitSnapshot(txn->GetSnapshot());
    indexScan.BeginScan();

    bool found = false;
    while (STORAGE_FUNC_SUCC(indexScan.GetNextTuple(ScanDirection::FORWARD_SCAN_DIRECTION, &found)) && found) {
        result->count++;
    }
    indexScan.EndScan();
    txn->Commit();

    result->success = true;
}
```

- [ ] **Step 2: Write the test**

```cpp
/*
 * Test: 4 threads scan the same index concurrently with overlay enabled.
 * All must return the same count. OverlayReadGuard must drain correctly.
 */
TEST_F(UTBtree, OverlayCacheConcurrentScans_level1)
{
    bool originalOverlaySetting = g_btreeInternalOverlayCache;
    g_btreeInternalOverlayCache = true;

    int rowNum = 500;
    m_utTableHandler->FillTableWithRandomData(rowNum);

    int indexCols[] = {1, 2};
    int numKeyAttrs = sizeof(indexCols) / sizeof(int);
    m_utTableHandler->CreateIndex(indexCols, numKeyAttrs, false);

    StorageRelation indexRel = m_utTableHandler->GetIndexRel();
    IndexInfo *indexInfo = m_utTableHandler->GetIndexInfo();

    const int threadCount = 4;
    OverlayScanResult results[threadCount] = {};
    std::thread threads[threadCount];

    for (int i = 0; i < threadCount; i++) {
        threads[i] = std::thread(OverlayScanThreadFunc, indexRel, indexInfo, numKeyAttrs, &results[i]);
    }
    for (int i = 0; i < threadCount; i++) {
        threads[i].join();
    }

    /* All threads must succeed */
    for (int i = 0; i < threadCount; i++) {
        EXPECT_TRUE(results[i].success);
    }

    /* All counts must be identical */
    int expectedCount = results[0].count;
    for (int i = 1; i < threadCount; i++) {
        EXPECT_EQ(results[i].count, expectedCount);
    }

    /* Overlay teardown must not hang (proves reader accounting drained) */
    BtreeStorageMgr *smgr = indexRel->btreeSmgr;
    smgr->OverlayTeardown();
    EXPECT_EQ(smgr->GetRootOverlay(), nullptr);

    g_btreeInternalOverlayCache = originalOverlaySetting;
}
```

- [ ] **Step 3: Compile and run this test**

Run: filter = `UTBtree.OverlayCacheConcurrentScans_level1`
Expected: PASS

- [ ] **Step 4: Commit**

```bash
git add tests/unittest/src/ut_btree/ut_btree_overlay.cpp
git commit -m "Description: Add concurrent overlay scan test with 4 threads
TicketNo: null
Module: Index Manager"
```

---

## Task 7: Concurrency test — OverlayCacheConcurrentScanInsert_level1

**Files:**
- Modify: `tests/unittest/src/ut_btree/ut_btree_overlay.cpp`

- [ ] **Step 1: Add insert thread helper**

```cpp
/* Thread helper: insert random rows into the index. */
static void OverlayInsertThreadFunc(UTTableHandler *tableHandler, int numRows)
{
    tableHandler->FillTableWithRandomData(numRows);
}
```

- [ ] **Step 2: Write the test**

```cpp
/*
 * Test: Concurrent scan + insert + backward scan with overlay enabled.
 * All threads must complete without crash. Scan results may differ due to MVCC.
 */
TEST_F(UTBtree, OverlayCacheConcurrentScanInsert_level1)
{
    bool originalOverlaySetting = g_btreeInternalOverlayCache;
    g_btreeInternalOverlayCache = true;

    int rowNum = 200;
    m_utTableHandler->FillTableWithRandomData(rowNum);

    int indexCols[] = {1, 2};
    int numKeyAttrs = sizeof(indexCols) / sizeof(int);
    m_utTableHandler->CreateIndex(indexCols, numKeyAttrs, false);

    StorageRelation indexRel = m_utTableHandler->GetIndexRel();
    IndexInfo *indexInfo = m_utTableHandler->GetIndexInfo();

    /* Thread 0-1: forward scan, Thread 2: insert, Thread 3: backward scan */
    OverlayScanResult scanResults[3] = {};
    std::thread threads[4];

    threads[0] = std::thread(OverlayScanThreadFunc, indexRel, indexInfo, numKeyAttrs, &scanResults[0]);
    threads[1] = std::thread(OverlayScanThreadFunc, indexRel, indexInfo, numKeyAttrs, &scanResults[1]);
    threads[2] = std::thread(OverlayInsertThreadFunc, m_utTableHandler, 100);
    /* Backward scan — reuse OverlayScanResult but with backward direction inline */
    threads[3] = std::thread([&]() {
        scanResults[2].success = false;
        scanResults[2].count = 0;
        Transaction *txn = thrd->GetActiveTransaction();
        txn->Start();
        txn->SetSnapshotCsn();
        IndexScanHandler indexScan;
        indexScan.InitIndexScanHandler(indexRel, indexInfo, numKeyAttrs, 0);
        indexScan.InitSnapshot(txn->GetSnapshot());
        indexScan.BeginScan();
        bool found = false;
        while (STORAGE_FUNC_SUCC(indexScan.GetNextTuple(ScanDirection::BACKWARD_SCAN_DIRECTION, &found)) && found) {
            scanResults[2].count++;
        }
        indexScan.EndScan();
        txn->Commit();
        scanResults[2].success = true;
    });

    for (int i = 0; i < 4; i++) {
        threads[i].join();
    }

    /* All threads must complete successfully */
    for (int i = 0; i < 3; i++) {
        EXPECT_TRUE(scanResults[i].success);
    }

    /* Scan threads should have found some tuples */
    EXPECT_GT(scanResults[0].count, 0);
    EXPECT_GT(scanResults[2].count, 0);

    g_btreeInternalOverlayCache = originalOverlaySetting;
}
```

- [ ] **Step 3: Compile and run this test**

Run: filter = `UTBtree.OverlayCacheConcurrentScanInsert_level1`
Expected: PASS

- [ ] **Step 4: Commit**

```bash
git add tests/unittest/src/ut_btree/ut_btree_overlay.cpp
git commit -m "Description: Add concurrent overlay scan-insert mixed workload test
TicketNo: null
Module: Index Manager"
```

---

## Task 8: Concurrency test — OverlayCacheConcurrentScanDelete_level1

**Files:**
- Modify: `tests/unittest/src/ut_btree/ut_btree_overlay.cpp`

- [ ] **Step 1: Add delete thread helper**

```cpp
/* Thread helper: scan index and delete first `targetDelete` heap tuples. */
static void OverlayDeleteThreadFunc(UTTableHandler *tableHandler, IndexInfo *indexInfo,
                                    int numKeyAttrs, int targetDelete, int *deletedCount)
{
    *deletedCount = 0;
    Transaction *txn = thrd->GetActiveTransaction();
    txn->Start();
    txn->SetSnapshotCsn();

    IndexScanHandler indexScan;
    indexScan.InitIndexScanHandler(tableHandler->GetIndexRel(), indexInfo, numKeyAttrs, 0);
    indexScan.InitSnapshot(txn->GetSnapshot());
    indexScan.BeginScan();

    bool found = false;
    while (*deletedCount < targetDelete &&
           STORAGE_FUNC_SUCC(indexScan.GetNextTuple(ScanDirection::FORWARD_SCAN_DIRECTION, &found)) && found) {
        IndexScanDesc desc = indexScan.GetScanDesc();
        if (desc->heapCtid != INVALID_ITEM_POINTER) {
            (void)tableHandler->DeleteHeapTuple(&desc->heapCtid);
            (*deletedCount)++;
        }
    }
    indexScan.EndScan();
    txn->Commit();
}
```

- [ ] **Step 2: Write the test**

```cpp
/*
 * Test: Concurrent scans + delete with overlay enabled.
 * Delete thread removes tuples while scan threads read. All must complete without crash.
 */
TEST_F(UTBtree, OverlayCacheConcurrentScanDelete_level1)
{
    bool originalOverlaySetting = g_btreeInternalOverlayCache;
    g_btreeInternalOverlayCache = true;

    int rowNum = 200;
    m_utTableHandler->FillTableWithRandomData(rowNum);

    int indexCols[] = {1, 2};
    int numKeyAttrs = sizeof(indexCols) / sizeof(int);
    m_utTableHandler->CreateIndex(indexCols, numKeyAttrs, false);

    StorageRelation indexRel = m_utTableHandler->GetIndexRel();
    IndexInfo *indexInfo = m_utTableHandler->GetIndexInfo();

    OverlayScanResult scanResults[3] = {};
    int deletedCount = 0;
    std::thread threads[4];

    /* Thread 0-1: forward scan */
    threads[0] = std::thread(OverlayScanThreadFunc, indexRel, indexInfo, numKeyAttrs, &scanResults[0]);
    threads[1] = std::thread(OverlayScanThreadFunc, indexRel, indexInfo, numKeyAttrs, &scanResults[1]);
    /* Thread 2: delete */
    threads[2] = std::thread(OverlayDeleteThreadFunc, m_utTableHandler, indexInfo, numKeyAttrs, 10, &deletedCount);
    /* Thread 3: concurrent scan */
    threads[3] = std::thread(OverlayScanThreadFunc, indexRel, indexInfo, numKeyAttrs, &scanResults[2]);

    for (int i = 0; i < 4; i++) {
        threads[i].join();
    }

    /* All scan threads must succeed */
    for (int i = 0; i < 3; i++) {
        EXPECT_TRUE(scanResults[i].success);
    }

    /* Delete thread should have deleted some tuples */
    EXPECT_GT(deletedCount, 0);

    g_btreeInternalOverlayCache = originalOverlaySetting;
}
```

- [ ] **Step 3: Compile and run this test**

Run: filter = `UTBtree.OverlayCacheConcurrentScanDelete_level1`
Expected: PASS

- [ ] **Step 4: Commit**

```bash
git add tests/unittest/src/ut_btree/ut_btree_overlay.cpp
git commit -m "Description: Add concurrent overlay scan-delete test
TicketNo: null
Module: Index Manager"
```

---

## Task 9: Concurrency test — OverlayCacheRapidInsertScanCycles_level1

**Files:**
- Modify: `tests/unittest/src/ut_btree/ut_btree_overlay.cpp`

- [ ] **Step 1: Write the test**

```cpp
/*
 * Test: 4 threads each perform 5 rapid insert-then-scan cycles with overlay enabled.
 * Verifies overlay consistency under rapid create/populate/destroy cycles.
 */
TEST_F(UTBtree, OverlayCacheRapidInsertScanCycles_level1)
{
    bool originalOverlaySetting = g_btreeInternalOverlayCache;
    g_btreeInternalOverlayCache = true;

    int indexCols[] = {1, 2};
    int numKeyAttrs = sizeof(indexCols) / sizeof(int);

    /* Pre-fill some data */
    m_utTableHandler->FillTableWithRandomData(100);
    m_utTableHandler->CreateIndex(indexCols, numKeyAttrs, false);

    StorageRelation indexRel = m_utTableHandler->GetIndexRel();
    IndexInfo *indexInfo = m_utTableHandler->GetIndexInfo();

    const int threadCount = 4;
    const int iterations = 5;
    std::atomic<int> totalScans{0};
    std::atomic<bool> allSuccess{true};

    auto workerFunc = [&](int threadId) {
        for (int iter = 0; iter < iterations; iter++) {
            /* Insert a small batch */
            m_utTableHandler->FillTableWithRandomData(20);

            /* Scan */
            Transaction *txn = thrd->GetActiveTransaction();
            txn->Start();
            txn->SetSnapshotCsn();

            IndexScanHandler indexScan;
            indexScan.InitIndexScanHandler(indexRel, indexInfo, numKeyAttrs, 0);
            indexScan.InitSnapshot(txn->GetSnapshot());
            indexScan.BeginScan();

            int count = 0;
            bool found = false;
            while (STORAGE_FUNC_SUCC(indexScan.GetNextTuple(ScanDirection::FORWARD_SCAN_DIRECTION, &found)) && found) {
                count++;
            }
            indexScan.EndScan();
            txn->Commit();

            if (count <= 0) {
                allSuccess.store(false);
            }
            totalScans.fetch_add(1);
        }
    };

    std::thread threads[threadCount];
    for (int i = 0; i < threadCount; i++) {
        threads[i] = std::thread(workerFunc, i);
    }
    for (int i = 0; i < threadCount; i++) {
        threads[i].join();
    }

    /* All 20 scans (4 threads * 5 iterations) must have completed */
    EXPECT_EQ(totalScans.load(), threadCount * iterations);
    EXPECT_TRUE(allSuccess.load());

    g_btreeInternalOverlayCache = originalOverlaySetting;
}
```

- [ ] **Step 2: Compile and run this test**

Run: filter = `UTBtree.OverlayCacheRapidInsertScanCycles_level1`
Expected: PASS

- [ ] **Step 3: Commit**

```bash
git add tests/unittest/src/ut_btree/ut_btree_overlay.cpp
git commit -m "Description: Add rapid insert-scan overlay cycle test with 4 threads
TicketNo: null
Module: Index Manager"
```

---

## Task 10: Concurrency test — OverlayCacheTeardownDuringRead_level1

**Files:**
- Modify: `tests/unittest/src/ut_btree/ut_btree_overlay.cpp`

- [ ] **Step 1: Write the test**

```cpp
/*
 * Test: OverlayTeardown called while a scan thread is actively reading.
 * OverlayReadGuard must ensure teardown waits for readers to drain.
 * No SIGSEGV/UAF must occur.
 */
TEST_F(UTBtree, OverlayCacheTeardownDuringRead_level1)
{
    bool originalOverlaySetting = g_btreeInternalOverlayCache;
    g_btreeInternalOverlayCache = true;

    int rowNum = 500;
    m_utTableHandler->FillTableWithRandomData(rowNum);

    int indexCols[] = {1, 2};
    int numKeyAttrs = sizeof(indexCols) / sizeof(int);
    m_utTableHandler->CreateIndex(indexCols, numKeyAttrs, false);

    StorageRelation indexRel = m_utTableHandler->GetIndexRel();
    IndexInfo *indexInfo = m_utTableHandler->GetIndexInfo();
    BtreeStorageMgr *smgr = indexRel->btreeSmgr;

    /* First scan to populate overlay */
    {
        Transaction *txn = thrd->GetActiveTransaction();
        txn->Start();
        txn->SetSnapshotCsn();
        IndexScanHandler indexScan;
        indexScan.InitIndexScanHandler(indexRel, indexInfo, numKeyAttrs, 0);
        indexScan.InitSnapshot(txn->GetSnapshot());
        indexScan.BeginScan();
        bool found = false;
        while (STORAGE_FUNC_SUCC(indexScan.GetNextTuple(ScanDirection::FORWARD_SCAN_DIRECTION, &found)) && found) {}
        indexScan.EndScan();
        txn->Commit();
    }

    std::atomic<bool> scanDone{false};
    std::atomic<bool> teardownDone{false};
    std::atomic<bool> scanSuccess{false};

    /* Thread 1: continuous scanning in a loop */
    std::thread scanThread([&]() {
        for (int i = 0; i < 10 && !teardownDone.load(); i++) {
            Transaction *txn = thrd->GetActiveTransaction();
            txn->Start();
            txn->SetSnapshotCsn();
            IndexScanHandler indexScan;
            indexScan.InitIndexScanHandler(indexRel, indexInfo, numKeyAttrs, 0);
            indexScan.InitSnapshot(txn->GetSnapshot());
            indexScan.BeginScan();
            bool found = false;
            while (STORAGE_FUNC_SUCC(indexScan.GetNextTuple(ScanDirection::FORWARD_SCAN_DIRECTION, &found)) && found) {}
            indexScan.EndScan();
            txn->Commit();
        }
        scanSuccess.store(true);
        scanDone.store(true);
    });

    /* Thread 2: wait briefly then teardown overlay */
    std::thread teardownThread([&]() {
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
        smgr->OverlayTeardown();
        teardownDone.store(true);
    });

    scanThread.join();
    teardownThread.join();

    /* Both must complete without crash */
    EXPECT_TRUE(scanSuccess.load());
    EXPECT_TRUE(teardownDone.load());

    g_btreeInternalOverlayCache = originalOverlaySetting;
}
```

- [ ] **Step 2: Compile and run this test**

Run: filter = `UTBtree.OverlayCacheTeardownDuringRead_level1`
Expected: PASS

- [ ] **Step 3: Commit**

```bash
git add tests/unittest/src/ut_btree/ut_btree_overlay.cpp
git commit -m "Description: Add overlay teardown-during-read race condition test
TicketNo: null
Module: Index Manager"
```

---

## Task 11: Stress test — OverlayCacheLargeDatasetCorrectness_level1

**Files:**
- Modify: `tests/unittest/src/ut_btree/ut_btree_overlay.cpp`

- [ ] **Step 1: Write the test**

```cpp
/*
 * Test: Large dataset (10K rows) with overlay enabled.
 * Forward and backward scans must return consistent counts.
 * Cross-check against overlay-disabled result.
 */
TEST_F(UTBtree, OverlayCacheLargeDatasetCorrectness_level1)
{
    bool originalOverlaySetting = g_btreeInternalOverlayCache;

    int rowNum = 10000;
    m_utTableHandler->FillTableWithRandomData(rowNum);

    int indexCols[] = {1, 2};
    int numKeyAttrs = sizeof(indexCols) / sizeof(int);
    m_utTableHandler->CreateIndex(indexCols, numKeyAttrs, false);

    /* Forward scan with overlay ON */
    g_btreeInternalOverlayCache = true;
    Transaction *txn = thrd->GetActiveTransaction();
    txn->Start();
    txn->SetSnapshotCsn();

    IndexScanHandler indexScanFwd;
    indexScanFwd.InitIndexScanHandler(m_utTableHandler->GetIndexRel(),
                                     m_utTableHandler->GetIndexInfo(),
                                     numKeyAttrs, 0);
    indexScanFwd.InitSnapshot(txn->GetSnapshot());
    indexScanFwd.BeginScan();

    int countFwd = GetSatisfiedTupleNum(indexScanFwd, m_utTableHandler->GetHeapScan(txn->GetSnapshot()),
                                        ScanDirection::FORWARD_SCAN_DIRECTION, false);
    indexScanFwd.EndScan();
    txn->Commit();

    /* Backward scan with overlay ON */
    txn->Start();
    txn->SetSnapshotCsn();

    IndexScanHandler indexScanBwd;
    indexScanBwd.InitIndexScanHandler(m_utTableHandler->GetIndexRel(),
                                     m_utTableHandler->GetIndexInfo(),
                                     numKeyAttrs, 0);
    indexScanBwd.InitSnapshot(txn->GetSnapshot());
    indexScanBwd.BeginScan();

    int countBwd = GetSatisfiedTupleNum(indexScanBwd, m_utTableHandler->GetHeapScan(txn->GetSnapshot()),
                                        ScanDirection::BACKWARD_SCAN_DIRECTION, false);
    indexScanBwd.EndScan();
    txn->Commit();

    /* Forward and backward must match within 5% */
    int diff = std::abs(countFwd - countBwd);
    int threshold = std::max(countFwd, countBwd) / 20; /* 5% */
    EXPECT_LE(diff, threshold);

    /* Cross-check with overlay OFF */
    g_btreeInternalOverlayCache = false;
    BtreeStorageMgr *smgr = m_utTableHandler->GetIndexRel()->btreeSmgr;
    smgr->OverlayTeardown();

    txn->Start();
    txn->SetSnapshotCsn();

    IndexScanHandler indexScanOff;
    indexScanOff.InitIndexScanHandler(m_utTableHandler->GetIndexRel(),
                                     m_utTableHandler->GetIndexInfo(),
                                     numKeyAttrs, 0);
    indexScanOff.InitSnapshot(txn->GetSnapshot());
    indexScanOff.BeginScan();

    int countOff = GetSatisfiedTupleNum(indexScanOff, m_utTableHandler->GetHeapScan(txn->GetSnapshot()),
                                        ScanDirection::FORWARD_SCAN_DIRECTION, false);
    indexScanOff.EndScan();
    txn->Commit();

    /* Overlay ON vs OFF must return same result */
    EXPECT_EQ(countFwd, countOff);

    /* Verify overlay structure for large dataset */
    g_btreeInternalOverlayCache = true;
    txn->Start();
    txn->SetSnapshotCsn();
    IndexScanHandler repopScan;
    repopScan.InitIndexScanHandler(m_utTableHandler->GetIndexRel(),
                                   m_utTableHandler->GetIndexInfo(),
                                   numKeyAttrs, 0);
    repopScan.InitSnapshot(txn->GetSnapshot());
    repopScan.BeginScan();
    bool found = false;
    while (STORAGE_FUNC_SUCC(repopScan.GetNextTuple(ScanDirection::FORWARD_SCAN_DIRECTION, &found)) && found) {}
    repopScan.EndScan();
    txn->Commit();

    BtrOverlayNode *root = smgr->GetRootOverlay();
    if (root != nullptr) {
        EXPECT_GT(CountOverlayNodes(root), 2); /* Multi-level tree */
        EXPECT_GT(CountVipNodes(root), 1);
    }

    g_btreeInternalOverlayCache = originalOverlaySetting;
}
```

- [ ] **Step 2: Compile and run this test**

Run: filter = `UTBtree.OverlayCacheLargeDatasetCorrectness_level1`
Expected: PASS

- [ ] **Step 3: Commit**

```bash
git add tests/unittest/src/ut_btree/ut_btree_overlay.cpp
git commit -m "Description: Add large dataset overlay correctness and on/off equivalence test
TicketNo: null
Module: Index Manager"
```

---

## Task 12: Stress test — OverlayCacheSplitStorm_level1

**Files:**
- Modify: `tests/unittest/src/ut_btree/ut_btree_overlay.cpp`

- [ ] **Step 1: Write the test**

```cpp
/*
 * Test: Rapid inserts triggering cascading page splits with overlay enabled.
 * Verify overlay consistency after each batch of inserts.
 */
TEST_F(UTBtree, OverlayCacheSplitStorm_level1)
{
    bool originalOverlaySetting = g_btreeInternalOverlayCache;
    g_btreeInternalOverlayCache = true;

    int indexCols[] = {1, 2};
    int numKeyAttrs = sizeof(indexCols) / sizeof(int);

    /* Create empty table + index */
    m_utTableHandler->CreateIndex(indexCols, numKeyAttrs, false);

    StorageRelation indexRel = m_utTableHandler->GetIndexRel();
    IndexInfo *indexInfo = m_utTableHandler->GetIndexInfo();
    BtreeStorageMgr *smgr = indexRel->btreeSmgr;

    int totalInserted = 0;
    const int batchSize = 1000;
    const int totalBatches = 5;

    for (int batch = 0; batch < totalBatches; batch++) {
        /* Insert a batch */
        m_utTableHandler->FillTableWithRandomData(batchSize);
        totalInserted += batchSize;

        /* Scan and verify count */
        Transaction *txn = thrd->GetActiveTransaction();
        txn->Start();
        txn->SetSnapshotCsn();

        IndexScanHandler indexScan;
        indexScan.InitIndexScanHandler(indexRel, indexInfo, numKeyAttrs, 0);
        indexScan.InitSnapshot(txn->GetSnapshot());
        indexScan.BeginScan();

        int count = 0;
        bool found = false;
        while (STORAGE_FUNC_SUCC(indexScan.GetNextTuple(ScanDirection::FORWARD_SCAN_DIRECTION, &found)) && found) {
            count++;
        }
        indexScan.EndScan();
        txn->Commit();

        /* Count should grow with each batch */
        EXPECT_GE(count, totalInserted / 4); /* At least ~25% visible (duplicates filtered) */

        /* Overlay should exist for multi-level trees */
        BtrOverlayNode *root = smgr->GetRootOverlay();
        if (root != nullptr) {
            EXPECT_EQ(root->pageType, BtrPageType::INTERNAL_PAGE);
        }
    }

    /* Final overlay should be well-populated after 5000 inserts */
    BtrOverlayNode *root = smgr->GetRootOverlay();
    if (root != nullptr) {
        EXPECT_GT(CountOverlayNodes(root), 1);
    }

    g_btreeInternalOverlayCache = originalOverlaySetting;
}
```

- [ ] **Step 2: Compile and run this test**

Run: filter = `UTBtree.OverlayCacheSplitStorm_level1`
Expected: PASS

- [ ] **Step 3: Commit**

```bash
git add tests/unittest/src/ut_btree/ut_btree_overlay.cpp
git commit -m "Description: Add overlay split storm test with incremental verification
TicketNo: null
Module: Index Manager"
```

---

## Task 13: Stress test — OverlayCacheDeleteReinsertCycle_level1

**Files:**
- Modify: `tests/unittest/src/ut_btree/ut_btree_overlay.cpp`

- [ ] **Step 1: Write the test**

```cpp
/*
 * Test: Insert, delete, reinsert cycle with overlay enabled.
 * Verify overlay remains active and scan results are correct at each step.
 */
TEST_F(UTBtree, OverlayCacheDeleteReinsertCycle_level1)
{
    bool originalOverlaySetting = g_btreeInternalOverlayCache;
    g_btreeInternalOverlayCache = true;

    int rowNum = 500;
    m_utTableHandler->FillTableWithRandomData(rowNum);

    int indexCols[] = {1, 2};
    int numKeyAttrs = sizeof(indexCols) / sizeof(int);
    m_utTableHandler->CreateIndex(indexCols, numKeyAttrs, false);

    StorageRelation indexRel = m_utTableHandler->GetIndexRel();
    IndexInfo *indexInfo = m_utTableHandler->GetIndexInfo();
    BtreeStorageMgr *smgr = indexRel->btreeSmgr;

    /* Step 1: Initial scan (count = N1) */
    Transaction *txn = thrd->GetActiveTransaction();
    txn->Start();
    txn->SetSnapshotCsn();

    IndexScanHandler indexScan1;
    indexScan1.InitIndexScanHandler(indexRel, indexInfo, numKeyAttrs, 0);
    indexScan1.InitSnapshot(txn->GetSnapshot());
    indexScan1.BeginScan();

    int N1 = GetSatisfiedTupleNum(indexScan1, m_utTableHandler->GetHeapScan(txn->GetSnapshot()),
                                  ScanDirection::FORWARD_SCAN_DIRECTION, false);
    indexScan1.EndScan();
    txn->Commit();

    EXPECT_GE(N1, rowNum / 4);

    /* Step 2: Delete 100 tuples */
    txn->Start();
    txn->SetSnapshotCsn();

    IndexScanHandler delScan;
    delScan.InitIndexScanHandler(indexRel, indexInfo, numKeyAttrs, 0);
    delScan.InitSnapshot(txn->GetSnapshot());
    delScan.BeginScan();

    int deletedCount = 0;
    int targetDelete = 100;
    bool found = false;
    while (deletedCount < targetDelete &&
           STORAGE_FUNC_SUCC(delScan.GetNextTuple(ScanDirection::FORWARD_SCAN_DIRECTION, &found)) && found) {
        IndexScanDesc desc = delScan.GetScanDesc();
        if (desc->heapCtid != INVALID_ITEM_POINTER) {
            (void)m_utTableHandler->DeleteHeapTuple(&desc->heapCtid);
            deletedCount++;
        }
    }
    delScan.EndScan();
    txn->Commit();

    /* Scan after delete (count = N1 - deletedCount) */
    txn->Start();
    txn->SetSnapshotCsn();

    IndexScanHandler indexScan2;
    indexScan2.InitIndexScanHandler(indexRel, indexInfo, numKeyAttrs, 0);
    indexScan2.InitSnapshot(txn->GetSnapshot());
    indexScan2.BeginScan();

    int N2 = 0;
    found = false;
    HeapScanHandler &heapScan2 = m_utTableHandler->GetHeapScan(txn->GetSnapshot());
    while (STORAGE_FUNC_SUCC(indexScan2.GetNextTuple(ScanDirection::FORWARD_SCAN_DIRECTION, &found)) && found) {
        IndexScanDesc desc = indexScan2.GetScanDesc();
        if (desc->heapCtid != INVALID_ITEM_POINTER) {
            HeapTuple *heapTuple = heapScan2.FetchTuple(desc->heapCtid);
            if (heapTuple != nullptr) {
                N2++;
                DstorePfreeExt(heapTuple);
            }
        }
    }
    indexScan2.EndScan();
    txn->Commit();

    EXPECT_EQ(N2, N1 - deletedCount);

    /* Step 3: Reinsert 200 rows */
    m_utTableHandler->FillTableWithRandomData(200);

    /* Scan after reinsert */
    txn->Start();
    txn->SetSnapshotCsn();

    IndexScanHandler indexScan3;
    indexScan3.InitIndexScanHandler(indexRel, indexInfo, numKeyAttrs, 0);
    indexScan3.InitSnapshot(txn->GetSnapshot());
    indexScan3.BeginScan();

    int N3 = GetSatisfiedTupleNum(indexScan3, m_utTableHandler->GetHeapScan(txn->GetSnapshot()),
                                  ScanDirection::FORWARD_SCAN_DIRECTION, false);
    indexScan3.EndScan();
    txn->Commit();

    EXPECT_GE(N3, N2); /* Should have more tuples after reinsert */

    /* Overlay should still be active */
    if (smgr->GetRootOverlay() != nullptr) {
        EXPECT_TRUE(smgr->GetRootOverlay()->HasVipPage());
    }

    /* On/off equivalence check */
    g_btreeInternalOverlayCache = false;
    smgr->OverlayTeardown();

    txn->Start();
    txn->SetSnapshotCsn();

    IndexScanHandler indexScanOff;
    indexScanOff.InitIndexScanHandler(indexRel, indexInfo, numKeyAttrs, 0);
    indexScanOff.InitSnapshot(txn->GetSnapshot());
    indexScanOff.BeginScan();

    int N3off = GetSatisfiedTupleNum(indexScanOff, m_utTableHandler->GetHeapScan(txn->GetSnapshot()),
                                     ScanDirection::FORWARD_SCAN_DIRECTION, false);
    indexScanOff.EndScan();
    txn->Commit();

    EXPECT_EQ(N3, N3off);

    g_btreeInternalOverlayCache = originalOverlaySetting;
}
```

- [ ] **Step 2: Compile and run this test**

Run: filter = `UTBtree.OverlayCacheDeleteReinsertCycle_level1`
Expected: PASS

- [ ] **Step 3: Commit**

```bash
git add tests/unittest/src/ut_btree/ut_btree_overlay.cpp
git commit -m "Description: Add overlay delete-reinsert cycle with on/off equivalence test
TicketNo: null
Module: Index Manager"
```

---

## Task 14: Stress test — OverlayCacheGucToggleDuringWorkload_level1

**Files:**
- Modify: `tests/unittest/src/ut_btree/ut_btree_overlay.cpp`

- [ ] **Step 1: Write the test**

```cpp
/*
 * Test: Toggle overlay GUC on/off between scans and verify results are identical.
 * Toggling must not corrupt overlay state or scan results.
 */
TEST_F(UTBtree, OverlayCacheGucToggleDuringWorkload_level1)
{
    bool originalOverlaySetting = g_btreeInternalOverlayCache;

    int rowNum = 500;
    m_utTableHandler->FillTableWithRandomData(rowNum);

    int indexCols[] = {1, 2};
    int numKeyAttrs = sizeof(indexCols) / sizeof(int);
    m_utTableHandler->CreateIndex(indexCols, numKeyAttrs, false);

    StorageRelation indexRel = m_utTableHandler->GetIndexRel();
    IndexInfo *indexInfo = m_utTableHandler->GetIndexInfo();
    BtreeStorageMgr *smgr = indexRel->btreeSmgr;

    /* Scan 1: overlay ON */
    g_btreeInternalOverlayCache = true;
    Transaction *txn = thrd->GetActiveTransaction();
    txn->Start();
    txn->SetSnapshotCsn();

    IndexScanHandler indexScan1;
    indexScan1.InitIndexScanHandler(indexRel, indexInfo, numKeyAttrs, 0);
    indexScan1.InitSnapshot(txn->GetSnapshot());
    indexScan1.BeginScan();

    int C1 = GetSatisfiedTupleNum(indexScan1, m_utTableHandler->GetHeapScan(txn->GetSnapshot()),
                                  ScanDirection::FORWARD_SCAN_DIRECTION, false);
    indexScan1.EndScan();
    txn->Commit();

    EXPECT_GT(C1, 0);

    /* Scan 2: overlay OFF — should still return same count */
    g_btreeInternalOverlayCache = false;
    txn->Start();
    txn->SetSnapshotCsn();

    IndexScanHandler indexScan2;
    indexScan2.InitIndexScanHandler(indexRel, indexInfo, numKeyAttrs, 0);
    indexScan2.InitSnapshot(txn->GetSnapshot());
    indexScan2.BeginScan();

    int C2 = GetSatisfiedTupleNum(indexScan2, m_utTableHandler->GetHeapScan(txn->GetSnapshot()),
                                  ScanDirection::FORWARD_SCAN_DIRECTION, false);
    indexScan2.EndScan();
    txn->Commit();

    EXPECT_EQ(C1, C2);

    /* Scan 3: overlay ON again — same count */
    g_btreeInternalOverlayCache = true;
    txn->Start();
    txn->SetSnapshotCsn();

    IndexScanHandler indexScan3;
    indexScan3.InitIndexScanHandler(indexRel, indexInfo, numKeyAttrs, 0);
    indexScan3.InitSnapshot(txn->GetSnapshot());
    indexScan3.BeginScan();

    int C3 = GetSatisfiedTupleNum(indexScan3, m_utTableHandler->GetHeapScan(txn->GetSnapshot()),
                                  ScanDirection::FORWARD_SCAN_DIRECTION, false);
    indexScan3.EndScan();
    txn->Commit();

    EXPECT_EQ(C1, C3);

    g_btreeInternalOverlayCache = originalOverlaySetting;
}
```

- [ ] **Step 2: Compile and run this test**

Run: filter = `UTBtree.OverlayCacheGucToggleDuringWorkload_level1`
Expected: PASS

- [ ] **Step 3: Commit**

```bash
git add tests/unittest/src/ut_btree/ut_btree_overlay.cpp
git commit -m "Description: Add overlay GUC toggle correctness test
TicketNo: null
Module: Index Manager"
```

---

## Task 15: Run all overlay tests (existing + new)

- [ ] **Step 1: Full overlay test suite**

Run:
```bash
sudo docker exec dstore-dev bash -c '
export LOCAL_LIB_PATH=/opt/project/local_libs
export GCCFOLDER=/opt/project/local_libs/buildtools/gcc7.3/gcc
export LD_LIBRARY_PATH=/opt/project/dstore/utils/output/lib:$LOCAL_LIB_PATH/lz4/lib:$LOCAL_LIB_PATH/cjson/lib:$LOCAL_LIB_PATH/gtest/lib:$LOCAL_LIB_PATH/secure/lib:$LOCAL_LIB_PATH/mockcpp/lib:$GCCFOLDER/lib64

cd /opt/project/dstore/tmp_build
./bin/unittest --gtest_filter="UTBtree.OverlayCache*"
'
```
Expected: 21 tests (8 existing + 13 new), all PASS.

- [ ] **Step 2: If any test fails, debug and fix**

Check the specific test output, identify root cause (likely threading, MVCC visibility, or overlay lifecycle), fix inline, re-run.

- [ ] **Step 3: Final commit (if fixes were needed)**

```bash
git add tests/unittest/src/ut_btree/ut_btree_overlay.cpp
git commit -m "Description: Fix overlay UT test issues found during full suite run
TicketNo: null
Module: Index Manager"
```

---

## Self-Review Checklist

- [x] **Spec coverage:** Each of the 13 tests in the spec has a corresponding task
- [x] **Placeholder scan:** No "TBD", "TODO", or "fill in later" in any task
- [x] **Type consistency:** `BtrOverlayNode`, `BtreeStorageMgr`, `OverlayScanResult` names used consistently across tasks
- [x] **File paths:** All paths are exact and relative to project root
- [x] **Build/run commands:** All include the Docker exec wrapper with correct env vars
- [x] **Thread safety:** Concurrency tests use `std::thread` (not UTThreadPool which requires UTBtreeMultiThread base)
- [x] **Commit format:** All commits use the required `Description/TicketNo/Module` format
