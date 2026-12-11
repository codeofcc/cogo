# 已解决：cogo opaque blob（waitgroup 等）init 前未零初始化 → 垃圾值被当已有 impl → SEGV

- 日期：2026-12-10 提出，2026-12-11 解决
- 提出方：mediaserver Go→C 改写会话（cbase/cogo 工作树只读，遵守 v8 约定）
- 严重度：候选/低（契约性问题；已用 magic 校验根治，见下）
- 关联：`2f0870a-wg-late-done-dead-blob-frame-hang.RESOLVED.md`（同源机制：
  垃圾/死帧残留被 `slot_ptr` 当 impl 解引用；该问题已由 impl 指针修复，
  本文件的哨兵校验为其提供第二道防线）

## 现象（存档）

栈上裸声明 `cogo_waitgroup wg;`（未零初始化）后调 `cogo_waitgroup_init(&wg)`，
在 -O2 构建下稳定 SEGV；gdb bt：

```
#0 ___pthread_mutex_lock (mutex=0x8000)
#1 cogo_waitgroup_init ()
#2 main (probe: cogo_waitgroup_init(&wg))
```

根因：`slot_ptr`/`slot_lazy_init` 读 blob[0]，垃圾值非 0 非 SLOT_BUSY
即被当作"已有 impl"返回/加锁，mu 地址=垃圾。

特征陷阱：ASan/-O0 下栈页恰好干净 → 全绿；-O2 下垃圾来自先前帧 → 稳定崩。

## 解决（建议 1 落实，commit 见 git log fix(sync)）

sync.c blob 槽位升级为**双字协议**：

- `_cogo_storage[0]` = `SLOT_MAGIC`（0xC06FC0B1C06FC0B1）哨兵；
  非 magic 一律视为未初始化，**垃圾值永不被解引用为 impl**。
- `_cogo_storage[1]` = 原子指针：0=未建 / SLOT_BUSY=建中 / 其他=impl。

覆盖点：`slot_ptr`（验 magic 才读指针）、`slot_lazy_init`（fresh blob 走
CAS 0→BUSY 竞态安全；垃圾 blob 直接接管重建）、4 处 destroy 改用
`slot_clear`（hdr 先 0 下线、slot 后 0 允许复用）。`cogo_once` 不存指针
（低 2 位状态机）保持单字，不在本协议内。

语义变化：对垃圾 blob 从「SEGV」变为「自动重建」（并发 init 垃圾 blob
仍是调用方 bug，失败模式从 SEGV 变为丢失重建）；零初始化契约
（sync.h :50-56）与 `COGO_*_INIT` 静态初始化器行为不变。

## 回归测试

- `tests/unit/unit_sync.c` 新增 `blob_garbage_init_rebuilds`：
  wg/mutex/cond 各 memset 0xAA/0x5A 后 init→正常生命周期，ASan 全绿。
- 探针 30 遍（-O0，基线挂死率 ≈70%）0 挂，见 2f0870a RESOLVED 文件。

## 本线处置（存档）

按现契约处理：探针与产品码一律 `cogo_waitgroup wg = {0}`（⑧c 探针
`flow_t fl = {0}` 侥幸合规；⑧d 探针已修+三连跑稳定）。
结构体内嵌 blob 的场景由 init 先 memset 兜底，无风险面。
