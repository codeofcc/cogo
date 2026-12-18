# 2026-12-18 合法调用漏洞审计修复批次

来源：`~/workspace/cogo-vuln-scan-2026-12-18.md` §1.1（15 项合法调用动态复现）+ §1.2 中已确认的并发/生命周期项。
判据：头文件功能/边界描述；非法用法不加防御检查（崩溃哲学：非法/违约用法崩溃即诊断）。

## 修复结论（全部已修并回归）

1. [x] `cogo_chan_create` 容量乘积溢出 -> checked multiply，含 `sizeof(*ch)`；溢出返 NULL。
2. [x] `cogo_chan` close→destroy 唤醒中 waiter UAF -> 对象引用计数 `chan_ref/chan_unref`；owner 持 1，数据面/等待路径各持引用，最后释放者回收。`refs` 下溢（double destroy 等非法用法）直接 `abort()` 作为诊断，不静默返回 OK。
3. [x] `cogo_spsc_create` 容量乘积溢出未计 `sizeof(*q)` -> checked multiply 已含 `sizeof(*q)`，溢出返 NULL。
4. [x] `cogo_spsc_destroy` 边界 -> `sync.h` 明确为调用方责任：销毁前 producer 须确认 consumer 已静默（无在途 read，含已 notify 待恢复协程）；保留 parked 时 `COGO_EBADSTATE` 作为管理面诊断，不加引用计数/墓地。
5. [x] `cogo_suspend_for` / `chan_push_for` / `chan_pop_for` 未处理 `COGO_NO_DEADLINE` -> 全部识别 sentinel，走无期限等待路径（与 `mutex_lock_for`/`fd_wait_for` 对齐）。
6. [x] `cogo_sleep_us(INT64_MIN)` 负绝对时间忙循环 -> `us <= 0` 按契约等价 yield；`timer_add`/`abs_timespec_us` 负 deadline clamp 到 0。
7. [x] 时间乘法/加法溢出 -> `sleep_ms` 饱和；`timer_after_ms`/`pacer_new` 用饱和 `cogo_deadline_add_*`；`fd_wait_for`/`net_poll` 用饱和加法；Windows QPC 拆商余防乘后除溢出；timer 钳位 `COGO_US_MAX`。
8. [x] `stack_free_fn` 从未调用 -> 所有自定义栈释放路径统一走 `stack_release()`，与 `stack_malloc_fn` 成对；默认栈仍走 TLS 缓存/`free`，不混用。
9. [x] `cogo_spsc_read` 被 cancel 后重新挂起 -> 读取循环检查 `cogo_task_canceled()`，返回 `COGO_ECANCELED`。
10. [x] netio fd >= 4096 越界 -> `COGO_NETIO_FD_MAX 4096`，数据面/管理面入口统一 `fd_ok()`；`netio.h` 声明 fd 上限与越界行为。
11. [x] `cogo_net_recvfrom` flags==0 路径不回填 src/src_len -> 走 `recvfrom` 路径（含源地址回填）。
12. [x] `cogo_waitgroup_go_with` 提交失败不回滚 -> 检查返回任务 id；失败执行 `wg_release()` 回滚 add(1) 并经 `last_error` 报告。
13. [x] `cogo_once_run` 失败初始化后 OS waiter 永久挂起 -> 失败 reset 状态并 broadcast；OS waiter 醒来重查后重试/返回。
14. [x] `cogo_once_run` `g_once_runners` 无锁头插数据竞争 -> runner 链表与 wait 链表统一挂 `cogo_g_lock`；TSan 0 warnings。
15. [x] token epoch 未按每次 suspend 递增，旧 token 可消费下一次 suspend -> 仅在真正 `cogo_suspend()` 后递增 epoch（`T->suspended` 标志，worker settle 时 bump），旧 token 一次消费后失效；`smoke_sched` wakeup-race 测试改为发布当前 generation token。

### §1.2 并发/生命周期项同步修复

- `cogo_cond_wait` OS 路径：先登记 `n_os++` 再释放 mutex，并配合 `os_wake_pending` 票据消除 lost notify。
- rwmutex 取消路径：`rlock`/`wlock` 已授权后取消均在释放时补 `cv_os` broadcast。
- `cogo_mutex` OS waiter：删除 `skips >= 64` 重入睡眠分支，只按 `os_wake_pending` 停驻，避免吞最后一次 signal。
- `cogo_mutex_lock_until`：`swait.enq_us` 初始化 + 饿死标记。
- rwmutex OS writer 公平性：增加 `n_os_writers`，持续读者流不再饿死 OS writer；`try_rlock/try_wlock` 在 OS writer 等待时拒绝。
- `cogo_once_run`：取得 `g_lock` 后重查状态，消除 BUSY→DONE 窗口的 stale 入库；协程 waiter 唤醒后自摘链。
- `cogo_chan_drain`：唤醒 OS-thread parked pusher（补 `cv_os` bcast）。
- per-scheduler timer 回调：timer set 记录 owning scheduler，回调 `cogo_go_with` 到该 scheduler。
- `cogo_scheduler_stop` / start 回滚：state 广播持 `qs[i].mu`；自 scheduler 协程调用 stop 时 detach 自身并让其余 worker 收尾；start 中途失败回滚 `nthreads=0`/`threads=NULL`。
- Windows 路径：QPC 转 us 防溢出；IOCP completion 持锁所有权、listener `wsaop` 释放；`cogo_fd_on_close` 不再自行 close socket（与 POSIX 契约一致，调用方随后 close/closesocket）。
- netio hook：`dup2/dup3` 按 `r >= 0` 注册并设非阻塞；`dup`/`pipe2` 设非阻塞；`cogo_fd_unregister` 清空 per-fd context；`cogo_net_poll` 零/全负 fd 仍按 timeout 睡眠；`fd_wait_readable` 不再消费并丢弃 `SO_ERROR`；`fcntl/ioctl` 无参命令不越 `va_arg`；`nanosleep` 校验参数、饱和乘除、取消返回 `EINTR` 并回填 `rem`；`sleep_us` 取消返回 `COGO_ECANCELED`。
- 文档项：`cogo_options` v0.1 预留字段状态、`cogo_timer_set_stop` 语义、`cogo_timer_after` stopped set 行为、`cogo_chan_name` 无名返 NULL、`cogo_waitgroup_wait_ms(0)` 不 park、`cogo_cond_notify_*` 计数含 OS waiter、`cogo_mutex_unlock` 跨 OS 线程检测边界撤回为调用方契约、`cogo_spsc_destroy` 边界、try_* 返回值统一 `COGO_OK`/`COGO_EBUSY`、`cogo_shutdown` custom scheduler 作用域、netio fd 上限。

## §4 待拍板项的处置

- spsc_destroy：选择「补契约」而不是引用计数/墓地。SPSC 是无锁共享对象，销毁与任何并发 try_read/read 本就不共存；
  头文件改为 `destroy` 要求 producer 已确认 consumer 静默（无在途 `read`，含已 notify 待恢复的协程）。保留 parked 时
  `COGO_EBADSTATE` 作为管理面诊断。chan 不同：`close()` 明文唤醒全部 waiter 且 `close(); destroy();` 是文档关闭序列，
  由库内引用计数兜住。
- try_lock 返回值：按实现与既有单测/`COGO_EBUSY` 语义修头文件（`COGO_OK` 成功，`COGO_EBUSY` 拒绝），不做破坏性返回语义变更。
- timer_at 负值域：负 `at_us` 归一为「立即到期」（clamp 0）；`abs_timespec_us` 同。
- `cogo_task_cancel` queued/active 边界、`cogo_shutdown` custom scheduler 作用域：头文件已补明确文字。

## 回归（2026-12-18 实测）

- 本地 Linux x64 gcc：155 cases / 2092 checks，integ 8/228，stress 1/23，7 smoke 全过。
- 本地 Linux x64 clang：155/2092，integ 8/228，stress 1/23，7 smoke 全过。
- Linux arm64（Firefly 板，gcc 9.2 交叉 + clang 交叉）：两行均 155/2092、integ 8/228、stress 1/23、smoke 全过。
- Windows x64 MSVC：Linux 口径下平台分叉后 148/2034（netio 20/187、boundary 21/194、integ 7/216），stress 1/23，smoke 全过。
- Windows x64 mingw：同 MSVC 平台计数，全过。
- Windows x64 zig：同 MSVC 平台计数，全过。
- Windows arm64（0.12，zig 交叉）：同 MSVC 平台计数，全过。
- 本地 clang ASan+UBSan：六套件 155/2092（boundary 21/173，含 fork-probe 预期 SEGV/UAF 子进程诊断），integ 8/229，7 smoke 全过。
- 本地 clang TSan：五套件（不含 fork-probe boundary）全过，`WARNING: ThreadSanitizer` 计数 0。
- `scripts/check_headers.sh` 全过。

## 未复现 / 保留说明

- TSan/ASan 下 `unit_boundary` fork-probe 的预期子进程异常（SEGV/UAF 诊断）仍按设计输出，父进程判定 abnormal；不是库回归。
- `spsc_destroy_race` 探针（notify 后立即 destroy）属于违反新契约的调用方用法，按方案 A 不修实现。
- Windows IOCP 时序竞争未构造专项复现，已按源码路径修复并跑通 Windows x64/arm64 矩阵。
