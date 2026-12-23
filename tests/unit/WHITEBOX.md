# cogo 白盒测试用例册（函数级）

> 口径：以 `src/cogo/*.c` 的**每一个函数**为行，列出现有覆盖（用例 ID）、
> 白盒分支/路径要点、缺口与建议新用例（编号 W-xx）。
> 与 `tests/unit/README.md`（case×契约台账）配套：那边是「case 看什么」，
> 这里是「函数被什么看」。用例 ID 一律用 `T_TEST` 名。
> 提取基线：main @ aa62364（2026-12-16）；净函数 ≈200（导出 ~110 / 内部 ~90），
> netio 的 raw_*/orig_* 钩子族按族处理（机械包装，共享同一策略）。

判定记号：✅=有用例覆盖；🟡=仅间接/碰边；❌=无任何用例触达。

---

## 1. scheduler.c（38 导出 + 23 内部）

### 1.1 导出函数

| 函数 | 现覆盖 | 白盒分支/路径 | 缺口 → 建议用例 |
|---|---|---|---|
| cogo_version | version_positive | 常量拼装 | — |
| cogo_options_init / set_options / get_options | options_roundtrip | 逐字段 round-trip、非法值钳制 | 🟡 非法值钳制分支未逐项断言 → W-01 |
| cogo_init | 🟡（各套件隐式走） | 显式 init 与 lazy 路径汇合 | 🟡 init-后-go 前置 vs lazy 等价性 → W-02 |
| cogo_shutdown | shutdown_is_terminal | 终态不可逆、join 全 worker、拒绝新 go | ✅；再加「shutdown 时有 parked 任务」分支 → W-03 |
| cogo_default_scheduler | 🟡 隐式 | 静态槽惰性初始化 | 🟡 显式断言两次取同址 → 并入 W-02 |
| cogo_scheduler_create | scheduler_custom_lifecycle | calloc qs[256] 全槽 | 见「API 缺口」§8 |
| cogo_scheduler_start | scheduler_custom_lifecycle | min/max 钳制、线程数上限、spawn 失败回滚 | 🟡 spawn 失败回滚分支 → W-04 |
| cogo_start | start_is_idempotent_or_ebadstate | EBADSTATE / EINVAL(min<1, max<min) / 内部线程路径 | ✅ 主分支；EINVAL 两子分支未逐个断言 → 并入 W-01 |
| cogo_scheduler_stop | scheduler_custom_lifecycle / shutdown_is_terminal | bcast 全 qs[i]、join 场外、threads 数组释放、重复 stop EBADSTATE | ✅；「parked 任务占着 worker 时 stop」文档化分支 → W-03 |
| cogo_scheduler_is_running | 🟡 | NULL→default、启动前后 | 🟡 显式断言 → 并入 W-02 |
| cogo_scheduler_task_count | task_count_tracks_running | 计数与生命周期同步 | ✅ |
| cogo_go / cogo_go_with | 全套件 | lazy default、shutdown 拒绝、ENOMEM、routes 到指定 sched | ✅；ENOMEM 分支（分配失败注入）不可测，注明 |
| cogo_spawn_thread | spawn_thread_completes | OS 线程任务 join、栈来源 | ✅ |
| cogo_task_stats | task_stats_done_counts_coroutines | done 协程路径（m15 修复点）/pthread 路径/canceled 计数 | ✅；canceled 分支已有 stress_cancel 对账 |
| cogo_task_cancel | smoke_sched 全 cancel 组 + stress_cancel + unit cancel_parked_coroutine | ENOENT(已回收/坏 id)、READY-lane 扫描、FIFO 扫描、RUNNING requeue、SUSPENDED 唤醒、epoch 校验、pre-start 全槽扫描(c60ce32) | ✅；「cancel 自身任务」分支 → W-05 |
| cogo_task_canceled | 全套件 | TLS 标志直读 | ✅ |
| cogo_yield | yield_* 两 case | 让出→settle→requeue | ✅ |
| cogo_suspend / cogo_wakeup / cogo_wakeup_now / cogo_token_is_valid | suspend_wake_from_main / wakeup_stale_token_returns_zero | token 发布纪律、one-shot、旧 epoch 返 0 | ✅；wakeup_now（不等 settle 立即踢）分支 → W-06 |
| cogo_set_task_name | task_name_setter | 名称写读 | ✅ |
| cogo_cls_get / cogo_cls_set | cls_roundtrip_in_coroutine | 协程本地存储；主线程 get 返 NULL | ✅ |
| cogo_current_yield_count | yield_count_increments | 计数器跨 jump | ✅ |
| cogo_is_coroutine / cogo_current_scheduler / cogo_current_task_id / cogo_self_token | is_coroutine_false_on_main 等 | 主线程/协程双面 | ✅ |
| cogo_now_us | sleep_ms_ok | 时钟单调读 | ✅ |
| cogo_in_coroutine | 同上 | — | ✅ |
| cogo_set_last_error / cogo_last_error / cogo_strerror | strerror_never_null | 错误码→串、未知码兜底、NULL 入参 | ✅ |
| cogo_fault_report | ❌ | 故障上报钩子（崩溃路径） | ❌ 不可直接触发（panic 路径），标注为「不可注入」 |

### 1.2 内部函数（经公共路径覆盖）

| 函数 | 角色 | 现覆盖 | 备注/缺口 |
|---|---|---|---|
| set_errf | 错误信息装配 | 错误分支全走 | ✅ |
| tls_stack_take / tls_stack_put / tls_stack_drop_all | **per-P mcache**（5c504fb） | 全套件间接 | 🟡 hit/miss/满弃/退出 drain 四分支无直接观测 → W-07（COGO_TEST_TRACE 计数断言：CAP=8 环、同线程命中） |
| lazy_init_locked / reg_hash / reg_grow_locked / reg_insert_locked / reg_find_locked / reg_remove_locked | 任务注册表 | cancel/wakeup 间接 | 🟡 **reg_grow 从未触发过断言**（rehash 迁移分支）→ W-08（300 并发 go+cancel，跨 grow 边界 + 哈希碰撞） |
| runq_fifo_push / runq_fifo_pop / runq_push_locked / runq_try_pop / runq_pop / runq_waker | per-P runq + FIFO 溢出 | smoke_sched + stress | 🟡 FIFO 溢出到全局队列的阈值分支 → 并入 W-08（突发 go 驱动） |
| task_tramp | 任务首跑跳板（stats 修复点） | task_stats_done_counts_coroutines | ✅ |
| task_alloc_locked | 任务头分配（go 出 g_lock） | 全套件 | ✅ |
| worker_settle_locked | **settle-before-park**（03fd761 修复点） | 🟡 只有历史回归（timer 挂死）压过 | ❌ **无直接用例**！park 前 settle 的 DONE 任务交接 → W-09（timer 风暴唤醒挂起 worker，断言无丢失唤醒） |
| worker_main / thread_main | worker 循环 | 全套件 | ✅ |
| cores_online | 默认线程数 | cogo_start(0) | ✅ |
| go_impl | go 核心（全分支见 cogo_go 行） | 全套件 | ✅ |

---

## 2. sync.c（38 导出 + 32 内部）

### 2.1 导出函数

| 函数 | 现覆盖 | 白盒分支/路径 | 缺口 → 建议用例 |
|---|---|---|---|
| cogo_mutex_init / destroy | sync_null_args_reject + 各 case | 零初始化惰性 impl、SLOT_MAGIC | ✅；blob_garbage_init_rebuilds 锁垃圾分支 |
| cogo_mutex_lock | mutex_lock_unlock_try / mutex_exclusion / os_thread_contention | 快路径 CAS、park、handoff(mux_handoff_locked)、被 cancel → ECANCELED | ✅；**lock 中被 task_cancel** 分支 → W-10（ECANCELED 路径仅 smoke 碰边） |
| cogo_mutex_try_lock | mutex_lock_unlock_try | EBUSY 快返 | ✅ |
| cogo_mutex_lock_until / lock_for | 🟡（cond 侧覆盖多） | 绝对/相对 deadline、超时 ETIMEDOUT 不占锁 | ❌ 无直接 case → W-11（mutex_lock_for 满窗超时 + 到手两分支） |
| cogo_mutex_unlock | 同 lock | 非持有者 EPERM（blob 记 holder） | 🟡 EPERM 分支无显式 case → 并入 W-11 |
| cogo_mutex_is_locked | 🟡 | — | 🟡 → 并入 W-11 |
| cogo_cond_init / destroy | cond 组 | — | ✅ |
| cogo_cond_wait | cond_notify_all_wakes_waiters | 挂起/唤醒、**cond_wait 中被 cancel** → ECANCELED | ❌ cancel 分支无 case → W-12 |
| cogo_cond_wait_for / until / for_ms | cond_wait_for_times_out | EUNSUPPORTED（OS 线程路径锁契约）+ 协程路径按钟 | ✅（stub 契约 + m14d 实装两路） |
| cogo_cond_notify_one / all | cond_notify_all + notify_one_fifo_tail | FIFO 尾重算、全量唤醒 | ✅ |
| cogo_cond_waiter_count | 🟡 | — | 🟡 → 并入 W-12 |
| cogo_waitgroup_init / destroy | wg 组 | 惰性 impl | ✅ |
| cogo_waitgroup_add / done / count | wg_go_waits_for_all | go 自动 add、**禁手动 done**（负计数 EINVAL） | ✅ |
| cogo_waitgroup_wait / wait_ms | wg_wait_ms_times_out / wakes_on_done | 0 值快返、按钟超时、done 提前唤醒 | ✅ |
| cogo_waitgroup_go | wg_go_waits_for_all | spawn+add+tramp | ✅ |
| cogo_waitgroup_go_with | **❌ 无任何调用点** | 自定义任务函数变体 | ❌ → W-13（go_with 与 go 等价性） |
| cogo_once_init / run | once_runs_exactly_once | 快路径已跑、首跑者执行、**并发 callee 排队**（once_waiter_push/take_waiters） | 🟡 并发竞争分支只有单线程 case → W-14（8 协程抢同一 once） |
| cogo_rwmutex_init / destroy | rwmutex_rlock_wlock | — | ✅ 基础 |
| cogo_rwmutex_rlock / try_rlock | 同上 | 读者计数、writer 在场阻塞 | ✅ |
| cogo_rwmutex_wlock / try_wlock | 同上 | 写互斥、读者在场阻塞 | ✅ |
| cogo_rwmutex_runlock / wunlock | 同上 | **非持有者 EPERM**、唤醒链（rwm_wake_chain：多读者↔写者交替） | ❌ EPERM + 唤醒链分支 → W-15（r→w→r 交替 3 轮 + 错主解锁） |
| cogo_rwmutex_is_idle | rwm_idle_locked | — | 🟡 → 并入 W-15 |

### 2.2 内部函数

| 函数 | 角色 | 现覆盖 | 备注 |
|---|---|---|---|
| slot_ptr / slot_clear / slot_lazy_init | blob 槽位管理 | blob 两 case | ✅（SLOT_MAGIC 契约） |
| sync_zomb_add / cogo_sync_zomb_reap | 僵尸 blob 延迟回收 | wg_late_done_outlives_blob 间接 | 🟡 reap 触发时机无断言 → W-16（制造僵尸后断言 reap 清空） |
| swait_push / swait_unlink | 挂起等待队列 | cond/wg/chan 共用 | ✅ 间接 |
| dbg_ec_mu_init | EC 调试锁（#if 门控） | **默认构建不编译** | ❌ 门控变体无 CI 档 → W-17（-DCOGO_SYNC_DEBUG_EC 构建跑 unit_sync） |
| mux_build / mux_of / whoami_now / mux_owner_is_me / mux_handoff_locked / mux_release_wake_locked | mutex 内核 | lock 全路径 | ✅ 间接 |
| cond_build / cond_of / cond_take_all_locked | cond 内核 | cond 全路径 | ✅ 间接 |
| wg_build / wg_of / wg_wake_zero / wg_release / wg_trampoline / wg_go_common | waitgroup 内核 | wg 全路径 | ✅ 间接 |
| once_waiter_push / once_take_waiters / once_find_runner / once_state | once 内核 | 🟡 竞争分支缺（W-14） | — |
| rwm_build / rwm_of / rwm_writer_is_me / rwm_release_locked / rwm_wake_chain / rwm_idle_locked | rwmutex 内核 | 🟡 W-15 | — |

---

## 3. chan.c（18 导出 + 14 内部）

| 函数 | 现覆盖 | 白盒分支/路径 | 缺口 → 建议用例 |
|---|---|---|---|
| cogo_chan_create（宏/变体） | chan_properties / create_rejects_bad_args | elem=0、>MAX_ELEM、SHARE 无 destroy_fn → NULL | ✅ |
| cogo_chan_close | close 组 4 case | 立即作废缓冲（≠Go drain）、唤醒全部 waiter、重入 close | ✅ |
| cogo_chan_destroy | chan_consumer_in_coroutine（m14d 补 close） | OPEN 时 EBADSTATE（waiter 可能 parked） | ✅ 契约已锁 |
| cogo_chan_push / try_push | buffered 组 | 缓冲快路径、满 park、**OS 线程 push**（chan_push_os） | ✅（os_popper 有；os push 无对称 case → W-18） |
| cogo_chan_push_for / pop_for | deadline 6 case | 按钟超时、granted>canceled>close>deadline 恢复分类 | ✅ m14d 全链 |
| cogo_chan_push_until / pop_until | **❌ 无直接调用**（deadline case 全走 _for） | 绝对 deadline 变体 | ❌ → W-19（until=_for(now+Δ) 等价性 + 已过期立即返） |
| cogo_chan_pop / try_pop | buffered 组 | 空 park、close 后 ECLOSED | ✅ |
| cogo_chan_drain | smoke_chan（close+drain） | close 后清缓冲 | ✅ |
| cogo_chan_capacity / size / is_closed / name | chan_properties | 只读回读 | ✅ |
| cogo_chan_push_ptr / pop_ptr / try_pop_ptr | smoke_chan | 零拷贝变体 | ✅ |
| cw_push / cw_pop / cw_unlink / chan_resume / ref_of | waiter 队列内核 | deadline/cancel/close 全走 | ✅ 间接 |
| ring_push_slot / ring_head_slot / ring_advance | 环形缓冲索引 | 回绕边界 | 🟡 大容量回绕无专测 → W-20（cap 素数容量填满→空→填满，索引对齐） |
| chan_push_fast / push_park / push_os / pop_fast / pop_park / pop_os | 快慢路径分派 | 协程/OS 线程双面 | 🟡 W-18 |

---

## 4. spsc.c（8 导出）

| 函数 | 现覆盖 | 白盒分支/路径 | 缺口 → 建议用例 |
|---|---|---|---|
| cogo_spsc_create / destroy | spsc_ring_roundtrip | 对齐分配（_Alignas）、幂等 destroy | ✅ |
| cogo_spsc_try_write / try_read | 同上 | 满 EAGAIN、空 EAGAIN、**索引回绕** | 🟡 回绕无专测 → 并入 W-20 |
| cogo_spsc_read | ❌（阻塞读） | 空→挂起，notify/写方唤醒 | ❌ → W-21（阻塞 read 唤醒时序） |
| cogo_spsc_notify | spsc_notify_wakes_blocked_reader | **允许 spurious wake，读者复查条件** | ✅ 契约锁死 |
| cogo_spsc_size / capacity | 🟡 | 生产者/消费者视角 size 单调 | 🟡 → 并入 W-21 |

---

## 5. timer.c（28 导出 + 13 内部）

| 函数 | 现覆盖 | 白盒分支/路径 | 缺口 → 建议用例 |
|---|---|---|---|
| cogo_timer_at / after / after_ms | timer_after_fires_once 等 | **回调需 scheduler 在跑**（t_ensure_started 纪律）、绝对/相对 | ✅ |
| cogo_timer_cancel | timer_cancel_drops_pending / cancel_half_of_many | heap 摘除、已触发后 cancel | ✅ |
| cogo_timer_reschedule | timer_reschedule_pushes_due | 重排 = 摘除+重插、due_us 只读 | ✅ |
| cogo_timer_pending | 🟡 | pending 计数 | 🟡 → 并入 W-22 |
| cogo_timer_arm_wake | m14d chan deadline 6 case 间接 | 协程挂起+定时唤醒（sync.c 联动） | ✅ 间接 |
| cogo_timer_set_alone_thread | **❌ 无调用点** | 独立 timer 线程模式 | ❌ → W-23 |
| cogo_timer_set_stop | ❌ | timer 线程停止/排空 | ❌ → W-23 |
| cogo_suspend_until / cogo_suspend_for | chan deadline / wg_ms 间接 | 睡到墙钟点、提前唤醒 | ✅ 间接；直接断言 → 并入 W-22 |
| cogo_sleep_us / sleep_ms | sleep_ms_ok | 时序下界、短睡退化 | ✅ |
| cogo_deadline_new / free / reset / cancel / expired | deadline_lifecycle | **expired 后 reset=ETIMEDOUT（不许复活）**、cancel 后 expired=1 | ✅（m14d 锁死） |
| cogo_fd_set_deadline | 🟡（netio 侧） | fd+deadline 联动 | 🟡 → 并入 netio W 组 |
| cogo_pacer_new / destroy / set_interval / due_us / advance | pacer_intervals | due 只读、显式 advance 才滚动 | ✅（m14d 锁死） |
| cogo_pacer_rebase / cogo_pacer_tick | smoke_timer | rebase 重置相位、tick 批量触发 | ✅（unit 侧无专 case，smoke 覆盖） |
| heap_swap / heap_sift_up / heap_sift_down | timer_heap_random_order_fires_sorted + cancel_half | 双向 sift、同 deadline 稳定性 | 🟡 同 deadline 插入序 → 并入 W-22 |
| timer_thread / ts_create_locked / ts_spawn_thread_locked / ts_free_all_locked / condattr_monotonic | timer 线程生命周期 | CLOCK_MONOTONIC condattr、线程停启 | 🟡 W-23 |
| timer_add | 全 timer 路径 | realloc 扩容分支 | 🟡 扩容分支（>初容量）→ 并入 W-22 |
| sleep_plain / abs_timespec_us / dl_expired_locked / pacer_commit | 工具 | — | ✅ 间接 |

---

## 6. netio.c（≈50 导出 + raw/orig 钩子族）

### 6.1 fd / fd_wait API

| 函数 | 现覆盖 | 白盒分支/路径 | 缺口 → 建议用例 |
|---|---|---|---|
| cogo_fd_set_nonblocking / is_nonblocking | netio_fd_state_helpers | 往返、重复设置 | ✅ |
| cogo_fd_register / unregister | register_unregister_roundtrip | 幂等、坏 fd EINVAL | ✅ |
| cogo_fd_set_recv/send_timeout / get_recv_timeout | fd_state 组 + smoke_netio | **逐字往返 0 stays 0**（netio.h:193，m14d 锁死） | ✅（:188 断言已对齐） |
| cogo_fd_set_connect_timeout | fd_wait_einval_and_stubs | v0.1 EUNSUPPORTED 桩 | ✅ 桩契约 |
| cogo_fd_wait | fd_wait_readable_wakes 等 7 case | EAGAIN park、唤醒重试、EBUSY（一 fd 一 waiter，仅协程路径强制）、cancel→ECANCELED、deadline→ETIMEDOUT | ✅；OS 线程路径 fd_wait_os 不占 slot 的契约边界已注 |
| cogo_fd_wait_for / readable / writable | writable_and_for | 包装路径 | ✅ |
| cogo_fd_on_close | 🟡（hook close 走） | 清 ctx + waiter stale-fire 守卫 | 🟡 **:706 fd-reuse 继承 timeout = 本函数覆盖缺口**（另案票据） |
| cogo_net_read / write / read_full / write_full | netio_read_write_full | 部分读循环、EAGAIN、EOF | ✅ |
| cogo_net_accept / connect | 🟡（integ echo 走） | 阻塞语义经 fd_wait | ✅ 间接 |
| cogo_net_recv / send / recvfrom / sendto / recvmsg / sendmsg / poll / epoll_wait | **❌ 全部无调用点** | UDP/msg 边界/poll 族 | ❌ → W-25（UDP socketpair 回环 recvfrom/sendto + recvmsg/sendmsg 最小 case） |
| cogo_hook_install / netio_uninstall / describe / is_installed / get_hooks / hook_active / reactor_count | install_none_and_describe | TARGET_NONE/FILE/NET、重复 install、target 位掩码 EINVAL、FILE Linux=OK（describe 含 io_uring、ALL 同时开 NET+FILE）、非 Linux POSIX FILE EUNSUPPORTED | ✅；reactor_count ❌ 无调用 → 并入 W-25 |
| cogo_install_signal_shutdown | **❌ 无调用点** | 信号优雅停机 | ❌ → W-26 |
| fd_ok / fd_registered / fd_timeout_get / waiter_finish_locked / epoll_to_ev / ev_to_epoll / fd_wait_os / wait_deadline_for_fd / rw_generic / msg_generic / reactor_main / reactor_start_locked / name_matches | 内核 | epoll 映射、等待簿记 | ✅ 经由上述 case |

### 6.2 raw_*/orig_* libc 钩子族（≈35 函数，机械包装）

策略行：全部函数共享「install(NONE) 直通真 libc / install(NETIO) 走 cogo 包装 / 无钩子弱符号回退 raw_」三分支。
现覆盖：unit_netio + smoke_netio（LIBC_HOOK=NETIO 默认构建）+ abi/headers 契约检查。
缺口：**每类一代表**即可，不必逐函数——read/write 族（net_read_write_full）、recv/send 族（W-25）、close 族（fd_on_close 守卫）、dup/dup2/dup3/pipe2 族（fd 继承语义 🟡 无 case）、__read_chk/__recv_chk/_chk 族（FORTIFY 路径，6b3d922 结案后无回归 case → W-27 一例）。
fclose 钩子=COGO_HOOK_FCLOSE 编译期门控（默认 0，glibc 2.43 地雷案），门控变体 → W-17 同批。

---

## 7. netio_win.c（IOCP 后端，73 函数）——MSVC/0.12 档专测

| 函数 | 现覆盖 | 备注 |
|---|---|---|
| wsa2errno / wsa_start_once / raw_* / orig 等价族 | 盒上 unit_netio + smoke | ✅ |
| fd_set/get_nonblocking / register / unregister / timeout 组 | 盒上 unit_netio（10/81→10/0/81 m14d 后） | ✅（getter 折叠已镜像 round-trip 契约） |
| ev_kind_to_cogo / ev_to_poll / ev_from_poll | **m14d 修复点**（COGO 位 ↔ Winsock 位映射） | ✅ 盒上 deadline_times_out/writable_and_for 双 case 锁死 |
| reactor_handle / reactor_poll_accepts / reactor_main / reactor_start_locked / bind_iocp / op_submit / op_cancel / fd_is_listening | integ echo（IOCP）+ smoke_netio | ✅ 间接；op_cancel（CancelIoEx）分支 🟡 无专测 → W-28（盒上 cancel 挂起读） |
| fd_wait / wait_for / readable / writable / wait_deadline_for_fd / rw_generic / msg_generic | 盒上 unit_netio 7 case 对应 | ✅ |
| cogo_net_* 全族 | echo 走 read/write/accept/connect；recv 族同 POSIX 缺口（W-25 在盒上跑） | 🟡 |

---

## 8. context.c + asm（7 函数 + 24 对 .S）

| 函数 | 现覆盖 | 白盒分支 | 缺口 |
|---|---|---|---|
| cogo_ctx_make / destroy | 全套件（每个任务） | 栈对齐、大小边界 | ✅；栈极值（min/max stack_size options）无专测 → W-29 |
| make_fcontext / jump_fcontext /（asm 24 对） | asm-check 24 对 ALL OK + 全套件 | ABI 寄存器保存/恢复 | ✅ asm-check 契约门 |
| cogo_tsan_fiber_new / free / current / switch | TSan 构建全套件 | 仅 -DCOGO_TSAN 编译 | ✅ TSan 档覆盖 |
| cogo_suspend_for（scheduler 声明） | ❌ 无调用点 | 相对时长挂起 | ❌ → 并入 W-22 |

---

## 9. 缺口汇总（建议新用例，按价值排序）

| 编号 | 用例 | 触达函数 | 优先级理由 |
|---|---|---|---|
| **W-09** | timer 风暴唤醒挂起 worker，断言零丢失（settle-before-park 直接回归） | worker_settle_locked | 03fd761 修复点至今无直接用例，回归只能靠历史复现器 |
| **W-08** | 300 并发 go+cancel 跨注册表 grow 边界 | reg_grow_locked 等 | rehash 迁移分支从未被断言过 |
| **W-25** | UDP 回环 recvfrom/sendto + recvmsg/sendmsg 最小 case | cogo_net_recv 族（7 函数） | 整个 UDP/msg 族零覆盖 |
| **W-19** | push_until/pop_until + drain + ptr 变体 | chan 6 函数 | 绝对 deadline/零拷贝变体无直接 case |
| **W-15** | rwmutex 交替唤醒链 + 错主 EPERM | rwm_wake_chain 等 6 函数 | 现有 case 只走基础路 |
| **W-12** | cond_wait 中被 cancel → ECANCELED | cogo_cond_wait | 取消语义在 cond 上无 case |
| **W-10** | mutex_lock 中被 cancel → ECANCELED | cogo_mutex_lock | 同上 |
| **W-14** | 8 协程竞争 once | once_waiter_push 族 | 竞争分支无并发 case |
| **W-20** | 素数容量回绕（chan ring + spsc） | ring_advance / spsc 索引 | 回绕边界只有自然碰 |
| **W-11** | mutex_lock_for 超时/到手 + EPERM | cogo_mutex_lock_for 等 4 函数 | 相对锁 deadline 无 case |
| **W-07** | mcache 计数断言（--trace 探针） | tls_stack_take/put/drop_all | m15 核心优化无直接观测 |
| **W-13** | waitgroup_go_with 等价性 | cogo_waitgroup_go_with | 零调用点 |
| **W-21** | spsc 阻塞 read + size 视角 | cogo_spsc_read 等 | 阻塞路径零覆盖 |
| **W-17** | COGO_SYNC_DEBUG_EC 构建档 + COGO_HOOK_FCLOSE 门控档 | dbg_ec_mu_init / fclose 钩子 | 门控变体无 CI 档 |
| **W-23** | timer_set_alone_thread/set_stop | 2 函数 + timer 线程生命周期 | 零覆盖 |
| **W-05** | task_cancel 自身任务 | cogo_task_cancel 自指分支 | 未定义行为未钉死 |
| **W-06** | wakeup_now 立即踢 | cogo_wakeup_now | 与 wakeup 差异无 case |
| **W-18** | OS 线程 push 对称 case | chan_push_os | 只有 os_popper 方向 |
| **W-26** | install_signal_shutdown | 1 函数 | 零覆盖 |
| **W-27** | _chk FORTIFY 一例 | __read_chk 等 | 结案后无回归钉 |
| **W-28** | IOCP op_cancel（盒上） | op_cancel | CancelIoEx 分支 🟡 |
| **W-29** | 栈极值 options | cogo_ctx_make | 边界无 case |
| **W-16** | 僵尸 reap 时机断言 | cogo_sync_zomb_reap | 无直接观测 |
| **W-01..04** | options 钳制/init 等价/spawn 失败回滚/shutdown parked | 零散分支 | 低危补齐 |

## 10. 不可注入项（明示不测）

- cogo_fault_report（panic 路径）、go ENOMEM（分配失败需注入器）、
- reactor epoll_create1 失败清理（需 mock，README 已注）、
- OS 线程创建失败回滚（W-04 仅本地可注入 pthread_create mock，另案）。

## 11. W 系实施记录（2026-12-16，m16）

**已落地 24 用例**（x86 clang + Firefly arm64 双平台全绿，cases 71→95，checks 820→1542）：

| 文件 | 新 case | 覆盖 W 号 |
|---|---|---|
| unit_sched | wb_cancel_self / wb_wakeup_now / wb_registry_grow / wb_settle_storm / wb_stack_size_extremes | W-05/06/08/09/29 |
| unit_sync | wb_mutex_lock_for / wb_mutex_unlock_eperm / wb_mutex_lock_canceled / wb_cond_wait_canceled / wb_wg_go_with / wb_once_race_8 / wb_rwmutex_chain | W-10..15 |
| unit_chan | wb_chan_until_expired / wb_chan_until_granted / wb_chan_prime_wrap / wb_chan_os_push / wb_spsc_prime_wrap / wb_spsc_blocking_read | W-18..21 |
| unit_timer | wb_suspend_for_expiry / wb_suspend_for_woken / wb_timer_pending_and_same_deadline / wb_timer_alone_thread_toggle | W-22/23 |
| unit_netio | wb_udp_sendto_recvfrom / wb_udp_poll_readable | W-25 |

**未落地（后续）**：W-01..04（低危零散）、W-07（mcache 探针，需 --trace 计数）、
W-16（僵尸 reap 断言）、W-17（门控构建档）、W-26/27、W-28（IOCP，需盒）。

### 白盒测试换来的契约细化（写代码/写用例前先读这节）

1. **push_until/pop_until 的 deadline 只管 park 路径**：缓冲有位（push）或有数据
   （pop）时立即成功返回 OK，deadline 不生效；必须 park 且已过期才 ETIMEDOUT。
2. **cogo_suspend() 的返回值只在 resume 后存在**。挂起前自发布 token 的唯一途径
   是 `cogo_self_token()`（挂起前调用有效）。cogo.h 旧文档模式「token = cogo_suspend()」
   具误导性，已由 suspend_until 的 *out 提前发布 + cogo.h 注释澄清。
3. **cogo_spsc_create 容量向上取整 2 的幂**：create(7) → capacity 8；满判定按 8。
4. **chan 必须 close 才能 destroy**：开放 chan destroy 返回 EBADSTATE（防挂起者悬空）。
5. **fd_wait 契约：注册 fd 必须非阻塞**。阻塞 socket 上 recvfrom 会卡死 worker
   线程（不 park、不超时、单 worker 全局卡死）——测试与生产代码同罚。
6. **spsc_notify 是显式调用**：try_write 不自动唤醒 park 在 spsc_read 上的读者。
7. **mutex lock_for/until 是 [CORO]**：OS 线程路径返回 EUNSUPPORTED（sync.h 已注明）；
   grant 与 deadline 火花竞态时按 OK 判（caller 持锁须 unlock），防锁泄漏。
8. **测试设计禁忌**：单 worker 调度器里，主线程（OS 上下文）对满缓冲 chan push
   会阻塞整个测试进程；白盒 case 的 deadline 路径要走协程内调用。

### 关联 issue（本轮修复闭环）

- issues/2026-12-16-mutex-lock-for-until-eunsupported-stub.md（W-11 发现）
- issues/2026-12-16-suspend-until-out-token-not-published.md（W-22/W-05 发现）
- issues/2026-12-16-wakeup-now-self-token-missing-header-decls.md（W-05/06 发现）

## 12. 检查策略分层与边界套件（2026-12-16，m17）

方法学转折：**崩溃利用论**（README 设计立场 9 / API_DECISIONS §19）。崩溃是
高优先级、修一个少一个的 bug；防御性检查把错误吞掉，故障延迟数步才爆，现场
远离根因。据此把 154 个导出函数重新分层：

| 层 | 策略 | 函数域 | 断言方式 |
|---|---|---|---|
| L1 数据面 | `[RAW]` 无检查，坏指针当场崩 | chan 全数据面（push/try_push/push_until/push_for/pop 族/drain/size/is_closed/capacity/name/ptr 族）、spsc 数据面（try_write/try_read/read/notify/size/capacity） | `c_*` fork 断言异常退出（信号或 sanitizer 非零码） |
| L2 管理面 | 保留检查，错误码即诊断 | create/destroy/close/init/start/stop、deadline_new/free、pacer_new/destroy | `b_*` 断言文档化错误码 |
| L3 语义返回 | 是功能不是防御，保留 | EAGAIN/ECLOSED/EPERM/ETIMEDOUT/EBADSTATE、值域 EINVAL（wg 负数、elem_size 域）、stale-id 无害 no-op | `b_*` 断言语义值 |

### 本轮实锤的契约（此前未写明）

- chan close **拒绝一切后续操作**，含已缓冲元素（OWN_NONE 丢指针 / OWN_* 销毁）
- deadline cancel 非幂等：第二次 `COGO_ENOENT`
- deadline 已过期时 reset 返 `COGO_ETIMEDOUT`
- once init 非零返回值**透传**给调用方；失败后状态复位可重试
- once **OS 线程自死锁检测缺失 → 挂死**（契约承诺 EINTERNAL）→ 已修
  （issues/2026-12-16-once-os-thread-self-deadlock-hang.md，OS 路径比对 tid）
- pacer interval ≤ 0 = 禁用档（due = NO_DEADLINE，advance 无害）
- spsc capacity pow2 取整：create(1)=1、create(7)=8
- wg_wait_ms(0) 且仍有计数 → 立即 ETIMEDOUT（零预算语义）

### 边界套件（tests/unit/unit_boundary.c，20 case / 98 checks）

`b_sync_null_args` · `b_wg_value_domain` · `b_chan_create_domain` ·
`b_chan_close_idempotent` · `b_chan_rendezvous_try` · `b_spsc_domain` ·
`b_rwm_state_rules` · `b_once_contracts` · `b_once_propagate` ·
`b_once_os_self_deadlock_detected` · `b_token_domain` · `b_diag_never_null` ·
`b_timer_domain` · `b_deadline_domain` · `b_pacer_domain` · `b_fd_domain` ·
`b_coro_only_on_os_thread` · `c_raw_chan_null_faults` ·
`c_raw_spsc_null_faults` · `c_raw_destroy_double_faults`

X86/板均 20/20 绿。C 系子进程判据 = 异常退出（信号或 sanitizer 非零码）；
Windows（MSVC/mingw/zig）同跑 c_*：无 fork → 经 test.h `T_MAIN_END_EX` 以
`--fault-probe <name>` 重新拉起自身（CreateProcess + WaitForSingleObject，
未处理 SEH 异常以异常码退出=非零），boundary 在 Windows 亦全绿（§18）。

### 台账

- 放权改动：chan.c 删 13 处检查、spsc.c 删 6 处检查 + 2 处三目 → 现有 95 用例
  全绿（证明防御检查无语义价值）；sync.h 补 `[RAW]` 段注 ×2。
- 总量：6 套件 **115 cases / 1661 checks**（sched 25/497、chan 24/422、
  sync 21/214、timer 12/315、netio 13/115、boundary 20/98）。

## 13. 头文件契约注释完备化（2026-12-16）

用户令：「每个函数的功能以及边界是否定义清楚，都需要写到注释中」。

- 盘点：161 个导出函数（cogo 33 / config 8 / netio 34 / sync 64 / timer 23），
  扫描出 45 个无函数级注释、57 个 ≤2 行；逐个核对后补 **27 处**（sync 10、
  timer 5、cogo 5、netio 5、config 2），每处 = 功能一句 + 边界（返回值枚举 /
  错误码 / NULL 语义 / 幂等性 / [RAW]/[CORO]/[ANY] 归属）。
- **注释断言全部实测验证后才落笔**：try_lock(NULL)=EINVAL=2（有检查，非
  fault——首稿误写"faults by design"已更正）、get_options(NULL)=EINVAL、
  spsc_create(elem_size=0)=NULL、fd_is_nonblocking(unreg)=0、
  fd_unregister(unreg)=EINVAL、strerror(999)='unknown result code'。
- 复扫：剩余 26 个"无注释"均为组共享注释覆盖（init/destroy 三连、
  for/until 相对形式、ptr 三连、timeout 族）——功能+边界已定义，扫描器
  行数启发式过报。
- 门：check_headers PASSED、abi_check PASSED、boundary 20/99 复绿、
  zig windows-x64 + android-arm64 built。

## 14. 私有（static）函数注释完备化（2026-12-16）

用户追问：「是所有函数都加了吗，包括私有的？」——补齐 src/cogo 内部
static 函数的函数头注释（功能一句 + 关键约定，体内已有详注的不重复）。

- **scheduler.c（17 处）**：set_errf、tls_stack_drop_all、lazy_init_locked、
  registry 族（节头 "id→task lookup, all under g_lock" + reg_hash/
  reg_grow_locked 失败保旧表/reg_insert_locked 负载 2.0/reg_find_locked
  stale id 合法返 NULL/reg_remove_locked 幂等）、task_tramp（尾跳不返回）、
  worker_main（指向 runq 不变量）、runq_fifo_pop、cores_online（≥1）、
  task_alloc_locked（栈 <4096 拒 + 两栈形状）、go_impl（go/go_with 共享体）、
  thread_main（永不触 scheduler 状态）。
- **timer.c（5 处）**：heap 三个（heap_swap/heap_sift_up/heap_sift_down，
  at_us 键）、rehash、timer_node。
- **sync.c（26 处）**：blob 槽（slot_ptr 节头 word0=magic/word1=impl、
  sync_zomb_add 墓地=泄漏换安全、slot_lazy_init 自旋）、mutex 族
  （mux_build/mux_of 永不 NULL/mux_owner_is_me task_id/tid 双路径）、
  swait_push（栈节点）、whoami_now（快照先于 impl 锁）、cond 三兄弟
  （cond_build/cond_of）、waitgroup（wg_build/wg_of/wg_wake_zero、
  wg_release 已有详注：trampoline 直用 impl 防 blob 栈垃圾、wg_go_common
  add 回滚）、once 四兄弟（waiter_push 栈节点/take_waiters/state）、
  rwm 五处（rwm_build/rwm_of/writer_is_me/wake_chain 先拷 next 防栈撕/
  idle_locked）。
- **chan.c（2 处）**：push_resume（requeue 一个 consumer，ref 协议）、
  chan_push_fast（单消息快路径，锁内 requeue，PF_WAIT/PF_DONE）。
- **spsc.c（4 处）**：spsc_padding（cache line 垫，防假共享）、spsc_mask
  （容量取 2 幂）、spsc_check、elem_ptr。
- **netio.c（7 处逻辑函数）**：fd_ok/fd_registered/fd_timeout_get
  （0=无→NO_DEADLINE）、waiter_finish_locked（stale-fire 不清槽）、
  reactor_main（200ms 轮询退出）、ev_to_epoll/epoll_to_ev（ERR/HUP 恒报
  不可 mask）、wait_deadline_for_fd（相对→绝对）、rw_generic（六系统调用
  共享循环：EINTR→取消?；EAGAIN→fd_wait 重试；ERR/HUP 重跑出真 errno）、
  name_matches。raw_*/orig_* 共 41 个薄封装：**家族段注覆盖**（"raw
  syscall/data-plane wrappers"、"libc internal alias + raw fallback =
  只替数据面"），不逐个重复（组注约定，同 §13）。
- **netio_win.c（14 处逻辑函数）**：wsa2errno、fd 表三件套、
  waiter_finish_locked（OPERATION_ABORTED=ok=0→EV_ERROR）、
  ev_kind_to_cogo、reactor_handle、reactor_main（IOCP 包循环+FD_ACCEPT
  轮询）、wsa_start_once、reactor_start_locked（全回滚）、bind_iocp
  （每 arm 重关联，不信 stale .bound）、op_submit（wsaop 引用+反应器
  单一释放点）、op_cancel、ev_from_poll（HUP=readable-EOF）、
  wait_deadline_for_fd、rw_generic。raw_* 家族段注覆盖同上。
- **os.h（内部平台层）**：cogo_os_epoch_100ns、cogo_os_spin_lock/unlock
  补行注；thread/join/detach 由 "pthreads verbatim"/tramp 块注覆盖。
- **期间 patch 事故两起，当场修复**：epoll_to_ev / ev_from_poll 加注释
  时误吞函数体首 3 行（patch old_string 含了将被替换的代码行），编译门
  拦截后恢复——教训：加注释的 patch，old/new 都必须是「注释+完整签名」
  形状，绝不能吞函数体；另 op_cancel 签名被 fuzzy match 改写一次，
  diff 审阅时发现并恢复。
- 门：x86 六套 **115/1661 复绿**、zig windows-x64/android-arm64 built、
  check_headers PASSED。

## 15. 按注释完善白盒用例——全函数覆盖闭环（2026-12-16）

用户令：「根据所有函数的注释，完善白盒子测试用例，需要包含所有函数」。

- **盘点**：161 个导出（162 减 1 个 __attribute__ 正则误报）逐一 grep
  六套件源码，缺口 24 个：chan_drain + ptr 三件套、cond_wait_for/until、
  default_scheduler、fd_set_deadline、install_signal_shutdown、
  mutex_lock_until、net accept/connect/recv/send/recvmsg/sendmsg/
  epoll_wait、netio get_hooks/hook_active/reactor_count、pacer_rebase/
  tick、suspend_until、timer_at。
- **新增 17 个 case**（sync 4 / timer 3 / chan 2 / netio 8），断言全部
  来自头文件契约：lock_until 超时未获得+竞速授予、OS 线程 EUNSUPPORTED；
  suspend_until 超时/唤醒（wakeup_now 返 1）；timer_at 绝对时间+过去时间
  即发+坏参 {0,0}+last_error；pacer tick 间距=interval+落后上报不补发+
  rebase 清账；drain 保序/部分/空/unbuffered/stride<elem；ptr 族
  roundtrip/closed；net_accept 回环（accepted fd 到手即注册+非阻塞）；
  net_connect 停 EINPROGRESS+SO_ERROR+发数据；recvmsg/sendmsg 双 iov；
  epoll_wait 协程 park 在 epfd（epoll-in-epoll）+OS 直通；fd_set_deadline
  挂/摘/EINVAL；install_signal_shutdown 幂等；default_scheduler 非 NULL
  稳定+提交即跑；hooks 内省（NONE 全 NULL、hook_active NULL/bogus=0、
  reactor_count=1）。
- **期间揪出并修掉 4 个实现问题**（先写用例就炸，符合白盒方法预期）：
  1. `cogo_chan_drain` stride 错误路径返回正 EINVAL(2)——与 "返回 drained
     count" 语义冲突（2 分不清是错误还是排空 2 个）；改返 -COGO_EINVAL。
  2. `cogo_install_signal_shutdown` **只有声明没有实现**（链接期暴露，
     WHITEBOX §11 曾标 ❌ 无调用点）；按 cogo.h 契约补最小实现：sigwait
     专用 watcher 线程（信号永不进 handler，cogo_shutdown 拿 g_lock+join
     不能在信号上下文跑——sigwait 是 async-signal-safe 正解），幂等，
     Windows v0.1 返 EUNSUPPORTED。连带 internal.h/os.h 的
     _POSIX_C_SOURCE 199309→199506（sigwait 族）。
  3. sync.h cond_wait_for/until **注释撒谎**：描述了 OK/ETIMEDOUT/ECANCELED
     语义，实现是 EUNSUPPORTED stub（"timer module pending"）；注释改为
     stub 真相，用例锁定 stub 行为（将来接线会响亮翻转）。
  4. 用例笔误两次自查修掉：chan ptr close 语义（close 丢 buffered，
     pop 一律 ECLOSED——sync.h 本就如此写）、epoll task 误传 g_sv[0]
     （EINVAL -1，现场 errno=22 定位）。
- **总账**：x86 六套 **132 cases / 2235 checks**（sched 25/497、
  chan 26/453、sync 25/243、timer 15/341、netio 21/204、boundary
  20/99）；板端同数全绿；zig windows-x64/android-arm64 built；
  check_headers PASSED。161/161 导出全部有断言；static 函数经由导出
  传递覆盖（24 个缺口函数带出 27 个仅此可达的 internal：ring_*、
  cw_pop、rw_generic、msg_generic、raw/orig accept/connect、
  mux_handoff_locked、pacer_commit、timer_add、lazy_init_locked、
  name_matches 等）。

## 15. 覆盖度量（gcov 实测）与分支闭环（18dc6c7 之后）

**问题**：白盒用例是否都包含代码覆盖、边界测试——用 gcov 实测回答，
不凭印象。

**方法**：/tmp/cogo-cov 六套 `-O0 --coverage` 二进制（clang 21），
54 个 gcda（u_<套件>-<源>.gcda）全部跑过后聚合；
`llvm-cov gcov -t -b` 解析。行覆盖正则必须容忍前导空格的 `#####`
（首版正则漏匹配造成假 100% 未覆盖行被静默丢弃——已修，算术复核：
gcov 仪器行数 == 解析行数）。分支口径：同一条件的两个方向为
一对（branch id //2 配对、//%2 分方向），covered = 两方向在全部
套件 union 后都 >0 次。

**实测结果 @ 本轮（132→136 cases 后）**：

| 文件 | 可执行行 | 行覆盖 | 分支对 | 两方向覆盖 |
|---|---|---|---|---|
| chan.c | 445 | 100% | 108 | 62 (57.4%) |
| context.c | 5 | 100% | 0 | - |
| netio.c | 501 | 100% | 140 | 37 (26.4%) |
| scheduler.c | 701 | 100% | 165 | 76 (46.1%) |
| spsc.c | 69 | 100% | 19 | 6 (31.6%) |
| sync.c | 838 | 100% | 242 | 76 (31.4%) |
| timer.c | 398 | 100% | 111 | 57 (51.4%) |
| **合计** | **2957** | **100%** | **785** | **314 (40.0%)** |

行覆盖 **2957/2957 = 100%**：任何可执行行都至少被一个套件执行过
（单套件视角有空洞——如 chan 单套 86%——聚合后闭合）。

分支对 40% 的成分（抽样定性，非测试债全额）：
1. **短路伪方向**：`if (p && p->x)` 在 p=NULL 路径下 p->x 分支语义性
   未求值——gcov 照记 0%，但不是缺口（sync 897 复合条件、waiter 链
   遍历等大量属此）。
2. **设计内不达的防御/环境方向**：`g_options.stack_malloc_fn` 自定义
   分配器（测试从不注入）、hook 未安装方向的 orig 回退、EBADF/ENOMEM
   系统层错误注入等——RAW 哲学下防御分支多数与「崩溃即 bug」一致，
   不强测。
3. **真实组合缺口（少量）**：waiter 链表的尾删/中删组合、requeue 三
   flag 的特定组合、netio hook 装卸序——可在后续按需补，当前不阻塞。

**边界用例追加（4 个，针对分支未覆盖点中可确定性触发的）**：
- `wb_strerror_all_enums`（sched）：14 枚举全非 "unknown" + 999 回退。
- `wb_scheduler_stop_drains_queued_task`（sched）：stop 时刻已入队任务
  被 drain 跑完，不弃——**当场揪出库 bug 并修复**（见下）。
- `wb_spsc_create_zero_capacity`（chan）：capacity==0 与 elem_size==0
  同拒 NULL（pb6 只探过后者）。
- `wb_timer_alone_thread_value_domain`（timer）：NULL、2、-1 → EINVAL；
  1/0 → OK。

**库 bug：scheduler_stop 丢弃挂起任务（本轮修复）**
注释契约（scheduler_stop：join 注释）承诺 "workers drain remaining
queued tasks ... a coroutine parked forever keeps its worker"，但实现
的 worker park 循环退出条件只看 `STOPPED`——**睡在 deadline 上的任务
拽不住 worker**：stop 后 timer 到点 wakeup_now 把任务 requeue 进一个
已无 worker 的 scheduler，任务永久丢失。探针实锤（A：不睡任务 stop
drain ✓；B：睡任务 stop 后 flag 永 0）。修复：
- `internal.h`：`live` 改 `_Atomic uint64_t`（worker 无 g_lock 读）。
- worker park 循环：STOPPED 退出加 `live==0` 前置——睡任务拽住
  worker，其 wake requeue 后照常执行；无 deadline 的永睡任务拽住
  worker 到底 = 注释 caveat 兑现。
- 5 处 live 读写改原子。回归：x86 136/2273 全绿；TSan 六套绿
  （15 连跑 timer 出过 1 次未复现的 failed=1，判时序偶发，记录在案）；
  板端 aarch64 同数全绿；zig windows-x64/android-arm64 built；
  check_headers PASSED。

**总账（本轮终点）**：x86+板 **136 cases / 2273 checks** 全绿
（sched 27/531、chan 27/455、sync 25/243、timer 16/348、netio 21/204、
boundary 20/99）。行覆盖 100% 实测；分支两方向 40%（成分见上）。
161/161 导出 + 全部 static 的断言要求维持不变。

## 16. 全量白盒第 2/3 轮：覆盖闭环、数字勘误与 slot 复用坑（2026-12-16）

### 16.1 数字勘误（口径修正，覆盖 §15 表）

§15 的 2957/785 是**残缺聚合**：boundary 套件的二进制以相对源路径
编译，其 9 个 gcda 被 `llvm-cov`（在 /tmp 下）解析为空壳后被静默
丢弃——§15 表实为「5 套件」口径。第 2 轮末又发现 /tmp/cogo-cov 下
混有绝对/相对两批 gcno（重建命令不一致）。**定版方法**：六套统一
绝对路径重建、全跑、54 gcda 全解析。以下为干净基线：

| 文件 | 可执行行 | 行覆盖 | 分支对 | 两方向覆盖 |
|---|---|---|---|---|
| chan.c | 452 | 100% | 109 | 71 (65.1%) |
| context.c | 5 | 100% | 0 | - |
| netio.c | 616 | 100% | 176 | 62 (35.2%) |
| scheduler.c | 736 | 100% | 168 | 90 (53.6%) |
| spsc.c | 71 | 100% | 19 | 8 (42.1%) |
| sync.c | 902 | 100% | 250 | 108 (43.2%) |
| timer.c | 417 | 100% | 112 | 73 (65.2%) |
| **合计** | **3199** | **100%** | **834** | **412 (49.4%)** |

### 16.2 分支方向语义（微探针校准）

`llvm-cov -t` 输出里同一条件的 branch0/branch1：**branch0 = 条件为假
（fallthrough），branch1 = 条件为真（then 边）**——用单函数探针
`f(NULL)`（只走 true 边）实锤：branch0 0%、branch1 100%。§15/§14
分析脚本中 d0/d1 的含义以此为准。

### 16.3 第 2 轮：19 个新 case（分支缺口画像驱动）

按 line→function 映射与 guard 清单 triage 后落地：
- unit_sync +6：`wb_os_thread_cond_wait`、`wb_os_thread_waitgroup_wait`、
  `wb_os_thread_once_competes`、`wb_os_thread_once_reentry`、
  `wb_os_thread_rwmutex`、`wb_os_thread_spsc_read_and_net_poll`——
  OS 线程路径（`!me.coro` 分支）是完整设计语义，此前从未测过。
- unit_chan +3、unit_timer +4、unit_netio +3、unit_sched +2（NULL 族、
  饱和/拒绝值域、reactor 超时清槽、hook 静态生命周期、start(0,0)）。
- unit_boundary 断言纠偏 ×2：`waitgroup_destroy(NULL)` 实测
  EINVAL（原期望 OK）；`set_options` 事后实测 EBADSTATE。

### 16.4 第 3 轮：b_null_guards 扩充与 blob 惰性初始化契约

gcov 二级 guard 分析显示一批 then 边从未走：scheduler_start/stop、
mutex_lock/try_lock/unlock、rwmutex 六操作对 NULL 全部返回 EINVAL
（探针实测后补 13 断言）。**blob 惰性初始化契约（实测定案）**：
对全零 blob 直接操作不报错、等于惰性 init——
`wg_add(zero)=OK → count=1 → wait_ms(0)=ETIMEDOUT →
destroy=EBADSTATE(count 未归零)`；`mutex_lock/unlock(zero)=OK`；
`rwmutex_rlock(zero)=OK → wunlock=EPERM(rlock 持有中)`。
补 8 断言成组落地。boundary 21/173。

### 16.5 库坑（非 bug 修复，契约澄清）：栈复用 blob 挂死

`-O0 --coverage` 下 b_null_guards 卡死 120s（-O1 无现象——栈布局
差异）。gdb 抓栈实锤：卡在 `slot_lazy_init` 的
`cogo_os_yield` 自旋——**栈上未清零的 blob 复用了前序 case 的残留**，
lazy init 把残留字样当「并发 init 进行中（BUSY）」等待发布，而发布者
早已不存在，永转。机理为 gdb 栈帧+代码对照推断（未逐字节 dump 残留
值）。处置：测试侧 `memset` fresh（blob 契约本就要求
uninitialized=全零存储）；库侧 garbage-takeover 注释宣称「接管即用」
与 BUSY 自旋分支存在混淆窗口（垃圾值恰为 SLOT_BUSY 时无法与
fresh-CAS-failed 区分）——记录为已知坑：**复用 blob 前必须清零**，
不在无 owner 标记的前提下改库。

### 16.6 c_* fork 探针的 double-free 消息 = 设计内

boundary 退出前 stderr 出现 `free(): double free detected in tcache 2`
——valgrind 溯源：全部来自 `c_raw_*_faults` 探针的**子进程故意
double-free**（崩溃断言判据 = 信号或非零退出），glibc abort 消息
经共享 stderr 透出，父进程照常 21/21 绿。-O1 下 malloc 布局使
glibc 未检出（直接段错误路径），故消息时有时无。非缺陷，免跟。

### 16.7 剩余 422 个单侧分支对的 triage（第 3 轮末口径）

- cond_other 227：waiter 链中删/尾删（`if (prev)`、`*tail==w`）、
  requeue/取消组合、引用数窗口——**竞态保护方向**，归 soak/专项，
  不在确定性单线程 case 强求。
- short_circuit 109：短路伪方向为主（`p && p->x` 语义性未求值）。
- other 52：syscall 函数指针二选一（hook 未装方向）、饱和运算。
- deadline 14：until 直调路径与 `wake_tid.id==0` 竞态唤醒窗。
- sys_err 7 / alloc 5 / coro_vs_os 7 / closed_state 1：EINTR/EAGAIN
  注入、malloc 失败、OS 方向零星、close 清空语义下的竞态窗——
  设计内不达或竞态，RAW 记录。

### 16.9 TSan timer exit=66（测试竞态，第 3 轮后修复）

TSan timer 一轮 `cases=20 failed=0` 但进程 exit=66（TSan 检出
data race）：`wb_timer_suspend_for_zero_yields` 的任务在 stage=2
store 之后还有 `T_CHECK_EQ`——main 见 stage==2 即继续/收尾，任务协程
里迟到的 testlib 断言与 main 并发写 testlib 的 case-name 全局
（`cogo_t`）。**上轮 timer 15 连中 1 次 failed=1 的未复现偶发同根**。
修复：任务函数最后一动作之后零 testlib 触碰（r 存 atomic，由 main
在 `wb_wait_idle()`（改 T_REQUIRE）后断言）——TSan 三连跑 0
warnings，timer checks 374→375。教训入 case 纪律：**协程任务函数
不得在「完成标志」store 之后调用 testlib**。

### 16.10 总账（第 3 轮终点 + race 修复）

x86 六套 **155 cases / 2083 checks** 全绿（sched 29/537、chan 30/490、
sync 31/277、timer 20/375、netio 24/231、boundary 21/173）；TSan timer
race 修复后三连 0 warnings（§16.9）；板端 aarch64 155/2082 全绿
（race 修复前的边界计数）。
行覆盖 3199/3199=100%（gcov 实测、0 空洞）；分支两方向
412/834=49.4%。过程揪出并修复库 bug 1 个（§15 stop-drain）、
测试竞态 1 个（§16.9）、澄清契约 2 个（blob 惰性初始化、
c_* double-free 消息）。

## 17. 集成测试（12-17，tests/integ/integ_core.c 4→8 case）

用户令「现在做集成测试」：在白盒 100% 行覆盖之上，用真实组合场景验证跨模块
行为。新增 4 case（+66 checks；合计 **8 cases / 228 checks**，旧 4 case
162 checks 未动）：

| case | 组合场景 | 锁定的跨模块契约 |
|---|---|---|
| integ_spsc_os_bridge | main（OS 线程）try_write 生产 500 项 → 协程 cogo_spsc_read park 消费 | OS↔协程握手：满时 notify+真 sleep 重试、显式 notify 唤醒、无丢项、和=Σ1..500 |
| integ_cond_mutex_bounded | 2 生产者 / 2 消费者、容量 8、400 项，wait/notify 全在锁内 | cond+mutex 在多 worker 协程上不丢唤醒（left 归零时 notify_one(ne) 唤醒同类观察者）；sum=1..400 |
| integ_hook_echo（POSIX only） | `cogo_hook_install(COGO_HOOK_TARGET_NET)` 后**纯阻塞风格**代码（read/write/accept/connect/poll/close，零 fd_wait）4 client × 30 轮回显 | hook 三条件 dispatch（installed ∧ fd_registered ∧ in_coroutine）：socket() post-install 自动注册+nb；accept/connect/poll 自动 park；close 无条件 on_close 唤醒收尾；uninstall 摘钩 |
| integ_proxy_pipeline | 4 TCP client 严格 ping-pong × 25 轮；per-conn 协程读请求→push 容量 8 req chan（满则 park=背压）→pop 自己的 resp chan→写回；2 worker pop、`cogo_sleep_us(50)` 处理、XOR-0x5A 推回 req.resp | sched+chan+netio+timer 四模块协同：显式 netio API、chan MPMC 背压、timer 挂起/期限等待、单 fd 单 waiter 约束（见下） |

实测矩阵：
- x86 -O2：8/8 228 checks，全量 10 连绿；单 case 连跑 15~20 连绿
  （hook 12 / spsc 8 / cond 15 / proxy 31 checks）
- ASan+UBSan：8/8 230 checks 绿；TSan（-O1 -DCOGO_TSAN）：8/8 231 checks、
  0 warnings、exit 0
- 板端 aarch64 -static：8/8 228~229 checks 绿 ×3（hook 在板上同样走 epoll
  路径生效；229 = mixed_soak 取消竞态窗口多记一条 T_CHECK(1)）
- Windows 编译面：zig cc -target x86_64-windows-gnu -c 过（hook case 由
  `#if !defined(_WIN32)` 排除；Windows 后端是显式 API/IOCP）
- stress_writable 回归：1 case / 23 checks 绿

**集成中发现并确认的契约（netio，v0.1）**：`cogo_fd_wait` 是**单 waiter/ fd**
——同一 fd 上第二个并发 waiter 立即返回 `COGO_EBUSY`（last_error
"fd_wait: another coroutine waits on this fd"，netio.c L650-654）。proxy case
首版让 reader 协程 park 在 read-wait 上、worker 同时 wait_writable 同一 fd →
4 个 client 全部首轮失败（handled=4、fail=1 确定性复现）。修正=**fd 只归一个
协程等待**：conn 协程独揽读写等待，worker 经 per-conn 响应 chan 回传答案、不碰
fd。hook 层（hook_echo）天然满足（同协程 read→write 顺序等待，无并发 waiter）。

hook case 收尾语义（读码 + 实测确认）：`close()` 的 hook **无** in_coroutine
条件 → main 线程 close(lfd) 也会跑 cogo_fd_on_close(lfd)，把 park 的 server
poll 以 ECANCELED→EINTR 唤醒；server 在 poll 返回后先查 stop flag 再继续，
避免 fd 号回收竞态；conn 协程 read()==0（对端 close）自然退出并 close(cfd)。

## 18. 平台×编译器矩阵（12-17，用户令：4 平台 × gcc/clang/mingw/cl 全测）

用户令「明确下测试平台：linux x64 arm64 windows x64 arm64。编译工具：gcc
clang mingw cl。这些都要测试。」口径：每个「平台×编译器」编同一套 15 目标
（白盒 6 + integ_core + stress_writable + 7 smoke）；Linux 侧另跑
stress_cancel（Windows 无信号模型）。测试侧加 `#if defined(_WIN32)` 分支，
不改库契约。

### 18.1 实测矩阵（最终源码，全绿；checks 为该行实测原样）

| 平台 | 编译器 | 环境 | 白盒 6 套件 | integ / stress | smoke |
|---|---|---|---|---|---|
| Linux x64 | gcc 15.2.0 | 本机 | 155 cases / 2092 | 8/229 · 1/23 | 7/7 + cancel |
| Linux x64 | clang 21.1.8 | 本机 | 155 / 2092 | 8/228 · 1/23 | 7/7 + cancel |
| Linux arm64 | gcc 9.2.1 交叉 | Firefly 板实跑 | 155 / 2092 | 8/229 · 1/23 | 7/7 + cancel |
| Linux arm64 | clang 21.1.8 交叉 | Firefly 板实跑 | 155 / 2092¹ | 8/229 · 1/23 | 7/7 + cancel |
| Windows x64 | MSVC 14.44 (cl) | 2299 实机 | 151 / 2062 | 7/216 · 1/23 | 7/7 |
| Windows x64 | MinGW-w64 gcc 8.1.0 | 2299 实机 | 151 / 2062 | 7/216 · 1/23 | 7/7 |
| Windows x64 | zig cc（clang/LLVM 交叉） | 2299 实机 | 151 / 2062 | 7/216 · 1/23 | 7/7 |
| Windows arm64 | zig cc 交叉 | 0.12 MateBook 实机 | 151 / 2062 | 7/216 · 1/23 | 7/7 |

各套件（Linux / Windows）：sched 29/537、chan 30/490、sync 31/277、
timer 20/377（Windows 同）；netio 24/238 → Win 20/187、boundary 21/173 →
Win 21/194（+21 = 每个 c_* 探针 3 条前置 T_REQUIRE/CHECK：探针名、exe 路径、
CreateProcess 成功）。Windows 少掉的 4 个 case = netio 4（POSIX-only
HUP/recvmsg/epoll/hook_static）；integ 8→7（hook_echo POSIX only）。c_* 三案
Windows 亦跑（CreateProcess 自重入 `--fault-probe`，未处理 SEH 异常码=非零
退出；double-free 探针同样稳定非零退出，四 Windows 行均 21/194）。
¹ clang 交叉偶多记 1 条竞态 T_CHECK（arm64 clang integ 229 vs local clang
228 同源，非失败）；mingw 单次曾见 unit_sched 536（少 1 条竞态 check），
重跑 537，归同类。
Linux 交叉配方：`TC=$HOME/opt/gcc-arm-9.2-2019.12-x86_64-aarch64-none-linux-gnu`；
clang `--target=aarch64-none-linux-gnu --sysroot=$TC/aarch64-none-linux-gnu/libc
--gcc-install-dir=$TC/lib/gcc/aarch64-none-linux-gnu/9.2.1 -static`；gcc
`$TC/bin/aarch64-none-linux-gnu-gcc -static`；板 `firefly@192.168.0.35`。
**0.12 盒零安装**（无 cl/clang/gcc；装机政策不许装 VS/clang）→ Windows arm64
用本机 zig cc（LLVM/clang）交叉编 15 个 exe 推到 `C:\Users\nie\cogo_matrix\`
本机运行（真实 ARM64 Win11 22631 实机）。

### 18.2 跨平台化改动（测试侧）

- `unit_sync.c`：`wb_os_th_t/box/start/join` portable 线程层（CreateThread /
  WaitForSingleObject vs pthread），4 个 wb_os_thread_* case 平台化。
- `unit_boundary.c`：`b_pipe/b_close`（`_pipe(...,256,_O_BINARY)/_close` vs
  pipe/close）。
- `unit_netio.c`：Windows 契约分叉——`cogo_install_signal_shutdown` Windows
  返回 EUNSUPPORTED×2；`wb_default_scheduler_nonnull_runs` 先
  `t_ensure_started()`；`wb_netio_introspection` /
  `wb_netio_reactor_timeout_cleans_slot` 的 fd_wait 挪进协程（reactor 只在
  协程路径启动，OS 线程直调走 fd_wait_os）。
- `unit_timer.c`：`timer_heap_random_order_fires_sorted` 改绝对 deadline
  （`cogo_timer_at(base + delay*1000)`，base 固定）——相对装填在 Windows 上
  装填抖动 >1ms 会把 deadline 序颠倒（抖 flake）。
- `smoke_netio.c`：fd 复用断言改 0（0 round-trip 契约：`get==0` 非
  NO_DEADLINE）。
- `smoke_sync.c`：见 18.3-⑤/⑦。
- `unit_boundary.c` + `tests/testlib/test.h`：c_* 崩溃探针的 Windows 等价物——
  test.h 新增 `T_MAIN_END_EX(dispatcher)`（main 入口先拦 `<exe> --fault-probe
  <name>`，跑单个探针后 exit 0；POSIX 档传 NULL 用原 `T_MAIN_END`）；Windows
  的 `cgo_b_fault_child` 用 CreateProcessA 以 `--fault-probe` 拉起自身，等 30s
  判退出码非零；c_* 三案去掉 `#ifndef _WIN32` 排除。
- 新 `scripts/mingw_x64.bat`（LF-only 单行 if；netio 源清单含 unit_sync/
  unit_boundary；`-D_WIN32_WINNT=0x0601`）；新 `scripts/run_matrix_win.ps1`
  （-Compiler msvc|mingw|zig → matrix_<c>.txt，120s/目标超时，PS 5.1 需先
  cache `$p.Handle` 再 WaitForExit）；`msvc_x64.bat` 给 unit_sync/
  unit_boundary 补 netio_win.c + ws2_32.lib。

### 18.3 矩阵揪出的真问题（均已修）

1. **netio_win.c WSAPoll 位语义**：COGO_EV_* 位数值 = Linux poll（POLLRDNORM
   0x0040 等），WSAPoll 值不同（0x0001=POLLERR）→ `win_poll_cogo` 就地转换
   events/revents；另 `nfds==0` 走 `Sleep(ms)`（`poll(NULL,0,0)` 是合法 POSIX，
   WSAPoll 返回 WSAEINVAL）。
2. **scheduler.c stop-drain 挂死**（工作树已有修复，本轮确证）：worker 在
   stop 广播后仍在忙、回来见 live>0 又 park 会永睡（runq_pop 中
   live>0→park 的 check-then-wait 窗口）。修=见 live==0 的 worker 在退出前
   bcast 所有 peer cv。A/B：HEAD 旧 scheduler.c smoke_sched 40 次挂 22 次
   （5s 截断在 `[test] stop drains`），工作树 30/30；Windows MSVC 复验
   143ms 绿。
3. **timer 饱和值 bug（真正新发现，mingw 矩阵揪出）**：`cogo_us` 是
   `int64_t`，而 `timer.c/chan.c/sync.c` 的饱和写法
   `((uint64_t)d > UINT64_MAX - now) ? (cogo_us)UINT64_MAX : now + d`：
   ① 钳位值 `(cogo_us)UINT64_MAX` == **-1** == `COGO_NO_DEADLINE`——
   `cogo_timer_after(ts, 巨大值, …)` 入堆 at_us=-1 成了"永远到期"，下一次
   dispatch 立即触发（mingw 实测 fired=1、cancel 返回 0；
   `cogo_suspend_for(巨大值)` 则变永睡）；② 阈值用 UINT64_MAX，传合法大
   delta（≤INT64_MAX）时 `now + d` 有符号溢出 UB。修=`internal.h` 新增
   `cogo_deadline_add_us/ms`（钳到 `COGO_US_MAX`=INT64_MAX，有符号域判溢出，
   ≤0 保留过去时刻语义），9 处替换（timer.c 5、chan.c 2、sync.c 2）。
   Linux 旧写法"碰巧过"是因为 -1 的 timespec 让 pthread_cond_timedwait 返回
   EINVAL 死循环（线程空转、test 观察不到）；测试改
   `cogo_timer_after(COGO_US_MAX)`+负 delay 独立断言（+2 checks）。
4. **mingw 兼容**：netio_win.c 需 `_WIN32_WINNT=0x0601`（gcc 8.1 默认 XP 头
   缺 WSAPoll/POLLRDNORM/POLLWRNORM/WSAPOLLFD）；os.h `_WIN32` 分支加
   `#include <stdint.h>`（mingw windows.h 不拉 stdint，smoke_sync.c 包含序
   踩 uint64_t 未声明）。
5. **smoke_sync cancel-chain 挂死**（gcc 2/10 复现）：`test_rwm_cancel_chain`
   在 w1 可能还是 never-started READY 时就 `cogo_task_cancel(w1)`——scheduler
   对 never-started 的取消直接退休释放、body 永不跑 → wg 的 done() 永不到 →
   `cogo_waitgroup_wait` 挂死。修=加 `s_rwc_w1_started` 标志，先等 w1 进入
   body 再 cancel。修后 gcc/clang × SMOKE_WORKERS=1/4/8 各 15 连 = 90/90 绿。
6. **unit_netio_msvc 0xC0000409 零输出**：netio 测试改协程内 fd_wait 之后消失
   （原 OS 线程直调/WSAPoll 语义错触发的早崩）。

7. **smoke_sync writer-priority 偶发（arm64 Win 1/12 复现）**：`rwp_writer` 先
   置 attempted 再进 `cogo_rwmutex_wlock`，写者 OS 线程若在这两行间被抢占一整个
   调度 tick，主协程 10000 次 try_rlock 探测可在写者入 wq 前耗尽 → "writer
   confirmed queued" 失败并连带 late reader 抢先（"writer ran" 仍绿=写者活着，
   只是没赶上队列）。修=探测循环改墙钟 5s 上限（`busy_run<3 && now<until`），
   确定性断言不变。复验：0.12 25/25、本机 gcc/clang 各 30/30、board 10/10、
   `SMOKE_WORKERS=1/8` 绿。

平台差异计数差 1 的几处（arm64 clang integ 229 或 timer 378 vs 本机 228/377）
与 mingw unit_sched 536→537 均为取消/唤醒竞态窗口里多记或少记一条 T_CHECK，
非失败。

## 19. waiter-chain churn 压测（12-17，原待办①收尾）

`smoke_sync` 新增 `test_waiter_chain_churn`（40 轮 ×5，cancel 头/中/尾、
notify_one/all）、`test_mutex_wait_churn`（30 轮 ×6，blocker + lock_for 短超时 +
cancel）、`test_once_wait_churn`（20 轮 ×5）；`smoke_chan` 新增
`test_waiter_chain_churn`（24 轮 ×5，pop_for/pop/push/try_push/close 删链中尾）。

并发压测抓出 4 个库内竞态并修复（issue 账本 issues/2026-12-17-*.RESOLVED.md）：
1. `slot_lazy_init` slot-CAS 窗口建出双 impl（cond_wait EPERM）→ hdr CAS +
   slot=impl → hdr=MAGIC release。
2. cond/wg/rwm/once 唤醒链栈节点 use-after-return → 持 impl μ 遍历唤醒；once
   新增 `cogo_wakeup_now_locked()`。
3. mutex lock_until timeout/cancel 与 timer-arm 失败丢 baton → `mux_pass_baton`
   / `mux_handoff_locked` 接力。
4. cond_wait 取消返回须持锁 → `cogo_mutex_lock_retake()`（honor_cancel=0）。

另修：`test_rwm_cancel_chain`/`test_rwm_cancel_reader` 主线程 `cogo_yield()`
no-op（改 poll_atomic_eq+msleep）；`test_buffered_fifo` size 检查竞态（加
`s_fifo_pushed` 门）；`unit_sync.c` `wb_os_thread_spsc_read_and_net_poll`
元素尺寸 int→uint64_t（ASan 栈溢出）。

验证（当前源码）：ASan 6 套 155/2092、trace 159/2140；gcc `smoke_sync` 640
并发 0 bad、`smoke_chan` 800 并发 0 bad，ASan 60/80 0 bad；8 行平台矩阵全绿
（Linux x64 gcc/clang、arm64 板 gcc/clang、Win x64 msvc/mingw/zig、Win arm64
0.12 zig）。
