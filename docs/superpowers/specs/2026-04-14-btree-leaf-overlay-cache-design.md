# B-Tree Leaf Overlay Cache Design

## Overview

Extend the existing B-tree Internal Node Overlay Cache to also cache leaf nodes, creating a unified overlay cache that mirrors the complete B-tree structure. This design prioritizes architectural completeness and correctness over memory optimization.

**Date**: 2026-04-14
**Status**: Design (Revision 1)
**Author**: Claude Opus 4.6 with fzh

---

## Background

The current overlay cache implementation (commit `26577ef`) caches only internal B-tree nodes. In the sysbench OLTP test scenario (2-level B-tree: Root → Leaf), this provides minimal benefit because:

- Only 1 internal node (Root) is cached
- ~100-125 leaf nodes are not cached
- Buffer pool hash lookup on leaf access remains the bottleneck

**Goal**: Create a unified overlay cache that handles both internal and leaf nodes.

---

## Architecture

### Current State

```
Btree
├── m_rootOverlay: atomic<BtrInternalOverlayNode*>
└── Only caches INTERNAL_PAGE nodes

Traversal: Root (cached) → Internal (cached) → Leaf (NOT cached, disk read)
```

### Proposed Architecture

```
Btree
├── m_rootOverlay: atomic<BtrOverlayNode*>
└── Caches ALL node types (INTERNAL_PAGE and LEAF_PAGE)

BtrOverlayNode (unified structure)
├── pageType: INTERNAL_PAGE or LEAF_PAGE
├── bufDesc: weak reference to BufferDesc*
├── lsn: for staleness validation
└── child[]: empty for LEAF_PAGE, populated for INTERNAL_PAGE

Traversal: Root (cached) → Internal (cached) → Leaf (cached)
```

---

## Data Structure

### Core Structure

```cpp
struct BtrOverlayNode {
    BtrPageType pageType;              // INTERNAL_PAGE or LEAF_PAGE
    uint16 m_childCount;               // Number of child slots (0 for leaf)
    std::atomic<BufferDesc *> bufDesc; // Weak ref to real B-tree node's BufDesc
    // Note: lsn field reserved for future use - not used in Phase 1
    // uint64_t lsn;
    std::atomic<BtrOverlayNode *> child[];  // Variable-length, empty for leaf nodes

    static BtrOverlayNode *Allocate(BtrPageType type, uint16 numChildSlots);
    inline void SetChild(uint16 off, BtrOverlayNode *childNode);
    inline BtrOverlayNode *GetChild(uint16 off) const;
    inline void UpdateBufDesc(BufferDesc *newBufDesc);
    inline BufferDesc *GetBufDesc() const;
    inline bool IsLeaf() const;
};
```

### Memory Layout

```
[pageType][m_childCount][bufDesc][child[0]][child[1]]...[child[N-1]]
    1B        2B          8B          8B each
```

For leaf nodes: `numChildSlots = 0`, so no child array is allocated.

### Key Changes

1. **Rename**: `BtrInternalOverlayNode` → `BtrOverlayNode`
2. **Add**: `pageType` field to distinguish internal vs leaf
3. **Preserve**: All existing helper methods work unchanged
4. **Reserved**: `lsn` field is reserved for future enhanced staleness detection (not used in Phase 1)

---

## Staleness Detection

### Validation Logic

```cpp
// In OverlayGetChildBuf, after finding childOverlay:
if (childOverlay != nullptr) {
    BufferDesc *cachedBuf = childOverlay->GetBufDesc();

    // Step 1: Check bufDesc is not null (catches buffer eviction)
    if (cachedBuf != nullptr) {

        // Step 2: Check pageId matches (catches most staleness)
        if (cachedBuf->GetPageId() == childPageId) {

            // Step 3: Check page type matches (catches type changes)
            BtrPage *page = static_cast<BtrPage *>(cachedBuf->GetPage());
            BtrPageLinkAndStatus *linkAndStatus = page->GetLinkAndStatus();
            bool typeMatches = linkAndStatus->TestType(childOverlay->IsLeaf() ?
                                                        BtrPageType::LEAF_PAGE :
                                                        BtrPageType::INTERNAL_PAGE);
            if (typeMatches) {
                // All checks passed - cache hit
                UnpinBuffer(parentBuf);
                return cachedBuf;
            }
        }
    }
}
// Any check failed - fall through to disk read (miss)
```

### Detection Matrix

| Scenario | Detection Method | Action |
|----------|------------------|--------|
| Buffer evicted | bufDesc == nullptr check | Disk read, populate fresh |
| PageId mismatch | pageId comparison | Disk read, invalidate entry |
| Type mismatch | pageType field check | Disk read, invalidate entry |
| **Future**: Page modified | LSN comparison (Phase 2) | Disk read, update entry |

### Validation Order

The validation order is critical for correctness:
1. **bufDesc null check** - Must be first; dereferencing nullptr crashes
2. **pageId comparison** - Catches page reuse, most staleness
3. **type comparison** - Catches rare case where page type changes (e.g., during page reuse)

---

## Invalidation Logic

### Invalidation Triggers

| Event | Behavior | Implementation Note |
|-------|----------|---------------------|
| Internal split | Invalidate old child overlay | Existing code in `AddTupleToInternal` |
| Leaf split | No new invalidation needed | Leaf splits don't change parent's reference to original leaf |
| Root split | Reset m_rootOverlay | Existing code in `CreateNewInternalRoot` |
| Page merge | Invalidate merged page overlay | Existing code in delete path |

### Leaf Split Behavior Clarification

When a leaf page splits:
1. A new right sibling leaf is allocated
2. Some tuples migrate to the right leaf
3. The **original leaf page remains at the same pageId**
4. The parent gets a **new downlink** to the right sibling

**Key insight**: The parent's reference to the original leaf does NOT change. The original leaf's pageId remains valid. Therefore, **no invalidation is needed for leaf splits** in the overlay cache.

The new right sibling leaf will be cached on first access (lazy population).

### Root Split Behavior

When the root splits and becomes an internal node:
1. The old root page may become a leaf (if it was a leaf root)
2. `m_rootOverlay` is reset to nullptr
3. The new overlay tree builds lazily on next traversal

This existing behavior is preserved.

---

## API Changes

### Populate Logic Extension

**Before**:
```cpp
if (linkAndStatus->TestType(BtrPageType::INTERNAL_PAGE)) {
    (void)OverlayPopulateChild(parentOverlay, childOffset, childBuf);
}
```

**After**:
```cpp
if (linkAndStatus->TestType(BtrPageType::INTERNAL_PAGE) ||
    linkAndStatus->TestType(BtrPageType::LEAF_PAGE)) {
    (void)OverlayPopulateChild(parentOverlay, childOffset, childBuf);
}
```

### Populate Implementation

```cpp
RetStatus Btree::OverlayPopulateChild(BtrOverlayNode *parentOverlay, uint16 childOff,
                                      BufferDesc *childBuf)
{
    BtrPage *childPage = static_cast<BtrPage *>(childBuf->GetPage());
    BtrPageLinkAndStatus *linkAndStatus = childPage->GetLinkAndStatus();
    BtrPageType pageType = linkAndStatus->GetPageType();

    // Calculate child slots:
    // - INTERNAL_PAGE: count pivot tuples (maxOffset - firstDataOffset + 1)
    // - LEAF_PAGE: 0 (no children)
    uint16 numChildSlots = 0;
    if (pageType == BtrPageType::INTERNAL_PAGE) {
        OffsetNumber maxOff = childPage->GetMaxOffset();
        OffsetNumber firstOff = linkAndStatus->GetFirstDataOffset();
        numChildSlots = static_cast<uint16>(maxOff - firstOff + 1);
    }
    // For LEAF_PAGE: numChildSlots remains 0

    BtrOverlayNode *childOverlay = BtrOverlayNode::Allocate(pageType, numChildSlots);
    if (STORAGE_VAR_NULL(childOverlay)) {
        return DSTORE_SUCC;  // Silent fail — feature doesn't break traversal
    }

    childOverlay->UpdateBufDesc(childBuf);
    parentOverlay->SetChild(childOff, childOverlay);
    return DSTORE_SUCC;
}
```

### Key Point

For **leaf nodes**, `numChildSlots = 0` means:
- No memory is allocated for the child array
- `m_childCount = 0`
- `IsLeaf()` returns true
- The overlay node holds only `pageType`, `m_childCount`, and `bufDesc` (~11 bytes total)

---

## File Changes

| File | Change |
|------|--------|
| `include/index/dstore_btree.h` | Rename `BtrInternalOverlayNode` → `BtrOverlayNode`, add `pageType` field |
| `src/index/dstore_btree.cpp` | Update all references to use `BtrOverlayNode`, update `Allocate()` size calculation |
| `src/index/dstore_btree_scan.cpp` | Extend populate condition to include `LEAF_PAGE` |
| `src/config/dstore_config.cpp` | Optional: Rename GUC `g_btreeInternalOverlayCache` → `g_btreeOverlayCache` |

### GUC Renaming (Optional)

The GUC parameter `g_btreeInternalOverlayCache` becomes semantically incorrect when caching leaf nodes. Renaming to `g_btreeOverlayCache` is recommended but not required:

- **Pros**: Clearer semantics, less confusing for users
- **Cons**: Requires config file changes, breaks backward compatibility

Decision: Defer to implementation. Both names work correctly.

---

## Testing Strategy

### Unit Tests

1. **Cold Start**: Verify overlay is nullptr on new Btree
2. **Leaf Populate**: Verify leaf nodes are cached after traversal
   - After traversing a 2-level B-tree, verify at least one leaf overlay exists
   - Verify leaf overlay has `pageType = LEAF_PAGE` and `m_childCount = 0`
3. **Staleness Detection**: Verify type mismatch is detected
   - Simulate page reuse where page type changes
   - Verify validation logic catches type mismatch and falls back to disk read
4. **Correctness Equivalence**: Compare results with overlay ON vs OFF
   - Scan identical indexes with GUC on/off
   - Results must be byte-for-byte identical
5. **Leaf Split**: Verify overlay behavior on leaf split
   - After leaf split, verify original leaf's overlay entry remains valid
   - Verify new right sibling is cached on first access
6. **Memory Leaks**: Verify no leaks using ASan build
   - Create/destroy Btree objects repeatedly
   - Verify no memory growth with ASan
7. **Buffer Pool Interaction**: Verify weak reference behavior
   - Force buffer pool eviction of a cached leaf
   - Verify staleness detection catches evicted buffer

### Performance Validation

- Compare QPS with overlay ON vs OFF in sysbench read_only scenario
- Target: 10-25% improvement (conservative estimate)
- Metrics: QPS, latency (p50, p95, p99), CPU utilization

---

## Write Path Interaction

### Overlay Cache and Modifications

The overlay cache is primarily optimized for **read-heavy workloads**. For write operations:

| Operation | Overlay Behavior |
|-----------|-----------------|
| INSERT | Write path acquires buffer lock normally; overlay weak ref doesn't interfere |
| UPDATE | Same as INSERT; overlay may become stale if page is modified |
| DELETE | Same as INSERT; overlay entry invalidated when page is merged/emptied |
| Leaf Split | Original leaf's overlay remains valid (pageId unchanged) |

### Key Points

1. **Weak references**: Overlay holds `BufDesc*` but doesn't pin buffers. The buffer pool remains authoritative.
2. **Write lock precedence**: Write operations acquire exclusive buffer locks; overlay lookups only use shared locks.
3. **Staleness tolerance**: If a cached leaf is modified, the overlay entry remains valid as long as the pageId hasn't changed. The data may be slightly stale, but correctness is maintained through normal buffer pool mechanisms.

---

## Risks and Mitigations

| Risk | Mitigation |
|------|------------|
| Stale cache leads to wrong data | PageId + type validation ensures correctness; weak references defer to buffer pool |
| Leaf split behavior confusion | Clarified: original leaf pageId unchanged, no invalidation needed |
| Memory overhead increase | ~11 bytes per leaf node, acceptable per requirements |
| Concurrent access race conditions | Atomic operations on `m_rootOverlay` and child pointers; existing concurrency model |

---

## References

1. Original internal node overlay cache design: `docs/desgin/inmemory/2026-03-28-btree-internal-node-overlay-cache.md`
2. Requirements document: `docs/requirement/btree_overlay_cache_leaf_nodes.md` (exists at `/mnt/d/dstore/docs/requirement/`)
3. Current implementation: commit `26577ef`
4. Sysbench test documentation: `docs/tests/sysbench/README.md`
