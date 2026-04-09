# Dstore Sysbench OLTP 基准测试

## 概述

sysbenchtest 模块模拟标准 sysbench `oltp_*` 脚本行为，直接调用 Dstore 存储引擎 API（Heap/Btree/Transaction 接口），无需 MySQL/PostgreSQL 依赖，用于评估 Dstore 在 OLTP 场景下的吞吐量（TPS/QPS）和延迟。

---

## 运行方法

通过 `tests/build_and_run_sysbenchtest.sh` 一键编译并运行。该脚本**必须在 Docker 容器 `dstore-dev` 内执行**（容器为 Ubuntu 20.04，宿主机 WSL Ubuntu 24.04 的 glibc 不兼容）。

### 基本用法

```bash
docker exec dstore-dev bash -c \
  "source /etc/bash.bashrc && source /opt/project/dstore/buildenv && \
   cd /opt/project/dstore/tests && \
   bash build_and_run_sysbenchtest.sh -t /opt/project/local_libs -u /opt/project/dstore/utils/output"
```

### 参数

| 参数 | 说明 | 默认值 |
|------|------|--------|
| `-t / --local_lib` | 第三方库路径（cJSON、secure、lz4 等），必填 | - |
| `-u / --utils_path` | dstore utils 编译输出路径，必填 | - |
| `-a / --asan_mode` | 启用 AddressSanitizer：`ON` / `OFF` | `OFF` |
| `-r / --rebuild` | 是否重新编译：`true` / `false` | `true` |

### 脚本流程

1. 清理并重建 `tmp_build/`（cmake Release + make）
2. 将 `guc.json` 中 buffer 调大为 655360（适配 benchmark 负载）
3. 清除上次数据目录 `sysbenchdir/`
4. 运行 `tmp_build/bin/sysbenchtest`，从当前目录读取 `config.json`

### 切换测试模式

脚本从 `tests/` 目录运行，读取 `config.json`。切换模式时修改 `tests/config.json` 中的 `mode` 和 `command` 字段，或直接覆盖：

```bash
# 读写混合
docker exec dstore-dev bash -c \
  "cp /opt/project/dstore/tests/sysbenchtest/config_read_write.json /opt/project/dstore/tests/config.json && \
   source /etc/bash.bashrc && source /opt/project/dstore/buildenv && \
   cd /opt/project/dstore/tests && \
   bash build_and_run_sysbenchtest.sh -t /opt/project/local_libs -u /opt/project/dstore/utils/output -r false"

# 只读
cp tests/sysbenchtest/config_read_only.json tests/config.json

# 只写
cp tests/sysbenchtest/config_write_only.json tests/config.json
```

### config.json 关键参数

```json
{
    "tables":       128,    // 表数量，表名 sbtest1..sbtestN
    "table_size": 25000,    // 每表行数
    "threads":       32,    // 并发线程数
    "time":          30,    // 测量时长（秒）
    "warmup_time":    5,    // 预热时长（秒，不计统计）
    "mode":   "read_write", // read_write / read_only / write_only
    "command":     "all"    // prepare / run / cleanup / all
}
```

完整参数见 `tests/sysbenchtest/config_read_write.json`。预设配置：
- `config_read_write.json` — 读写混合，TPS:QPS ≈ 1:20
- `config_read_only.json` — 仅 point_select，TPS:QPS ≈ 1:10
- `config_write_only.json` — 仅写操作，TPS:QPS ≈ 1:6

---

## 遇到的问题

### 1. O_APPEND 导致 msync 失败，warmup/run 阶段 segfault

**现象**：sysbenchtest 在 warmup 阶段或 run 阶段首次执行 Scan 时崩溃（segfault）。

**根因**：`CommonPersistentHandler` 中 `Create()` 和 `Open()` 使用 `O_APPEND` 标志打开文件，随后用 `mmap(MAP_SHARED)` + `msync()` 持久化元数据。`O_APPEND` 与 mmap 的随机访问写入模型不兼容，导致 `msync()` 返回 `ENOMEM`，数据未写入磁盘。

**崩溃链**：

```
O_APPEND 导致 msync() 返回 ENOMEM
  → 磁盘上元数据文件全为零
    → ReadDiskTable() 读到全零：isIndex=0, colNum=0, relOid=0
      → CopyRelation() 未识别为索引关系，index/indexInfo 为 nullptr
        → GetIndexKeyNum() 解引用 m_indexRel->index（nullptr）
          → SIGSEGV
```

**修复**：移除 `tests/utilities/src/common_persistence_handler.cpp` 中 `Create()` 和 `Open()` 的 `O_APPEND` 标志：

```cpp
// 修复前：
m_fd = open(filePath, O_RDWR | O_CREAT | O_APPEND, ...);   // Create()
m_fd = open(filePath, O_RDWR | O_APPEND, ...);              // Open()

// 修复后：
m_fd = open(filePath, O_RDWR | O_CREAT, ...);               // Create()
m_fd = open(filePath, O_RDWR, ...);                          // Open()
```

`O_APPEND` 强制 `write()` 追加到文件末尾，而 `msync()` 需要将脏页写回对应的映射位置，二者语义冲突。`Create()` 中已通过 `write()` + `fsync()` 写入初始数据，后续更新完全通过 mmap 完成，不需要 `O_APPEND`。

### 2. config.json 与 TPC-C 配置混淆

**现象**：运行时在加载配置后立即 segfault，无任何表创建输出。

**根因**：手动运行时误将 `tmp_build/config.json`（TPC-C 配置）符号链接到 `tests/sysbenchtest/config.json`，导致 sysbenchtest 解析到非预期字段。

**解决**：确保 `config.json` 是 sysbench 配置。使用 `build_and_run_sysbenchtest.sh` 不存在此问题，脚本从 `tests/` 目录运行，使用该目录下的 `config.json`。

### 3. 宿主机与容器 glibc 不兼容

**现象**：在宿主机（WSL Ubuntu 24.04）编译的二进制在容器（Ubuntu 20.04）中运行时报 `GLIBC_2.34 not found`。

**解决**：所有编译和运行操作必须在 Docker 容器内完成。使用 `build_and_run_sysbenchtest.sh` 时通过 `docker exec` 进入容器即可。
