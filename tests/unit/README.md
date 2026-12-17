# cogo 单元测试台账

> 用途：改了库功能后按本表复测。每个 case 锁定一个契约或一条代码路径；
> 断言写在 case 内部，本表只做索引。全部基于 `tests/testlib/test.h` harness
> （机器可读尾行 `## TEST RESULT: cases=N failed=K checks=M`）。

## 复测速查

```bash
# 本地一键：五套件 ASan+UBSan（改功能后必跑）
bash scripts/test_unit.sh

# 本地一键：TSan（动了并发/OS 线程路径后必跑）
bash scripts/test_unit.sh --tsan

# 只跑某个 case / 名字含关键字的 case
bash scripts/test_unit.sh --filter rendezvous

# x64 盒 MSVC（改动涉及平台分叉后跑；单套件单命令，防批量超时）
# 见 scripts/msvc_x64.bat unit_<t>；盒路径 C:\Users\<user>\cogo

# x64 盒全矩阵（15 目标 = 白盒 6 + integ_core + stress_writable + 7 smoke）
#   msvc  -> scripts\msvc_x64.bat         mingw -> scripts\mingw_x64.bat (C:\mingw64 gcc 8.1)
#   zig   -> 本机 zig cc 交叉产物 *_zig.exe 预先推到盒上（-Compiler zig 只跑不编）
powershell -NoProfile -ExecutionPolicy Bypass -File scripts\run_matrix_win.ps1 -Compiler msvc
```

判定标准（2026-12-16 白盒 W 系落地后实测，clang 本地）：`cases=95 failed=0`，
五套件 checks 合计 1542（sched 25/497、sync 21/214、chan 24/422、timer 12/314、
netio 13/115）；x86 与 Firefly arm64 双平台一致。W 系前基线 71/820；
trace 模式六套件 75/868。netio 的 HUP case 是 POSIX-only `#if !defined(_WIN32)`，
平台分叉处差异见各 case 注释；盒上 MSVC 全套计数以盒上实测为准（m14 时点 59/700）。

## 套件 × case 台账

### unit_sched（20 case）—— scheduler / context / wakeup / cancel
| case | 锁定的契约 |
|---|---|
| options_roundtrip | cogo_options 字段默认值与 setter 往返 |
| version_positive | cogo_version() 非空且非零 |
| is_coroutine_false_on_main | 主线程 cogo_is_coroutine()==0（context asm 路径健康） |
| start_is_idempotent_or_ebadstate | 二次 cogo_start 返 OK 或 EBADSTATE，不崩 |
| go_runs_task_and_drains | go 后 drain 保证任务跑完 |
| yield_resumes_after_n_switches | yield 语义：让出后从断点续跑 |
| yield_count_increments | 计数器跨 yield 累加（栈/寄存器保存正确） |
| suspend_wake_from_main | **suspend 前必须把数据发布到共享内存**（token 语义） |
| wakeup_stale_token_returns_zero | wakeup one-shot：旧 epoch token 返 0，不误醒 |
| cancel_parked_coroutine | cancel 唤醒 park 中的协程，canceled 标志可见 |
| sleep_ms_ok | cogo_sleep_ms 时序下界 |
| cls_roundtrip_in_coroutine | 协程本地存储 set/get 往返；跨 jump 状态不得放 TLS |
| task_name_setter | 任务命名 setter |
| task_count_tracks_running | 运行计数与任务生命周期同步 |
| spawn_thread_completes | spawn 到 OS 线程的任务完整跑完并 join |
| strerror_never_null | 错误码→字符串永不返回 NULL |
| scheduler_custom_lifecycle | 自定义 scheduler 创建/启动/关闭全周期 |
| go_with_routes_to_given_scheduler | go 指定 scheduler 的路由 |
| shutdown_is_terminal | shutdown 后 go 拒绝新任务（终态不可逆） |
| task_stats_done_counts_coroutines | stats().done 必须计协程路径完成（issue 5e24ff2 #1；pthread 路径一直计，tramp 漏计已修） |

### unit_chan（18 case）—— chan / spsc
| case | 锁定的契约 |
|---|---|
| chan_properties | 容量/elem_size/name 只读属性回读 |
| chan_buffered_try_roundtrip | 缓冲 try push/pop 往返与满/空返回值 |
| chan_producer_closes_then_pop_eof | close 后 pop 得 ECLOSED（**close 立即作废缓冲，≠Go drain**） |
| chan_push_after_close_fails | close 后 push 拒绝 |
| chan_consumer_in_coroutine | 消费协程经 ctx 拿 chan 句柄（不许依赖全局） |
| chan_create_rejects_bad_args | elem 0 / >MAX_ELEM / SHARE 无 destroy_fn → NULL |
| chan_rendezvous_both_directions | cap=0  rendezvous：pusher park、主线程 pop 交付、反向同 |
| chan_multi_waiter_fifo | 多 popper 排队按 FIFO 交付 |
| chan_close_wakes_many_waiters | close 唤醒全部 waiter（12 个，覆盖 waiter 队列扩容） |
| chan_os_popper_handoff_and_close | OS 线程消费：跨线程交付 + close 收尾 |
| spsc_ring_roundtrip | spsc 环形缓冲写读往返 |
| spsc_notify_wakes_blocked_reader | **notify 允许 spurious wake：读者醒后须复查条件** |
| chan_deadline_push_timeout | push_for 满通道按钟超时 → ETIMEDOUT（m14d deadline 实装；恢复分类 granted>canceled>close>deadline） |
| chan_deadline_pop_timeout | pop_for 空通道按钟超时 |
| chan_deadline_push_granted | 数据交付压过 deadline：窗口内交付则 push OK |
| chan_deadline_pop_granted | pop 侧同款：交付压过 deadline |
| chan_deadline_push_cancel | cancel 压过 deadline：task_cancel 唤醒 park 中的 push_for |
| chan_deadline_push_close | close 压过 deadline：park 的 push_for 醒成 ECLOSED 且保留元素 |

### unit_sync（14 case）—— mutex / cond / waitgroup / once / rwmutex
| case | 锁定的契约 |
|---|---|
| mutex_lock_unlock_try | lock/unlock/try 语义与 EBUSY |
| mutex_exclusion_across_coroutines | 互斥跨协程成立 |
| cond_notify_all_wakes_waiters | notify_all 全量唤醒 |
| cond_wait_for_times_out | timed wait 超时返 EUNSUPPORTED/stub 契约 |
| wg_go_waits_for_all | waitgroup：go 内部自动 add，**禁止手动 done** |
| once_runs_exactly_once | once 恰好一次 |
| rwmutex_rlock_wlock | 读写锁读共享/写互斥 |
| sync_null_args_reject | NULL 入参返 EINVAL；**sync 对象必须零初始化**（栈对象 memset） |
| sync_mutex_os_thread_contention | OS 线程与协程争用同一 mutex，双方都能拿到 |
| sync_cond_notify_one_fifo_tail | notify_one ×3 按 FIFO 唤醒，tail 指针重算正确 |
| wg_wait_ms_times_out | waitgroup wait_ms 按钟超时返 ETIMEDOUT（OS 线程定时等待走 cogo_os_deadline_after_ms） |
| wg_wait_ms_wakes_on_done | wait_ms 挂起中被 done 提前唤醒 |
| wg_late_done_outlives_blob | blob wg 所在栈帧死亡后任务 release 不碰死帧（late-done 语义） |
| blob_garbage_init_rebuilds | blob 初值垃圾（未 memset）→ SLOT_MAGIC 惰性重建不 SEGV（issues/blob-init-zero-contract） |

### unit_timer（8 case）—— timer heap / deadline / pacer
| case | 锁定的契约 |
|---|---|
| timer_after_fires_once | after 恰好触发一次；**回调需 scheduler 在跑**（case 用 t_ensure_started） |
| timer_cancel_drops_pending | cancel 后不再触发 |
| timer_reschedule_pushes_due | 重排后按新 deadline 触发；**due_us 只读** |
| deadline_lifecycle | 宽窗（5s）生命周期：未到期 reset=OK 移目标；cancel 后 expired=1；**对已失效 deadline reset=ETIMEDOUT（不许复活）** |
| pacer_intervals | due_us 纯只读查询（到期后也不自己滚动）；**滚动必须显式 `cogo_pacer_advance`**；set_interval 不回写 due |
| timer_null_args_rejected | NULL 入参拒绝路径 |
| timer_heap_random_order_fires_sorted | 40 个随机延迟（LCG seed 4242）按 deadline 序触发（压 heap sift-down） |
| timer_cancel_half_of_many | 40 个 cancel 一半，剩余仍按时触发 |

### unit_netio（11 case，MSVC 10）—— netio fd / fd_wait / install
| case | 锁定的契约 |
|---|---|
| netio_fd_state_helpers | fd 状态 helper 往返（Windows: closesocket；POSIX: close） |
| netio_register_unregister_roundtrip | register/unregister/on_close 纪律（幂等） |
| netio_fd_wait_readable_wakes | 协程 park 在 fd_wait，主线程写唤醒（epoll/WSAPoll 双平台） |
| netio_fd_wait_deadline_times_out | 无数据 + deadline → COGO_ETIMEDOUT（deadline 折算分支） |
| netio_fd_wait_cancel_wakes_waiter | cancel 唤醒 park 中的 waiter → COGO_ECANCELED（挂起于 wait 的取消语义） |
| netio_fd_wait_busy_rejects_second | 同 fd 第二个 waiter → COGO_EBUSY（一 fd 一 waiter，故意为之） |
| netio_fd_wait_writable_and_for | fd_wait_writable / fd_wait_for 包装路径 |
| netio_fd_wait_einval_and_stubs | 坏 fd → EINVAL；set_connect_timeout = v0.1 EUNSUPPORTED stub |
| netio_fd_wait_sees_hup | 对端 close → READ\|HUP 事件映射（POSIX-only；Windows 走 loopback TCP 路径） |
| netio_read_write_full | read_full/write_full 语义 |
| netio_install_none_and_describe | **install(NONE) 平台分叉**：POSIX 不置 installed=0；Windows IOCP 置 1（netio_win.c:1063） |

### integ（tests/integ/integ_core.c，8 case）—— 端到端：pipeline / fan_in / echo / soak / spsc / cond / hook / proxy

```bash
# 构建运行（ASan+UBSan；ASAN_OPTIONS=detect_leaks=0）
clang -std=c11 -O1 -g -fsanitize=address,undefined -Iinclude -Isrc -Isrc/cogo \
  -Itests/testlib -o /tmp/u_integ tests/integ/integ_core.c tests/testlib/test_main.c \
  src/cogo/{context,scheduler,sync,chan,spsc,timer,netio}.c \
  src/cogo/asm/{make,jump}_x86_64_sysv_elf_gas.S -lpthread -ldl
ASAN_OPTIONS=detect_leaks=0 timeout 120 /tmp/u_integ   # 全量 4 case
ASAN_OPTIONS=detect_leaks=0 timeout 120 /tmp/u_integ --filter echo   # 单 case
```

| case | 锁定的路径 |
|---|---|
| integ_pipeline_stages | chan 流水线多级衔接 + wg 收尾 |
| integ_fan_in_fan_out | 多生产者→chan→多消费者 fan 拓扑 |
| integ_echo_loopback | netio TCP loopback：server accept + 4 client × 50 轮逐字节回显（fd_wait 读写路径） |
| integ_mixed_soak | 混合负载 soak：chan + timer + cancel 三方记账（done+canceled+never_ran=SOAK_N） |
| integ_spsc_os_bridge | main OS 线程 try_write 生产 500 项 → 协程 cogo_spsc_read park 消费（满则 notify+sleep 重试，和校验） |
| integ_cond_mutex_bounded | 2 生产者/2 消费者、容量 8、400 项 cond+mutex 有界队列（wait/notify 全在锁内，sum=1..400） |
| integ_hook_echo（POSIX-only） | HOOK_AUTO 后纯阻塞风格 read/write/accept/connect/poll/close 回显 4 client × 30 轮（hook 三条件 dispatch 自动 park） |
| integ_proxy_pipeline | sched+chan+netio+timer 协同：4 client ping-pong × 25 轮 → req chan(容量 8 背压) → 2 worker(XOR-0x5A, sleep 50us) → per-conn resp chan → 写回；fd 只归 conn 协程等待（单 waiter/fd 契约） |

另 `stress_writable.c`（独立二进制）：stale-fire 修复的正名压测——修复前 100%
复现 connwrote<conngot 字节丢失，修复后 8/8 绿。

**echo 停顿排查定谳（2026-12-10）**：此前数日观察到的「echo 间歇 5s+ 调度停顿」
实为**测试等待逻辑 bug**——`i_wait_flag` 在 flag≠0 时立即返回，而
`g_echo_clients_done` 是逐 client 递增的计数器；4 个 client 完成时刻错开超过
1ms 轮询周期时秒败（0.3s，FAIL :438 T_CHECK(0) + :441 REQUIRE_EQ，伪装成停顿）。
零扰动采样（/proc wchan 10ms）证实失败窗口内全线程空闲、无 worker 活动，
排除调度停顿。修复：echo case 改为直接轮询 `done == ECHO_CLIENTS`（5s 上限）。
修后 50/50 连绿（原同构建 50% 失败率）；插桩构建 152 连绿系仪器把 client 完成
时刻重新聚拢到同一 tick 的 Heisenbug 效应。

### x64 MSVC 盒上回归（2026-12-10，d6b0e91 源同步后）

| 套件 | 结果 |
|---|---|
| unit_sched / sync / chan / timer / netio / trace | 19/94、10/111、12/142、8/274、10/79、(见 --trace) 合计 **59/700 绿** |
| integ_core | pipeline / fan_in / **echo(IOCP)** 绿；**mixed_soak 双 FAIL（确定性，3/3）**：canceled==0 + g_soak_bad==1 |
| stress_writable（IOCP，win shim 后）| **1/23 绿**（i_socketpair=loopback TCP 对 + i_wsa_init；POSIX 侧 3 连绿不变）|

**mixed_soak（已定谳，2026-12-10 闭环）**：无平台分叉。真因=chan 四个
deadline API（push/pop_until/for）在 v0.1 全是 `return COGO_EUNSUPPORTED`
桩——**两平台同败**（Linux 全输出 grep FAIL 复核同签名 :570/:574；此前
「Linux 50/50 绿」是 T_CHECK 败不计 failed + tail 截窗的假象）。修复=
协程路径 deadline 实装（`cogo_timer_arm_wake` + park 顶循环墙钟复查 +
granted>closed>canceled>deadline 恢复分类；OS 线程路径保持 EUNSUPPORTED
并锁进 sync.h 契约注释）。Linux mixed_soak 3 连绿（4/0/162）；盒上 IOCP
复测见 m14d 段。

**fclose 钩子地雷（2026-12-10 定谳，产品级）**：netio.c 的同名 `fclose` 包装器
裸调 weak 别名 `__new_fclose`，而该别名是 GLIBC_PRIVATE、在 glibc 2.43 从可执行
文件**解析为 nil**（探针实测 (nil)；其他钩子全部走 `orig_()` 空检查+raw 回退
模式，唯独 fclose 直调）。任何二进制内 fclose 调用（如 test_main 的 trace dump）
都会跳 0 → PC=0 SEGV。修法：包装器改为 `COGO_HOOK_FCLOSE`（config.h，默认 0）
编译期门控；默认下槽位留 NULL、调用直达真 libc，与 bionic/musl 行为对齐；
已注册 fd 的回收由 close() 钩子与 waiter stale-fire 守卫兜底。验证：
asan 60/705 不变、trace 6 套件 **64/753**（unit_trace 首次入册 4/48）、TSan 60/705。

**unit_trace 入册**：`scripts/test_unit.sh --trace` = 六套件 `-DCOGO_TEST_TRACE=1`
白盒探针构建；unit_trace.c 加 `#if !COGO_TEST_TRACE #error` 门控（MSVC 下裸编
报 C2065 TP_CHAN_CLOSE_DRAIN，现为明确契约报错）。

## 锁死的设计契约（改动时先看这里）

1. **chan close 立即作废缓冲**（chan.c:300）——≠ Go 的 drain；测试 `chan_producer_closes_then_pop_eof`。
2. **wakeup token one-shot**（旧 epoch 返 0）——测试 `wakeup_stale_token_returns_zero`；**suspend 前必须发布数据到共享内存**。
3. **install(NONE) 平台分叉**——POSIX 只记录模式不置标志；Windows IOCP 无预载机制置 1。测试断言按 `#if !defined(_WIN32)` 分叉。
4. **timer 回调需要 scheduler 在跑**——testlib case 用 `t_ensure_started()`（COGO_OK||COGO_EBADSTATE 均视为已启动）。
5. **spsc notify 容忍 spurious wake**——读者醒后复查条件。
6. **wg 由 go 自动 add，禁手动 done**。
7. **sync 对象必须零初始化**（blob 兼惰性 impl 指针，垃圾被当指针解引用）——`sync_null_args_reject` 演示栈对象 memset。
8. **跨 jump 协程状态禁放 TLS**；Windows 走 fcontext ms_pe asm（Win32 Fiber 已删）。
9. **netio.c 禁 RTLD_NEXT**（静态链接炸）；libc hook 由 `COGO_ENABLE_LIBC_HOOK` 编译期门控（默认 =NETIO）。
10. **i_wait_flag 只接受「一次置位」的 flag，禁传逐项递增计数器**——它在 flag≠0 时立即返回；echo case 曾因传 done 计数器、client 错峰完成 >1ms 而秒败（伪装成调度停顿，见上方定谳段）。等待 N 项全部完成须直接轮询计数器到目标值。

## 覆盖度量（llvm-cov，改库后可重跑对比）

```bash
# 已验证配方（工作目录 /tmp/cov；模块插桩 + context.c/test_main.c 不插桩混链）
CG="-std=c11 -O0 -g -DCOGO_ENABLE_LIBC_HOOK=0 -Iinclude -Isrc -Isrc/cogo -Itests/testlib"
PI="-fprofile-instr-generate -fcoverage-mapping"
# 模块：clang $CG $PI -c -o i_<m>.o src/cogo/<m>.c        （scheduler sync chan spsc timer netio）
# 特例：clang $CG    -c -o n_ctx.o src/cogo/context.c      （不插桩）
#       clang $CG    -c -o n_main.o tests/testlib/test_main.c
#       clang $CG $PI -c -o i_unit_<t>.o tests/unit/unit_<t>.c
# 链接 + src/cogo/asm/{make,jump}_x86_64_sysv_elf_gas.S -lpthread -ldl
# 跑：LLVM_PROFILE_FILE=u_<t>.profraw ./u_<t>
# 合并：/usr/lib/llvm-21/bin/llvm-profdata merge -o all.profdata u_*.profraw
# 报告：/usr/lib/llvm-21/bin/llvm-cov report u_sched -instr-profile=all.profdata src/cogo/<f>.c
```

基线（2026-12-10，白盒补测后）：总行 50.65%、分支 37.95%；
chan 67.81%、timer 62.05%、spsc 67.54%、sync 59.68%、sched 67.32%、netio 27.41%。
剩余未覆盖大头 = libc hook 路径（插桩构建 LIBC_HOOK=0，已知低估）与 reactor
启动失败清理分支（需 mock epoll_create1，不可注入，暂跳过）。

## 构建配方

本地（clang，ASan+UBSan）：
```bash
clang -std=c11 -O1 -g -Wall -Wextra -fsanitize=address,undefined \
  -Iinclude -Isrc -Isrc/cogo -Itests/testlib \
  -o /tmp/u_<t> tests/unit/unit_<t>.c tests/testlib/test_main.c \
  src/cogo/{context,scheduler,sync,chan,spsc,timer,netio}.c \
  src/cogo/asm/{make,jump}_x86_64_sysv_elf_gas.S -lpthread -ldl
ASAN_OPTIONS=detect_leaks=0 /tmp/u_<t>
```
（TSan：把 `-fsanitize=address,undefined` 换成 `-fsanitize=thread`，去掉 ASAN_OPTIONS。）

x64 盒（MSVC）：`scripts/msvc_x64.bat unit_<t>` —— 白盒 netio 套件自动走
`netio_win.c + ws2_32.lib`；unit TU 单行 `if exist` 分支（LF bat 禁括号 if 块）。
x64 盒（MinGW-w64）：`scripts\mingw_x64.bat unit_<t>`（gcc 8.1，自带 `-D_WIN32_WINNT=0x0601`
开 WSAPoll 声明；unit_sync/unit_boundary 也带 netio_win.c + ws2_32）；
盒上全矩阵：`scripts\run_matrix_win.ps1 -Compiler msvc|mingw|zig`，结果落 `matrix_<c>.txt`。

## m14d（2026-12-10）：deadline 实装 + testlib 补洞 + 潜伏败清理

**testlib 补洞（两次咬人的教训落锁）**：此前 `T_CHECK` 失败只进
`failed_checks`，而 `failed=`/exit code 只看 `failed_cases` → 带 FAIL 的套件
照样报 `failed=0` 退出 0；叠加「只看 RESULT 行/tail 截窗」输出纪律缺口，
两次掩盖真实失败（mixed_soak :570/:574、chan :218 destroy）。修复=case 起
快照 `failed_at_case_start`，case_end 聚合 `-> CHECKS FAILED`（真 abort 仍
`-> ABORTED`），exit=failed_cases?1:0 不变。

**chan :218（两平台自 m14 起潜伏红）**：`chan_consumer_in_coroutine` 不
close 就 destroy；destroy 对 OPEN 通道返 EBADSTATE 是有意契约（waiter 可能
parked，微复现实证 `destroy_open=11`）。修测试：case 尾补 close，不修库。

**testlib 收紧后暴露的 4 处潜伏败（原版 5e24ff2 同败，非本批回归）**：

1. `deadline_lifecycle`（:108/:113/:114）：测试把「对已失效 deadline
   reset」期望成 OK——库契约是 expired 时 reset 返 ETIMEDOUT 且不更新
   at_us（不许复活）。另 :108 在紧邻语句间要求 <50µs，ASan 下确定性拉爆。
   改：宽窗 5s + reset-before-expiry=OK + cancel→expired=1 + reset-after=
   ETIMEDOUT（把契约钉进测试）。
2. `pacer_intervals`（:132）：测试期望「到期后查询自己滚动」——契约是
   `cogo_pacer_due_us` 纯只读，滚动必须显式 `cogo_pacer_advance`。改：
   d3==d1（只读）→ advance → d4>d1（提交）。
3. `netio_fd_wait_*`（:148）：`cogo_fd_get_recv_timeout` 不往返（内部把
   0 折叠成 NO_DEADLINE 返回）。**库修**：getter 直读存储值（0 留 0），
   内部 `fd_timeout_get` 折叠保留给 wait 路径；netio.h 锁「getter 逐字
   往返」契约。
4. `netio_fd_wait_readable_wakes`（:197）/`busy_rejects_second`（:197/
   :289/:294）：前者把时长 1500ms 当绝对 deadline 传（→立刻 ETIMEDOUT）；
   后者在 OS 线程路径断言 EBUSY——「one waiter per fd」契约只在协程/
   reactor 路径强制（fd_wait_os 是纯 poll 不占 slot），且 task 存的是
   结果码不是字节数（期望 2 恒败）。改：绝对 deadline + 第二协程探针 +
   期望 COGO_OK；契约边界（协程路径强制）写进注释。

**新基线（本机 clang，2026-12-10）**：unit asan 66/781、tsan 66/781、
trace 70/829（全绿，全输出 grep FAIL 复核）；integ mixed_soak 3×4/0/162 绿。
判定纪律：任何回归结论必须全输出 `grep FAIL`，禁止只看 RESULT/tail。

**盒上终态（m14d 收口，x64 MSVC /O2）**：unit_chan 18/0/213、unit_timer
8/0/277、unit_netio 10/0/81；**integ 4/0/162 三连绿（161/162 抖动 = SOAK_N
环境差异）——mixed_soak 在 IOCP 上复测通过，「Windows 分叉」票据关闭**。

**Windows 侧修复（盒上 unit_netio 10/3/81 → 10/0/81）**：

1. `netio_win.c fd_wait_os`：COGO_EV_* 数值 = **Linux** poll 位（netio.h
   契约注释），而 Winsock 复用 0x0001=POLLERR、0x0004=POLLNVAL——把 cogo 位
   直接喂 WSAPoll → 输入事件非法 → WSAEINVAL → OS 线程路径每个 event 等待
   必返 COGO_ERROR（:232 deadline_times_out a=1、:326/:329 writable_and_for
   同签名）。修：`ev_to_poll`（READ→POLLRDNORM、WRITE→POLLWRNORM）+
   `ev_from_poll`（HUP 归入 READ-EOF、ERR/NVAL→ERROR）双向映射，与 POSIX
   netio.c 的 `ev_to_epoll` 对称。getter 同款折叠一并修（round-trip 契约
   镜像 netio.c）。
2. testlib `T_CHECK_EQ/T_CHECK_NE` 带值打印（失败行附 `(a=..., b=...)`）。

**testlib 宏多次求值地雷（m14d 最重教训，Windows 堆损坏 0xC0000374）**：
sync7 给 T_CHECK_EQ 加值打印时把宏参数求值从 1 次变成 3 次（比较 + a 值 +
b 值）——`T_CHECK_EQ(cogo_chan_destroy(ch), COGO_OK)` 这类**带副作用参数**
变成 destroy 调 3 次：第 2 次 lock 已 free 的 chan = UAF，MSVC 下 double-
free → STATUS_HEAP_CORRUPTION，integ_pipeline_stages 无输出死透（缓冲丢失
+静默退出码 116），4+ 连挂且**盒上不是 git 仓库、`git stash` 静默失败**
（fatal 被过滤）导致第一轮「原版也死」假象。定谳链：真原版 tar（git
archive 5e24ff2）盒上绿 → 旧 chan+新 timer/internal 绿 → 逐文件恢复后
**本地 valgrind 抓到**（destroy :324 lock 读已 free 块；asan 没抓到是因为
/tmp/u_integ 是 sync7 前的陈旧二进制）。修：宏改 do-while 单次求值（与
T_REQUIRE_EQ 同款）。**两条纪律落锁**：①测试宏参数必须单次求值，凡
T_CHECK_EQ/NE 里放函数调用先问副作用；②「asan 绿」必须确认二进制是当前
源码编的（陈旧二进制会把真 UAF 洗白），工作树批量变更后全链路重编再下
回归结论。

## m15（2026-12-16）：per-worker mcache 定版后的全用例×平台矩阵

| 套件 | x86 clang | Firefly arm64 | Win x64 MSVC | 0.12 win-arm64 (zig) | android 门 |
|---|---|---|---|---|---|
| unit ×5（W 系后 95 case） | **95/1542 绿** | **95/1542 绿** | sync 档待盒补跑（盒锁定） | 待盒补跑（盒锁定） | n/a（仅冒烟编译门） |
| unit_trace（--trace 六套件） | **75/868 绿** | — | — | — | — |
| smoke context/sched/sync/chan/spsc/timer | 6/6 绿 | 6/6 绿 | 6/6 绿 | 6/6 绿 | 编译门 7/7+7/7 |
| smoke_netio | **断言已对齐契约待复跑** | 同左 | 同左 | 同左 | 门过 |
| stress_sync（5 场景×10 reps） | 绿+TSan 绿 | 绿 | **绿**（看门狗移植后） | 未入 zig 档（build.sh 只编冒烟） | n/a |
| stress_cancel（200 iters） | 绿×3（去竞态后） | 绿 | 待盒补跑 | n/a | n/a |
| abi_check / check_headers / asm-check | PASS / PASS / 24 对 ALL OK | — | — | — | — |
| integ_core ×4 / stress_writable / bench | 本轮未复测（m14d 全绿基线） | — | — | — | — |

## m16（2026-12-16）：白盒 W 系首轮落地（24 用例 ×5 文件，x86+arm64 双绿）

用例落位（块注释统一「白盒补充用例（WHITEBOX.md W-xx/yy）」）：
sched +5（W-05/06/08/09/29）、sync +7（W-10..15）、chan +6（W-18..21）、
timer +4（W-22/23）、netio +2（W-25）。
发现并修复：`cogo_mutex_lock_for/until` EUNSUPPORTED 陈旧桩（实装 timer 接线）、
`suspend_until/for` out token 挂起期间未发布（提前到 suspend 前）、
`cogo_wakeup_now/cogo_self_token` 头文件漏声明（补 cogo.h）——三案见 issues/
2026-12-16-*.md。首轮 9 failed + chan 段错误的其余项全部定性为用例自身设计问题
（OS 阻塞 push 卡单 worker、漏 close、漏非阻塞、漏 notify、spsc 容量 pow2 取整、
wb 案排序撞 shutdown_is_terminal），已随修。

### 本轮用例侧修复与发现

1. **stress_cancel 时间竞态（修）**：RUN_LOOPS=500 万空转在快机 <10ms 跑完，10ms 后
   cancel 必得 ENOENT+exit=2（快机上用例恒空转假绿/假红随负载漂移）。改无界循环
   +1e9 安全阀后 x86 三连绿、板绿。
2. **unit_sync/unit_chan CreateThread 原型（修）**：`void*(void*)` 直喂 CreateThread，
   MSVC 纵容、zig/clang16+ 拒绝。改 `DWORD WINAPI`/`OS_THREAD_FN` 宏分叉。
3. **stress_cancel 缺 `_POSIX_C_SOURCE`（修）**：nanosleep 靠 -pthread 的 _REENTRANT
   间接暴露，裸 -std=c11 编不过——用例必须自带 feature 宏。
4. **smoke_netio :188 陈旧断言（已改待复跑）**：断言要求「清后 get==NO_DEADLINE」，
   与 netio.h:193「getter 逐字往返，0 stays 0」契约相反（m14d 已按头文件锁契约）。
   :706「fd reuse 不继承 timeout」为 POSIX 侧 hook-close 覆盖问题，**另案**。
5. **`cogo_scheduler_create` 无配对 destroy（API 缺口，另案）**：stop 只释放
   threads/worker_args，scheduler 本体（struct+qs[256] ≈ 61.5KB）不可回收——
   unit_sched 的 asan 泄漏即此。加 API 走 docs/API_DECISIONS.md 先行。
6. **unit_sync asan 112B = 设计内**：blob 测试故意让 wg 活过栈帧，无人可 destroy。
   asan 判读：unit_chan/netio/timer 零泄漏；sync 112B 设计内；sched 61.5KB=第 5 条。
7. **运维**：两台 Windows 盒（x64 隧道 / 0.12）连续快速连接会触发疑似账户锁定
   （同凭据数分钟内从可连变 Permission denied）——批量跑套件须串行+间隔。

## m17（2026-12-16）：检查策略分层（崩溃利用论）+ 边界套件 20 用例

方法学定案（README 设计立场 9 / API_DECISIONS §19）：崩溃是高优先级、修一个
少一个的 bug；防御检查吞错导致故障延迟爆发、现场远离根因。落地为三层：

1. **L1 数据面 `[RAW]`**：chan/spsc 全部每消息入口删 NULL 检查（chan 13 处、
   spsc 6 处 + 2 三目），坏指针当场崩=现场即根因；sync.h 段注写明。
   现有 95 用例零改动全绿——证明这些检查没有语义价值。
2. **L2 管理面**：create/destroy/close/init/start 保留检查。
3. **L3 语义返回**：EAGAIN/ECLOSED/EPERM/ETIMEDOUT/EBADSTATE、值域 EINVAL、
   stale-id no-op 是功能不是防御。

新增 tests/unit/unit_boundary.c（20 case / 98 checks）：`b_*` 断契约域值、
`c_*` fork 断「该崩就崩」（chan/spsc NULL、destroy double → 异常退出）。
x86 + 板（arm64）均 20/20。总量 6 套件 **115 cases / 1661 checks**。

本轮实锤契约：chan close 拒绝一切后续（含缓冲元素）；deadline cancel 非幂等
（二次 ENOENT）；once init 返回值透传、失败可重试；once **OS 线程自死锁原本
挂死**（runner_task=0 哨兵跳过检测）→ 修（once_is_self_run 按 tid 比对），
issues/2026-12-16-once-os-thread-self-deadlock-hang.md。
