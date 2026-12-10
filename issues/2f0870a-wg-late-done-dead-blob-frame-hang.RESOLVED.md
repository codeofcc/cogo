# 2f0870a scheduler-stop join 挂死：wg 迟到 done 读死 blob 帧 → 垃圾 impl → worker 永久 futex

- 日期：2026-12-10（发现）～ 2026-12-10（修复）
- 严重度：高（-O0 下探针挂死率 ≈70%；-O2 布局掩蔽）
- 状态：已修复（trampoline 经 impl 指针 release，不再碰 blob）

## 现象

mediaserver probe_netio（socketpair reader/ticker + wait_ms）在
cogo 2f0870a、-O0 构建下，`cogo_scheduler_stop` 内
`cogo_os_thread_join → pthread_join` 永久阻塞，≈70% 复现
（27 样本挂 20；仅 -O0 可稳定观测，-O2/加无关 static 数组挪布局后 0/30，
属布局敏感时序竞态，非真免疫）。

strace 终局形态：worker 线程
`futex(0x7ffd5871feb0, FUTEX_WAIT_PRIVATE, 2, NULL)` 永久等待，
该地址位于 **main 线程栈**；main 正常停在 pthread_join。

## 定位（活体 /proc 采样，dump_frames4）

挂死现场抓 worker（协程栈 [heap]）调用链：

```
task_tramp → wg_trampoline → cogo_waitgroup_done+0x21
           → cogo_waitgroup_add+0x51 → futex（死等主栈地址）
```

main 栈窗可见同一地址（0x7fff7b6ffab0）。

## 根因

probe 在 `run_case` 栈帧上声明 `cogo_waitgroup wg`；case 的
`wait_ms(1000)` 超时返回时 ticker 协程（需 2s）还没跑完，
`run_case` 返回 → blob 所在栈帧弹出。

ticker 的 trampoline 此后才执行：`wg_trampoline → cogo_waitgroup_done(t->wg)`
**重新读已死的 blob**：`slot_ptr` 把栈残留垃圾（非 0 非 SLOT_BUSY）直接当
impl 指针解引用，`垃圾->mu` 的地址落在 main 栈 → worker
`cogo_os_mu_lock` 永久 futex。

与 issues/blob-init-zero-contract.md 同源（slot 槽位不验证即解引用），
但触发面不同：那个是 init 前垃圾，这个是 init 后死帧残留。

旧 stub 版（17de079）"不挂" 是时序巧合：run_case 弹出后该地址的残留
恰好仍是有效 impl 指针。布局/时序一动就翻车，不可依赖。

## 修复

1. `wg_task` 持 `wg_impl *w`（`wg_go_common` 在 `add(1)` 持有引用的
   窗口内抓 impl 指针）——add 引用即保活，impl 在 release 前必有效。
2. trampoline 经新内部函数 `wg_release(impl)` 释放，**不再触碰 blob**。
3. `cogo_waitgroup_add` 的唤醒尾抽公用 `wg_wake_zero(w)`（mu 持有中
   调用、内部解锁），add/release 共用。
4. sync.h wg_go 注释补生命周期契约：task 的自动 done 不经 blob，
   blob 死后仍安全；显式调用（wait/wait_ms/count/destroy）仍需 blob 存活。

## 验证

- 回归单测 `tests/unit/unit_sync.c: wg_late_done_outlives_blob`
  （blob 在 helper 栈帧内、wait_ms 超时返回、task 的 release 发生在
  帧死后）：ASan 下 10/10 过；全套 5 套件 70 cases 0 fail。
- probe_netio -O0 30 连跑：pass=30 hang=0（修复前基线 ≈70% 挂）。
