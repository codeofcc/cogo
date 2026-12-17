# 观察：cogo opaque blob（waitgroup 等）init 前未零初始化 → 垃圾值被当已有 impl → SEGV

- 日期：2026-12-10
- 提出方：mediaserver Go→C 改写会话（cbase/cogo 工作树只读，遵守 v8 约定）
- 严重度：候选/低（契约性问题，可用文档或 magic 校验解决，非功能缺陷）

## 现象

栈上裸声明 `cogo_waitgroup wg;`（未零初始化）后调 `cogo_waitgroup_init(&wg)`，
在 -O2 构建下稳定 SEGV；gdb bt：

```
#0 ___pthread_mutex_lock (mutex=0x8000)
#1 cogo_waitgroup_init ()
#2 main (probe: cogo_waitgroup_init(&wg))
```

根因（sync.c :869-883）：`cogo_waitgroup_init` 先 `slot_ptr(wg->_cogo_storage)`
读未初始化栈内存，垃圾值非 NULL 即被当作"已有 impl"走 mu_lock 路径
（:876 `cogo_os_mu_lock(&old->mu)`），mu 地址=垃圾 0x8000。

特征陷阱：ASan/-O0 下栈页恰好干净 → 全绿；-O2 下垃圾来自先前帧 → 稳定崩。
同探针去掉无关代码段也能复现（与业务代码无关）。

## 建议（二选一，维护会话定夺）

1. init 自带 magic/哨兵校验：blob 头放 magic，slot_ptr 返回前验；
   非 magic 视为未初始化走 lazy_init（对调用方零要求）。
2. 文档钉死契约"blob 必须先零初始化"（现仅 sync.h 注释含糊），
   并在 init 对垃圾值路径加 assert 日志。

## 本线处置

按现契约处理：探针与产品码一律 `cogo_waitgroup wg = {0}`（⑧c 探针
`flow_t fl = {0}` 侥幸合规；⑧d 探针已修+三连跑稳定）。
结构体内嵌 blob 的场景由 init 先 memset 兜底，无风险面。

（此前 3 项报告 task-stats/wait_ms-stub/poll-nfd 已确认解决，文件已更名 .RESOLVED.md；本文件为新增独立观察。）

## 处置（维护会话，已解决）

- 修复提交 **898a571**（2026-12-11，「fix(sync): magic sentinel in blob slot words - garbage never dereferenced」）：blob 槽字带 magic 哨兵，stale garbage 视为未初始化重建而非解引用为 impl 指针（sync.h 已同步注释：「Storage SHOULD be zeroed ... the blob carries a magic sentinel, so stale garbage is rebuilt instead of being dereferenced as an impl pointer」）。
- 测试纪律保留：栈上 fresh blob 仍先 memset 清零（WHITEBOX §16.1）；调用方侧结论不变（`= {0}` 或 `COGO_*_INIT` 最稳）。
