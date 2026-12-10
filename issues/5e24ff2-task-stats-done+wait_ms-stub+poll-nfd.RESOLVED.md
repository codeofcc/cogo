# cogo Bug 报告 ×3

- 针对版本：cogo `5e24ff2`（CMakeLists GIT_TAG；源码只读自 `c/build/_deps/cogo-src/`）
- 报告日期：2026-12-10
- 来源：mediaserver Go→C 改写线（宿主 `~/projects/mediaserver/c/`）
- 状态：三条均已绕开（见各条「处置」），不堵主线；交 cogo 维护会话修复

---

## ① `cogo_task_stats.done` 恒 0 —— 协程路径任务收尾不计数

**现象**：纯 `cogo_go` 协程程序中，`cogo_task_stats(&created, &done, &canceled)` 的 `done` 永远是 0，`created` 正常增长。

**根因（源码定位）**：`scheduler.c` 只有 pthread 旁路收尾计数，协程路径漏计：

- `scheduler.c:708`（`thread_main`，pthread 路径）：`atomic_fetch_add(&g_stat_done, 1)` ✅
- `scheduler.c:231-254`（`task_tramp`，**cogo 协程路径**）：收尾只做
  `state = COGO_TASK_DONE; epoch++; reg_remove_locked(self); sched->live--;`
  **没有 `g_stat_done` 计数** ❌

**复现**：`cogo_init(NULL)` + `cogo_go(fn, ctx)` 跑完任意任务后调 `cogo_task_stats` → done=0。

**建议**：`task_tramp` 在 `state = COGO_TASK_DONE` 处补
`atomic_fetch_add(&g_stat_done, 1)`（与 `thread_main` 对齐）。

**处置（mediaserver 线）**：改用 `cogo_waitgroup` 做收尾判定，不依赖 task_stats。

---

## ② `cogo_waitgroup_wait_ms` 是 stub，恒返回 `COGO_EUNSUPPORTED`

**现象**：任何超时参数调用直接返回 `COGO_EUNSUPPORTED`，不等待、不阻塞。

**根因（源码定位）**：`sync.c:810-814`：

```c
cogo_result cogo_waitgroup_wait_ms(cogo_waitgroup *wg, cogo_ms timeout_ms)
{
    (void)wg; (void)timeout_ms;
    return COGO_EUNSUPPORTED;          /* timer module pending */
}
```

声明在 `include/cogo/sync.h:174`（公开 API 面），实现缺失，注释自认
"timer module pending"。无超时版 `cogo_waitgroup_wait` 是真实现
（`sync.c:780` 前后有完整等待循环 + spurious wake 重入）。

**影响**：带超时的 wait 场景不可用；调用方若不检查返回值，
会把「未等待」当「已完成」。

**建议**：timer 模块落地后补实现；短期至少在头文件标注 stub 状态。

**处置（mediaserver 线）**：`server.c` stop 与探针全部改用无超时
`cogo_waitgroup_wait`；唤醒靠 `shutdown(listen_fd)` 保证 serve 必醒。

---

## ③ poll hook：timeout=0 表象（非 bug）+ N-fd 语义缩水（真问题）

### 表象（曾误判丢超时）

应用层 `poll(fds, 1, 5000)` → strace 见真实 syscall `poll(fds, 1, 0)`。

**定谳：不是丢超时，是设计**。`netio.c:921-963 cogo_net_poll` 把阻塞 poll
改写为「`orig_poll(fds, nfds, 0)` 快速探测（strace 里看到的那个 0）
+ `cogo_fd_wait(fd, events, dl)` 协程级 deadline 等待」，deadline =
cogo 层 `now + timeout_ms` 自行兑现；实测超时路径正确返回
`COGO_ETIMEDOUT`。此表象无需修，仅供 strace 诊断时别被误导。

### 真问题 A —— N-fd 缩水（源码自认）

`netio.c:928-932` 注释：

```
/* v0.1: poll over N fds = wait on the first fd that has interest.
 * Full N-fd reactor support lands with the multi-wait milestone;
 * callers needing N-fd waits today use cogo_net_epoll_wait or the
 * explicit per-fd waits. */
```

应用 `poll()` 传多个 fd 时，**只有第一个有 interest 的 fd 被等待**，
其余 fd 事件在该次 poll 内静默丢失。依赖完整 poll 语义的移植代码
（Go netpoller 思路写法）会踩坑。
建议：头文件显著标注，或提前实现 multi-wait。

### 真问题 B（轻）—— 混合注册场景行为未验证

`netio.c:1222-1236` poll hook 判定是「任一 fd 已注册 → 整体走
`cogo_net_poll`」；未注册的 fd 进入 `cogo_fd_wait` 后行为未定义/未验证
（可能 ECANCELED 或提前超时）。

**处置（mediaserver 线）**：`conn.c` 已全部改用显式
`cogo_fd_wait_for` 绕开，probe_puller_e2e 21/21 全绿，当前不受影响。

---

## 修复记录（2026-12-10，cogo 工作树，随 P0/P1 优化轮提交）

| # | 处置 | 验证 |
|---|------|------|
| ① | `task_tramp` DONE 处补 `atomic_fetch_add(&g_stat_done, 1)`，与 pthread 路径 :720 对齐 | unit_sched 新增 `task_stats_done_counts_coroutines`（done 断言 +1） |
| ② | `cogo_waitgroup_wait_ms` 真实现：协程路径 `swait_push`+`cogo_suspend_until`（timer 已落地，stub 注释过时）；OS 线程路径 os.h 新增 `cogo_os_cv_wait_until`（Linux `pthread_cond_timedwait` REALTIME abstime / Win32 `SleepConditionVariableSRW` 换算相对 ms）。「完成优先于超时」语义与无超时版对齐 | unit_sync 新增 `wg_wait_ms_times_out`（40ms/0ms 均断言 ETIMEDOUT）+ `wg_wait_ms_wakes_on_done`（60ms done 落在 400ms 预算内断言 OK）；Win 分支按 API 语义实现，本站只编译验证了 Linux |
| ③ | 未改行为（multi-wait 属里程碑工程）：`include/cogo/netio.h` 的 `cogo_net_poll` 声明处显著标注 v0.1 N-fd 缩水 + 混合注册未验证警示 | 文档级；strace 表象段维持原结论 |
