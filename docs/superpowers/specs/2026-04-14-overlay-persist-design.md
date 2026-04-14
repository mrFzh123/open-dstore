# Overlay Cache Persistence Design: Move to BtreeStorageMgr

## Date: 2026-04-14

## Problem

Overlay cache (`m_rootOverlay`) is a member of `Btree` class, which is the base class of `BtreeScan`. `BtreeScan` is created and destroyed on every point select query, so the overlay tree is always cold (100% miss rate). The overlay adds overhead (lookup + populate) with zero benefit.

See: `docs/superpowers/specs/2026-04-14-overlay-miss-root-cause.md`

## Solution

Move `m_rootOverlay` from `Btree` (per-query lifetime) to `BtreeStorageMgr` (per-index, relcache lifetime). This allows all `BtreeScan` instances on the same index to share a single overlay tree across queries.

## Design Decisions

| Decision | Choice | Rationale |
|----------|--------|-----------|
| Persistence location | `BtreeStorageMgr` | Already caches B-tree metadata (`m_btrMetaCache`), per-index long-lived, no interface header changes |
| Memory allocation | `BtreeStorageMgr::m_ctx` | Follows existing pattern (`m_btrMetaCache`), auto-freed with smgr |
| Write support | Yes (split/merge invalidation) | Existing `OverlayInvalidateChild` logic reused, only root access path changes |
| Concurrency model | Atomic CAS for root install, relaxed store for children | Works for both per-thread (LSC) and shared relcache modes |

## Data Structure Changes

### BtreeStorageMgr (include/index/dstore_btree.h)

New members:

```cpp
class BtreeStorageMgr : public BaseObject {
    // ... existing members ...

    std::atomic<BtrOverlayNode *> m_rootOverlay{nullptr};

public:
    BtrOverlayNode *GetRootOverlay() const {
        return m_rootOverlay.load(std::memory_order_acquire);
    }

    bool TryInstallRootOverlay(BtrOverlayNode *&expected, BtrOverlayNode *desired) {  // by-ref: updated on CAS failure
        return m_rootOverlay.compare_exchange_strong(
            expected, desired, std::memory_order_acq_rel, std::memory_order_acquire);
    }

    void OverlayTeardown();

    DstoreMemoryContext GetMemoryContext() const { return m_ctx; }
};
```

### Btree class (include/index/dstore_btree.h)

Removals:
- `std::atomic<BtrOverlayNode *> m_rootOverlay` member
- `OverlayTeardown()` declaration
- `OverlayLookupChild()` declaration (dead code after O(1) fix)

### BtrOverlayNode::Allocate

Add optional memory context parameter:

```cpp
static BtrOverlayNode *Allocate(BtrPageType type, uint16 numChildSlots,
                                 DstoreMemoryContext ctx = nullptr) {
    size_t totalSize = sizeof(BtrPageType) + sizeof(uint16) +
                       sizeof(std::atomic<BufferDesc *>) +
                       numChildSlots * sizeof(std::atomic<BtrOverlayNode *>);
    void *mem = ctx ? DstoreMemoryContextAlloc(ctx, totalSize) : DstorePalloc(totalSize);
    // ... rest unchanged
}
```

## Access Path Changes

### SearchBtreeFromInternalPage (dstore_btree_scan.cpp)

Root overlay access changes from `m_rootOverlay` to `GetBtreeSmgr()`:

```cpp
// Before
BtrOverlayNode *currOverlay = m_rootOverlay.load(std::memory_order_acquire);
// After
BtreeStorageMgr *smgr = GetBtreeSmgr();
BtrOverlayNode *currOverlay = smgr->GetRootOverlay();
```

Root populate CAS:

```cpp
// Before
m_rootOverlay.compare_exchange_strong(expected, rootOverlay, ...);
// After
smgr->TryInstallRootOverlay(expected, rootOverlay);
```

All `BtrOverlayNode::Allocate` calls pass `smgr->GetMemoryContext()`.

### OverlayGetChildBuf (dstore_btree_scan.cpp)

No change needed — receives `parentOverlay` as parameter, does not access root.

### OverlayInvalidateChild (dstore_btree.cpp)

One-line change for root access:

```cpp
// Before
BtrOverlayNode *rootOverlay = m_rootOverlay.load(std::memory_order_acquire);
// After
BtrOverlayNode *rootOverlay = GetBtreeSmgr()->GetRootOverlay();
```

### OverlayPopulateChild (dstore_btree.cpp)

Allocation context change:

```cpp
// Before
BtrOverlayNode *childOverlay = BtrOverlayNode::Allocate(pageType, numChildSlots);
// After
BtrOverlayNode *childOverlay = BtrOverlayNode::Allocate(
    pageType, numChildSlots, GetBtreeSmgr()->GetMemoryContext());
```

### Btree destructor

Remove `OverlayTeardown()` call. Overlay no longer owned by `Btree`.

## Lifecycle Management

### Normal cleanup

```
~BtreeStorageMgr()
  -> OverlayTeardown()        // atomic exchange(nullptr) + recursive FreeOverlayNode
  -> ReleaseMetaCache()       // existing
  -> m_ctx released           // all overlay memory reclaimed
```

### Index truncate

```cpp
smgr->OverlayTeardown();     // full tree reset, next query repopulates
```

### Index drop

`DestroyBtreeSmgr` -> `~BtreeStorageMgr()` -> `OverlayTeardown()`. Automatic.

### Split/merge partial invalidation

Existing `OverlayInvalidateChild` logic unchanged. Finds target node under root, frees subtree, sets child slot to nullptr.

## Concurrency Safety

| Operation | Mechanism |
|-----------|-----------|
| Root first populate | CAS (`TryInstallRootOverlay`), loser frees its allocation |
| Child populate | `SetChild` with `memory_order_relaxed` store, idempotent |
| Root teardown | `exchange(nullptr)` atomically detaches, single-thread recursive free |
| Child invalidate | Under parent page write lock, no contention |
| Read overlay | `memory_order_acquire` load, pairs with populate's release |

## File Change Summary

| File | Changes |
|------|---------|
| `include/index/dstore_btree.h` | `BtreeStorageMgr`: add `m_rootOverlay`, `GetRootOverlay()`, `TryInstallRootOverlay()`, `OverlayTeardown()`, `GetMemoryContext()`. `BtrOverlayNode::Allocate`: add ctx param. `Btree`: remove `m_rootOverlay`, `OverlayTeardown()`, `OverlayLookupChild()` |
| `src/index/dstore_btree.cpp` | Add `BtreeStorageMgr::OverlayTeardown()`. Delete `Btree::OverlayTeardown()`, `Btree::OverlayLookupChild()`. Update `OverlayPopulateChild`, `OverlayInvalidateChild` access paths. Remove teardown from `~Btree()` |
| `src/index/dstore_btree_scan.cpp` | `SearchBtreeFromInternalPage`: overlay root via smgr. Remove diagnostic counters (uncommitted) |

### Dead code to remove

- `Btree::OverlayLookupChild` — replaced by O(1) direct GetChild
- Diagnostic counters in `dstore_btree_scan.cpp` — root cause confirmed, not needed

## Expected Impact

- **Before**: overlay 100% miss rate (per-query lifecycle, ~3% CPU in miss path)
- **After**: overlay populated once per index, steady-state hit rate approaching 100% for read-only workloads
- **Estimated saving**: ~2-3% total CPU for 512-concurrent read-only sysbench (eliminating redundant `ReadAndCheckBtrPage` calls on internal pages)
