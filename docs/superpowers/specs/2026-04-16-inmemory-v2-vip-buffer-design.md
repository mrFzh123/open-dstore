---
name: Inmemory V2 VIP Buffer Design
date: 2026-04-16
status: approved
---

# Inmemory V2 - VIP Buffer 设计文档

## 1. 目标

为 B-tree 非叶节点提供专用的常驻内存缓冲区（VIP Buffer），消除普通 buffer pool 中的 hashtable 查找、pin/unpin、LRU 竞争等开销，提升 B-tree 遍历性能。

## 2. 设计决策

| 决策点 | 选择 |
|--------|------|
| VIP Buffer 内容 | 独立迷你 buffer pool，复用完整 BufferDesc 结构 |
| 内存分配 | 实例启动时预分配 2GB 连续内存 |
| 生命周期 | 全局单例，所有 B-tree 共用，先到先得 |
| 加载时机 | 懒加载（按需从磁盘读取） |
| 空间不足 | 直接 panic，不回退普通 buffer pool |
| 持久化 | 不持久化，重启后懒加载重建 |
| 脏页处理 | 复用现有 background writer 刷盘，WAL 照常 |
| 适用范围 | 所有 index 的非叶节点 |
| 叶节点 | 走普通 buffer pool，不经过 VIP Buffer |
| 映射方式 | 线性探测哈希表，无锁读，CAS 写 |

## 3. 整体架构

```
                          B-tree 遍历请求
                               |
                          +---------+
                          | 叶节点?  |
                          +----+----+
                         yes/    \no
                  普通 buffer pool  VIP Buffer
                  (BufMgr::Read)   (快速路径)
                       |               |
                  +----v----+   +------v------+
                  | HashTable|   | VIP HashTable|
                  | 4096 锁  |   | 无锁 CAS    |
                  +----+----+   +------+------+
                       |               |
                  +----v----+   +------v------+
                  | LRU 淘汰 |   | 常驻不淘汰   |
                  | pin/unpin|   | 无 pin 操作  |
                  +----+----+   +------+------+
                       |               |
                  +----v----+   +------v------+
                  | MemChunk |   | VipMemChunk |
                  |(动态大小) |   |(固定 2GB)   |
                  +---------+   +-------------+
```

## 4. 内存布局

2GB 连续内存分为四个区域：

```
+------------------------------------------------------------------+
| VIP HashTable | BufferDesc 数组 | BufBlock 数组 | BufferDescController 数组 |
| (映射表)       | (完整结构)       | (页面数据)     | (IO 控制器)               |
+------------------------------------------------------------------+
```

### 4.1 各区域大小估算

| 区域 | 单个大小 | 数量 | 总大小 |
|------|---------|------|--------|
| VIP HashTable entry | 24 字节 | 1M | ~24MB |
| BufferDesc | ~640 字节（含对齐） | 240K | ~150MB |
| BufBlock | 8KB (BLCKSZ) | 240K | ~1.88GB |
| BufferDescController | ~128 字节 | 240K | ~30MB |

实际 BufferDesc/BufBlock/Controller 数量根据 2GB 总量减去哈希表后动态计算，大约可容纳 **240K 页**。

### 4.2 与 BufferMemChunk 的对比

| 对比项 | BufferMemChunk | VipBuffer |
|--------|---------------|-----------|
| 页面查找 | 全局 HashTable + 4096 分区锁 | VIP HashTable + 无锁 CAS |
| 页面淘汰 | LRU 管理 | 不淘汰 |
| 引用计数 | pin/unpin 原子操作 | 不需要 |
| 脏页管理 | dirty page queue (5 slot) | 复用相同机制 |
| 扩缩容 | 支持 | 固定大小 |

## 5. 数据结构

### 5.1 VIP 哈希表条目

```cpp
struct VipHashEntry {
    PageId      pageId;    // key：页面标识
    BufferDesc* desc;      // value：指向 BufferDesc 的指针
    bool        occupied;  // slot 是否被占用
};
```

### 5.2 VIP Buffer 管理器

```cpp
class VipBuffer {
public:
    // 初始化：分配 2GB 内存，设置内存布局
    RetStatus Init();

    // 核心读接口：B-tree 遍历时调用
    BufferDesc* Read(PdbId pdbId, PageId pageId);

    // 分配一个空闲 slot
    BufferDesc* AllocSlot();

    // 哈希表操作
    BufferDesc* HashTableLookup(PageId pageId);
    bool        HashTableInsertCAS(PageId pageId, BufferDesc* desc);

    // 判断 desc 是否属于 VIP Buffer
    bool IsVipBufferDesc(BufferDesc* desc);

    // 关闭时刷盘所有脏页
    RetStatus FlushAllDirtyPages();

    // 关闭时释放内存
    void Destroy();

private:
    char*          m_rawMemory;       // 2GB 连续内存起始地址
    VipHashEntry*  m_hashTable;       // 映射表
    uint32         m_hashTableSize;   // 映射表容量（1M）
    BufferDesc*    m_bufferDescs;     // BufferDesc 数组
    BufBlock       m_bufferBlocks;    // 页面数据起始
    BufferDescController* m_controllers;
    uint32         m_totalSlots;      // 总 slot 数
    atomic<uint32> m_nextFree;        // 下一个空闲 slot 索引
};
```

### 5.3 全局实例

VipBuffer 作为全局单例，与 BufMgr 同级：

```cpp
VipBuffer* g_vipBuffer;
```

## 6. 核心操作

### 6.1 查找非叶节点（HashTableLookup）

```
输入: pageId
输出: BufferDesc* 或 nullptr

1. hash = hash_func(pageId)
2. slot = hash % m_hashTableSize
3. while (m_hashTable[slot].occupied) {
       if (m_hashTable[slot].pageId == pageId)
           return m_hashTable[slot].desc     // 命中
       slot = (slot + 1) % m_hashTableSize   // 线性探测
   }
4. return nullptr                            // 未命中
```

- 无锁：读操作不修改哈希表，只比较 pageId
- O(1) 平均：负载因子 < 0.1%，几乎不需要探测

### 6.2 分配空闲 slot（AllocSlot）

```
输入: 无
输出: BufferDesc* 或 panic

1. idx = m_nextFree.fetch_add(1)         // 原子递增
2. if (idx >= m_totalSlots)
       panic("VIP buffer space exhausted")
3. desc = &m_bufferDescs[idx]
4. desc->InitBufferDesc(m_bufferBlocks + idx * BLCKSZ, m_controllers + idx)
5. return desc
```

### 6.3 加载页面（Read）

```
输入: pdbId, pageId
输出: BufferDesc*

1. desc = HashTableLookup(pageId)
2. if (desc != nullptr)
       return desc                         // 已缓存

3. desc = AllocSlot()                     // 分配 slot

4. desc->bufTag = {pageId, pdbId}
5. desc->state |= BUF_IO_IN_PROGRESS

6. if (!HashTableInsertCAS(pageId, desc)) {
       // 另一个线程已先加载同一页
       // 第一版不回收浪费的 slot（240K 容量远超需求），后续版本可加回收机制
       desc = HashTableLookup(pageId)
       wait until desc->state & BUF_VALID
       return desc
   }

7. ReadPageFromDisk(pdbId, pageId, desc->bufBlock)  // 复用现有磁盘 I/O 函数

8. desc->state &= ~BUF_IO_IN_PROGRESS
9. desc->state |= BUF_VALID

10. return desc
```

### 6.4 对比普通 BufMgr::Read

```
普通 BufMgr::Read:
  HashTable查找(4096分区锁) -> 未命中 -> AllocBuffer(LRU淘汰/pin) -> IO -> HashTable插入(4096分区锁) -> pin -> 返回

VipBuffer::Read:
  HashTable查找(无锁) -> 未命中 -> AllocSlot(原子递增) -> IO -> HashTable插入(CAS) -> 返回
```

省掉了：pin/unpin、LRU 竞争、4096 分区锁。

## 7. B-tree 集成

### 7.1 修改 DescendToLeaf 路径

```
BtreeScan::DescendToLeaf(key):

  currentPageId = GetRootPageId()

  while (currentLevel > 0):
-     bufDesc = bufMgr->Read(pdbId, currentPageId, LW_SHARED)
+     bufDesc = g_vipBuffer->Read(pdbId, currentPageId)
      page = bufDesc->GetPage()
      childPageId = BinarySearch(page, key)
      currentPageId = childPageId
-     bufMgr->UnlockAndRelease(bufDesc)
+     // 无需 unpin/release

  // 到达叶节点，走普通 buffer pool
  leafBufDesc = bufMgr->Read(pdbId, currentPageId, LW_SHARED)
  return leafBufDesc
```

循环条件 `level > 0` 天然区分非叶和叶节点，不需要额外判断逻辑。

### 7.2 B-tree 分裂时注册新非叶节点

```
1. newDesc = g_vipBuffer->AllocSlot()
2. InitIndexPage(newDesc->bufBlock, INTERNAL_PAGE)
3. g_vipBuffer->HashTableInsert(newPageId, newDesc)
4. 记录 WAL（照常）
5. newDesc->state |= BUF_CONTENT_DIRTY
```

## 8. 并发控制

### 8.1 各操作场景的锁策略

| 场景 | 锁 | 说明 |
|------|-----|------|
| 查找非叶节点（哈希表） | 无锁读 | 只比较 pageId，不做修改 |
| 读取页面内容 | contentLwLock (SHARED) | 多线程可并发读同一非叶节点 |
| 修改非叶节点（分裂） | contentLwLock (EXCLUSIVE) | 阻塞该页面的其他读写 |
| 哈希表插入 | CAS 原子操作 | 保证同一 pageId 只有一个 entry |
| 分配 slot | atomic fetch_add | 无锁递增 m_nextFree |
| 脏页刷盘 | contentLwLock (SHARED) | 不阻塞正常读操作 |

### 8.2 同一页面的并发读写

依赖 contentLwLock（与普通 buffer pool 行为一致）：

- 读：LW_SHARED，多线程可并发
- 写：LW_EXCLUSIVE，阻塞其他读写
- 脏页刷盘：LW_SHARED，不阻塞读

### 8.3 两个线程同时加载同一页面

通过 HashTableInsertCAS 保证只有一个线程成功加载：
- 成功的线程：从磁盘加载页面，标记 VALID
- 失败的线程：等待页面加载完成后返回同一个 BufferDesc

### 8.4 哈希表无锁读的安全性

- `occupied == false` 的 slot 不会被读，读线程跳过继续探测
- `occupied` 从 false -> true 是 CAS 原子操作，读线程要么看到 false（跳过），要么看到 true + 完整的 pageId

## 9. 脏页管理与 WAL

### 9.1 非叶节点变脏的场景

| 场景 | 操作 |
|------|------|
| 子节点分裂 | 父节点插入新 key + downlink |
| 根分裂 | 创建新根 |
| 页面合并/删除 | 父节点删除 downlink |

### 9.2 脏页刷盘

复用现有 background writer 机制。VIP Buffer 的 BufferDesc 与普通 BufferDesc 结构相同，可以直接加入现有的脏页队列。

判断 desc 是否属于 VIP Buffer：通过指针范围判断 `g_vipBuffer->IsVipBufferDesc(desc)`。

### 9.3 WAL

不做任何修改。非叶节点的修改照常记录 WAL，WAL 先于数据页刷盘的顺序由 background writer 保证。

## 10. 启动与恢复

### 10.1 实例启动

```
1. g_vipBuffer = new VipBuffer()
2. g_vipBuffer->Init()              // 分配 2GB，初始化内存布局和哈希表
3. 不做任何页面加载（懒加载）
```

### 10.2 实例关闭

```
1. g_vipBuffer->FlushAllDirtyPages()  // 刷盘所有脏页
2. g_vipBuffer->Destroy()             // 释放 2GB 内存
```

### 10.3 崩溃恢复

VIP Buffer 是纯缓存层，不需要特殊恢复逻辑：
1. 重启后 VIP Buffer 初始化为空
2. WAL 重放阶段走普通 BufMgr::Read，正常恢复
3. 恢复完成后，业务请求触发懒加载，逐渐热身

## 11. 文件划分

### 11.1 实现约束

新增代码尽量放在新文件中，减少与现有代码的合并冲突。

### 11.2 新增文件

| 文件 | 职责 |
|------|------|
| `include/buffer/dstore_vip_buffer.h` | VipBuffer 类声明、VipHashEntry 结构 |
| `src/buffer/dstore_vip_buffer.cpp` | VipBuffer 实现（Init、Read、Lookup、HashTable 操作、AllocSlot、Destroy） |
| `tests/unittest/buffer/test_vip_buffer.cpp` | VIP Buffer UT 测试用例 |

### 11.3 修改文件（最小化修改）

| 文件 | 修改内容 |
|------|---------|
| `src/index/dstore_btree_scan.cpp` | DescendToLeaf 中非叶节点改走 `g_vipBuffer->Read()`，去掉 UnlockAndRelease |
| `src/index/dstore_btree.cpp` | B-tree 分裂产生新非叶节点时调用 `g_vipBuffer->AllocSlot()` + `HashTableInsert()` |
| `src/framework/` (实例启动) | 启动时 `g_vipBuffer->Init()` |
| `src/framework/` (实例关闭) | 关闭时 `g_vipBuffer->FlushAllDirtyPages()` + `g_vipBuffer->Destroy()` |

## 12. 哈希冲突分析

VIP HashTable 使用线性探测法处理冲突。

- 哈希表容量：1M entries
- 预期非叶节点数：~500-1000 页（sysbench 128 表 x 25000 行）
- 负载因子：0.05%
- 平均探测次数：~1.0003 次

冲突概率极低，线性探测在此场景下开销几乎为零，且连续内存访问对 CPU cache 友好。

## 13. 测试计划

### 13.1 UT 单元测试

编译与运行方式参照 `docs/tests/UT/README.md`，必须在 Docker 容器 `dstore-dev` 内执行。

#### 编译

```bash
sudo docker exec dstore-dev bash -c '
export LOCAL_LIB_PATH=/opt/project/local_libs
cd /opt/project/dstore
rm -rf tmp_build
bash build.sh -m debug -co "-DENABLE_UT=ON"
'
```

#### 新增 UT 测试用例

新增测试文件 `tests/unittest/buffer/test_vip_buffer.cpp`，覆盖：

| 测试用例 | 验证内容 |
|---------|---------|
| VipBufferInit | Init 成功分配内存，布局正确 |
| VipBufferAllocSlot | 分配 slot 返回有效 BufferDesc，连续分配 idx 递增 |
| VipBufferAllocExhaust | 分配超过 m_totalSlots 时 panic |
| VipHashTableInsertLookup | 插入后能查到，未插入的查不到 |
| VipHashTableConflict | 两个不同 pageId 哈希冲突时线性探测正确 |
| VipHashTableInsertCAS | 两个线程同时 CAS 插入同一 pageId，只有一个成功 |
| VipBufferReadHit | 已缓存页面直接返回 |
| VipBufferReadMiss | 未缓存页面从磁盘加载并缓存 |
| VipBufferConcurrentRead | 多线程并发读同一非叶节点 |
| VipBufferConcurrentLoadSamePage | 多线程同时加载同一页面，只加载一次 |
| VipBufferIsVipBufferDesc | 正确区分 VIP 和普通 BufferDesc |
| VipBufferDirtyPage | 脏页标记和刷盘 |
| VipBufferDestroy | 关闭时正确释放内存 |

#### 运行

```bash
sudo docker exec dstore-dev bash -c '
export LOCAL_LIB_PATH=/opt/project/local_libs
export GCCFOLDER=/opt/project/local_libs/buildtools/gcc7.3/gcc
export LD_LIBRARY_PATH=/opt/project/dstore/utils/output/lib:$LOCAL_LIB_PATH/lz4/lib:$LOCAL_LIB_PATH/cjson/lib:$LOCAL_LIB_PATH/gtest/lib:$LOCAL_LIB_PATH/secure/lib:$LOCAL_LIB_PATH/mockcpp/lib:$GCCFOLDER/lib64

cd /opt/project/dstore/tmp_build
./bin/unittest --gtest_filter="*VipBuffer*.*"
'
```

### 13.2 Sysbench OLTP 基准测试

编译与运行方式参照 `docs/tests/sysbench/README.md`，必须在 Docker 容器 `dstore-dev` 内执行，**必须使用 Release 模式**。

#### 编译

```bash
sudo docker exec dstore-dev bash -c '
export LOCAL_LIB_PATH=/opt/project/local_libs
cd /opt/project/dstore
rm -rf tmp_build
bash build.sh -m release -co "-DENABLE_TEST=ON -DDSTORE_TEST_TOOL=ON -DENABLE_TPCC=ON"
'
```

#### 测试场景

| 场景 | config.json mode | 说明 |
|------|-----------------|------|
| 只读 | `read_only` | 验证非叶节点遍历路径正确性 |
| 只写 | `write_only` | 验证 B-tree 分裂时 VIP Buffer 注册正确 |
| 读写混合 | `read_write` | 验证并发读写正确性 |

#### 运行

```bash
sudo docker exec dstore-dev bash -c '
export LOCAL_LIB_PATH=/opt/project/local_libs
export GCCFOLDER=/opt/project/local_libs/buildtools/gcc7.3/gcc
export LD_LIBRARY_PATH=/opt/project/dstore/utils/output/lib:$LOCAL_LIB_PATH/lz4/lib:$LOCAL_LIB_PATH/cjson/lib:$LOCAL_LIB_PATH/gtest/lib:$LOCAL_LIB_PATH/secure/lib:$GCCFOLDER/lib64

cd /opt/project/dstore/tmp_build
cp config.json guc.json dstore_conf.json bin/
cd bin
./sysbenchtest
'
```

#### 验证标准

- Sysbench 三种模式（read_only / read_write / write_only）均正常完成，无 crash/assert
- 对比开启/关闭 VIP Buffer 的 TPS 指标，确认非叶节点访问路径开销降低
