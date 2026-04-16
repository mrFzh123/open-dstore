# Overlay UT Quality Hardening Design

**Date**: 2026-04-16
**Status**: Draft
**Scope**: Add 13 new UT tests to harden B-tree overlay cache quality across structural, concurrency, and stress dimensions.

## Background

The B-tree overlay cache (`g_btreeInternalOverlayCache`) caches VIP page data copies in internal nodes to accelerate tree traversal. Recent commits added concurrency safety mechanisms (SeqLock, OverlayReadGuard RAII, active-reader drain), but the existing 8 overlay tests are all single-threaded and only verify scan-level correctness. This spec adds comprehensive coverage for the new mechanisms and fills structural/stress gaps.

## Design

All new tests are added to the existing file `tests/unittest/src/ut_btree/ut_btree_overlay.cpp` using the `TEST_F(UTBtree, ...)` fixture. Tests follow the existing `_level0`/`_level1` naming convention.

Concurrency tests use the existing `UTThreadPool` infrastructure from `ut_btree/ut_btree_multi_thread.h` with 2-4 threads.

### Layer 1: Structural Verification (level0) — 4 tests

These tests directly inspect overlay node contents via `BtreeStorageMgr` public API.

#### Test 1: `OverlayCacheStructuralVerifyAfterInsert_level0`

- Insert 500 rows, create index, perform full forward scan
- Access overlay via `smgr->GetRootOverlay()`
- Assert root overlay non-null, `pageType == INTERNAL_PAGE`, `m_childCount > 0`
- For each child slot: verify populated children have `HasVipPage() == true` and valid `vipPageId`
- Verify at least one child is populated (scan traversed the tree)

#### Test 2: `OverlayCacheLazyPopulationVerify_level0`

- Insert 500 rows (enough for multi-level tree), create index, but do NOT scan
- Verify `smgr->GetRootOverlay() == nullptr` (lazy, not eager)
- Call `GetNextTuple` exactly once
- Verify root overlay is now non-null (lazy population triggered)
- Note: if root is a leaf (tree level 0), overlay stays nullptr — test passes in that case as it just verifies lazy behavior

#### Test 3: `OverlayCacheVipPageDataIntegrity_level0`

- Scan and obtain root overlay's VIP page
- Read the same root page from buffer pool
- Compare page headers (LSN, level, key count) — must match
- Verify `GetVipPageId()` returns the correct PageId

#### Test 4: `OverlayCacheDestroyClearsRoot_level0`

- Populate overlay (scan), verify non-null root
- Call `smgr->OverlayTeardown()`
- Verify `smgr->GetRootOverlay() == nullptr`
- Perform another scan — overlay should repopulate and return correct results
- Note: uses 500 rows to ensure multi-level tree where overlay is meaningful

### Layer 2: Concurrency Safety (level1) — 5 tests

These tests use 2-4 threads via `UTThreadPool` to verify race-condition safety.

#### Test 5: `OverlayCacheConcurrentScans_level1`

- Pre-fill 500 rows, create index
- Start 4 threads, each performs full forward scan and counts tuples
- All 4 counts must be identical
- After all threads complete, verify overlay teardown succeeds without hanging (indirect proof that `m_overlayActiveReaders` drained to 0)

#### Test 6: `OverlayCacheConcurrentScanInsert_level1`

- Pre-fill 200 rows, create index
- Thread 1-2: forward scan, count tuples
- Thread 3: insert 100 new rows
- Thread 4: backward scan, count tuples
- All threads must complete without crash/assert
- Scan threads must return valid counts (may differ due to MVCC visibility)

#### Test 7: `OverlayCacheConcurrentScanDelete_level1`

- Pre-fill 200 rows, create index
- Thread 1-2: forward scans
- Thread 3: delete tuples from scan results
- Thread 4: concurrent forward scan
- Verify no crashes, all scans complete, delete thread deletes expected count

#### Test 8: `OverlayCacheRapidInsertScanCycles_level1`

- 4 threads each iterate: insert batch -> scan -> verify count -> repeat (5 iterations each)
- Verify all iterations complete without crash
- Overlay remains consistent throughout

#### Test 9: `OverlayCacheTeardownDuringRead_level1`

- Populate overlay (scan once)
- Thread 1: loop performing `GetNextTuple` scans
- Thread 2: after short delay, call `smgr->OverlayTeardown()`
- Verify no SIGSEGV/UAF — OverlayReadGuard ensures teardown waits for readers to drain
- Scan thread completes gracefully (may fall back to buffer pool path)

### Layer 3: Stress & Scale (level1) — 4 tests

#### Test 10: `OverlayCacheLargeDatasetCorrectness_level1`

- Insert 10,000 rows, create index
- Forward scan then backward scan
- Verify both counts match within 5% (forward vs backward)
- Cross-check against overlay-disabled `GetSatisfiedTupleNum`
- Verify overlay structure: root non-null, multiple levels populated

#### Test 11: `OverlayCacheSplitStorm_level1`

- Start empty, insert 5,000 rows in one transaction (tree grows from level 0 to 3+)
- After every 1,000 rows: scan and verify count
- Verify overlay remains consistent through cascading splits

#### Test 12: `OverlayCacheDeleteReinsertCycle_level1`

- Insert 500 rows, create index, scan (count = N1)
- Delete 100 rows, scan (count = N1 - 100)
- Reinsert 200 rows, scan (count = N1 + 100)
- Verify overlay still active/consistent through the cycle
- Final on/off equivalence check

#### Test 13: `OverlayCacheGucToggleDuringWorkload_level1`

- Insert 500 rows, create index
- Scan with overlay=ON (count = C1)
- Disable GUC, scan (count still C1)
- Re-enable GUC, scan (count still C1)
- Toggling must not corrupt overlay state or scan results

## Test Infrastructure Requirements

### Overlay Access Helpers

Add to `BtreeOverlayTestScan` helper class (already exists in the test file):
- Method to recursively walk overlay tree and count nodes
- Method to verify overlay node structure (pageType, childCount, vipPage validity)

### Concurrency Test Pattern

```
void ThreadFunc(UTBtree *test) {
    // Each thread: build thread-local UTTableHandler via ThdUtTableHandler,
    // create own transaction + snapshot, scan, count, commit
}

UTThreadPool pool(threadCount);
for (int i = 0; i < threadCount; i++) {
    pool.Submit(ThreadFunc, this);
}
pool.WaitAll();
```

Each thread creates its own transaction and snapshot — no shared mutable state except the overlay cache (which is the system under test). Per-thread `UTTableHandler` is obtained via the existing `ThdUtTableHandler` mechanism from `ut_btree_multi_thread.h`.

## Scope Constraints

- All tests in single file: `tests/unittest/src/ut_btree/ut_btree_overlay.cpp`
- 2-4 threads for concurrency tests
- No new test infrastructure files — reuse existing `UTThreadPool` and `UTBtree` helpers
- Tests must pass in Docker `dstore-dev` container (GCC 7.3)

## Success Criteria

- All 13 new tests + 8 existing tests pass (21 total)
- No crashes, asserts, or memory errors under ASan
- Concurrency tests demonstrate no race conditions ( OverlayReadGuard/active-reader drain working correctly)
- Structural tests directly verify overlay node contents, not just scan results
