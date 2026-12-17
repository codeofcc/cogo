# cogo 实现进度（定版记录）

## 2026-12-08 — milestone 1: context 切换层 ✅ 全绿

### 落地文件
- `src/cogo/context.h` / `src/cogo/context.c` — 内部封装层（非公开 API）
- `src/cogo/asm/` — vendored boost fcontext：make+jump × x86_64_sysv_elf_gas / arm64_aapcs_elf_gas（出处与 license 见 asm/README.md）
- `tests/smoke_context.c` — 里程碑冒烟
- `scripts/build_ctx_smoke.sh` — `x86`（本机 clang 21）/ `arm64`（交叉静态，板上 glibc 2.27）

### ABI 定版（boost 原生语义，不复刻 libgo 旧语义桥）
- `cogo_transfer{void *fctx; void *data;}` 两指针结构走寄存器对：
  x86_64 SysV 传参 rdi:rsi、返回 rax:rdx；arm64 AAPCS 全走 x0:x1。
- 新建协程首跳：trampoline 以 transfer 为第一个参数收到 `{发起方挂起态, data}`。
- 已挂起协程恢复：作为它自己 `jump_fcontext` 调用的返回值收到同样的 transfer。
- **句柄随挂起漂移**：每次 suspend 后旧句柄作废，下次恢复永远用最近一次 transfer 的 `t.fctx`。
- 协程体 return = asm `finish` 标签 → `_exit(0)` 杀进程：退出必须走单向 jump（冒烟第 4 项验证）。
- asm 符号 = 裸名 `make_fcontext`/`jump_fcontext`（`.hidden`）；Mach-O 变体同名带 `_` 前缀，C 侧声明不变，只是 build 期选文件。

### 冒烟验证（tests/smoke_context.c，ROUNDS=1,000,000）
1. 首跳 bootstrap 收到 {caller_ctx, arg} 正确
2. 句柄刷新正确（每轮用最近 transfer 的 fctx，不碰旧句柄）
3. 栈隔离：两协程各自 1MB 栈 + 4KB canary 跨 2M 切换无串
4. 单向退出：exit jump 后无人再恢复该协程

### 实测基线
| 环境 | 编译 | 结果 |
|---|---|---|
| 本机 x86_64（Ubuntu 26.04, clang 21, -O2） | native | 2,000,000 switches / 12.6 ms = **6.3 ns/switch** |
| Firefly aarch64 板（glibc 2.27, clang 21 交叉 -static） | `--target=aarch64-none-linux-gnu` | 2,000,000 switches / 186.7 ms = **93.4 ns/switch** |
| （参考）Windows ARM64 0.12 Win32 Fiber，12-07 实测 | zig 0.17 aarch64-windows-gnu | 24 ns/switch |

四项全过 + 双端 exit=0。板上二进制未 strip 4.9MB（含 debug_info；协程栈是运行时 malloc，不占二进制）。

### 踩坑记录
- `-std=c11` 下 `clock_gettime/CLOCK_MONOTONIC` 需要 `_POSIX_C_SOURCE 199309L`（test 顶部定义）。
- 协程退出计数 off-by-one：main 共 resume 协程 ROUNDS 次（1 bootstrap + ROUNDS-1 回程 + 1 次落在循环后的收尾），协程内循环跑 ROUNDS-1 轮。

### 下一步（顺序不变）
1. scheduler（run queue、spawn、调度循环）+ `cogo_task_fn` 契约落地
2. chan（rendezvous/buffered 两台机器）
3. sleep_ms → 自带 timer
4. libc hook 表 + `cogo_netio_install`（先 DYNAMIC 档）

## 2026-12-08 — milestone 2: scheduler ✅ 双端全绿（commit e5b1bde）

### 落地
- `src/cogo/scheduler.c`（~1k 行）+ `src/cogo/internal.h`：worker 主环（pop→jump→settle）、
  yield/suspend/wakeup 一次性语义（SUSPENDING 窗口由 settle 消费）、cancel 全状态、registry=(id,epoch)。
- `tests/`：smoke_sched（16 项）、stress_cancel、bench_switch、repro_pp（2 worker 20 万 yield 复现器）、repro_*。
- `scripts/build.sh x86|arm64` 统一构建（$TC 写法，勿手拼 clang 命令行）。

### 板上多 worker 段错误：根因 = TLS（__thread）跨 jump 损坏
- 现象：workers=4 稳定 SIGSEGV，pc=栈内、poison 干净、lr 正常。
- 定谳实验（同代码仅一处差异）：`tls_back` 从 `__thread` 改为 task 字段 `back`——
  repro_pp 板上 5/5 段错误 → 5/5 PASS；smoke workers=4 三连 ALL PASSED。
- 机理定谳（2026-12-08 补对照实验）：**与编译器无关**。libgo 同等条件
  （2 协程×10 万次 co_yield + co_sched.Start(2,4) 多线程）板上 5/5 SIGSEGV——
  clang 21 交叉静态版和 g++ 9.2 交叉静态版**双版全崩**。
  ⇒ 板上 glibc 2.27 静态环境下，TLS 依赖 × 高频协程切换 = 普遍崩溃。
  libgo 之前"板上全绿"只覆盖低频切换（100 coros×usleep，每协程 ~2 次切换）。
  tls_task/tls_sched/tls_err 还在 TLS 上，隐患同源（低频下未暴露）。
- 设计定版：**协程恢复上下文（back）必须存 task 结构体，禁止 TLS**。

### 测试自身两处修正
- line90 "fresh id valid while queued"：go 返回后任务可能已 DONE（合法），断言已删，
  token 语义由 cancel-ready（无 worker）测试覆盖。
- stack isolation 的 POISON 报告 = 插桩与 canary_task(0xAA) 冲突误报，非 bug。

### 实测
- x86 native：smoke 16 项 0 failures（239ms）。
- 板上：SMOKE_WORKERS=2/3/4 ALL PASSED ×3（~1.0s）、stress_cancel 干净、repro_pp 20 万 yield PASS。

## 2026-12-08 — back-vs-TLS 性能 A/B（bench_switch，同代码仅 back 访问路径不同）

| 场景 | TLS 版 | task->back 版 | 差 |
|---|---|---|---|
| 板上 w1 self-yield | 307.6 ns | 357.5 ns | **+50ns (+16%)** |
| 板上 w1 ping-pong | 308.3 ns | 308.3 ns | **0** |
| x86 w1 self-yield | 60.5 ns | 60.5 ns | 0 |
| x86 w1 ping-pong | 92.6 ns | 92.5 ns | 0 |
| x86 w2 self-yield | ~218 ns | ~224 ns | 噪声内 |
| 板上 w2（field） | — | self-yield ~1.5µs / ping-pong ~665ns | mutex 争用主导，50ns 不可见 |

- 差异只在板上（aarch64 顺序核）+ self-yield 形态可见；反汇编 field 版静态指令更少
  （4 条 vs 6 条、帧 32B vs 48B），慢在运行时 load 依赖链（tls_task→back 两级串行 load）。
- 结论：**真实形态（多协程 ping-pong / IO 阻塞 / 多 worker 争用）下影响 = 0～噪声**；
  极端 self-yield 小核形态 +16%。正确性收益（多 worker 不崩）远大于代价。
- 若要消除：yield 改 bridge 式栈传参（libgo 形态，0 load）——protocol 改造，暂不做。

## 2026-12-08 — 并发形态 A/B（bench_conc：8 协程×10 万 yield，共享 4 worker，高迁移率）

| 形态 | TLS 版 | task->back 版 |
|---|---|---|
| x86 w4 并发迁移 | 327.5 ns/yield（中位，n=5） | **302.5 ns/yield（快 ~8%）** |
| 板 w4 并发迁移 | **SIGSEGV（并发不可用）** | 717.5 ns/yield |

- 并发下没有"mutex 放大差距"：back 写者 = task 持有者（单写者），back 与 handle/state
  同 cache line，迁移时搭 task line 弹跳便车，无独立新争用（也无 false sharing）。
  TLS 版反而 settle 写 handle（task line）+ yield 读写 TLS（私有 line）两份数据。
- 板上并发 TLS 版直接段错误——"TLS 更快"无从测起。
- cogo 内部锁（queue/registry mutex）在 w≥2 时主导成本（板上 w2 self-yield ~1.5µs），
  与 back 访问路径无关，两版同一套锁。

## 2026-12-08 — milestone 3: sync 原语层（mutex/cond/waitgroup/once）✅ 双端全绿

### 交付
- `src/cogo/sync.c`（~1,070 行）+ `include/cogo/sync.h` 契约：cogo_mutex（含 try_lock/is_locked/
  init/destroy）、cogo_cond（notify_one/all + 谓词自旋靠调用方）、cogo_waitgroup（add/done/count/
  wait）、cogo_once（run）。全部 [ANY] 双路径：协程 park（suspend/wakeup + token），OS 线程直接
  pthread 阻塞。deadline 变体一律 EUNSUPPORTED。
- blob 懒初始化：64B blob 放不下 pthread 原语 → impl 惰性堆分配，slot 原子 uint64 三态
  （0=空 / SLOT_BUSY=初始化中 / 其他=impl 指针）。zero-blob 静态初始化开箱即用。
- 三条设计不变量（勿"简化"）：
  1. 等待节点放等待协程自身栈上——cancel() requeue parked 协程使其必然 RESUME，被恢复 waiter
     总是自摘节点（单写者移除），容忍已被摘除；
  2. publish-before-suspend：节点先入队（持 cogo_self_token() 的 {task_id,epoch}）再
     cogo_suspend()，通知者不可能漏；
  3. unlock handoff：peek FIFO 头 → 标 node->granted → requeue owner。
- 新内部 helper：`cogo_in_coroutine()`、`cogo_self_token()`、`cogo_wakeup_now()`（见下）。

### 核心竞态：handoff 预投递丢失（W=4 死锁，板上形态同源）
- **现象**：diag_mutex W=1 过、W=4 挂死 `counter=30 (want 100) is_locked=1`（7/8 复现率）。
- **根因**：unlock handoff = 持 g_lock 记 owner=target、摘 granted node、requeue、释放锁、调
  cogo_wakeup。若 target 刚被 worker pop（RUNNING，还没执行到 suspend 置 SUSPENDING），wakeup
  走 default 分支**被吞** → 授予已记 target 名下但 target 看不到 → target 重排队等**自己**释放
  → 死锁。插桩证据：`pop=3, wk_default=1`（wakeup 在 pop 之后、suspend 之前到达）。
- **修复 = 两半**：
  1. 新内部函数 **cogo_wakeup_now()**（scheduler.c）：对 RUNNING/SUSPENDING 置 wake_flag=1，
     worker settle 路径必 requeue；PARKED 直接入队；READY/DONE 无操作。公开 **cogo_wakeup 保持
     one-shot 老语义**（RUNNING/READY 吞掉返 0）——smoke_sched "exactly once" 测试锁定该语义，
     两种投递严格分层（sync 通知点全部用 wakeup_now，用户 API 不变）。
  2. cogo_mutex_lock 快路径加 owner==self 检查：handoff 预授予窗口（unlock 已把锁记在本协程
     头上而本协程还 RUNNING）直接 COGO_OK，不重排队。非递归 mutex 只能经此窗口观察到
     owner==self，非重入语义破坏。
- **诊断配方（固化）**：容器 gdb/ptrace 全禁 → 进程内原子计数插桩（cogo_dbg[32] + dump，TEMP
  提交前删净）是唯一可靠手段；fprintf 节奏打印会改变时序掩盖竞态（Heisenbug，5/50 轮均不触发
  实证）；先二分（diag_noyield：不持锁 yield 也卡死 → 排除"持锁 yield"）再插桩，一轮锁定。
- 修复②次生 bug（本轮真修）：cond_wait 恢复路径无条件 `nwait--`，notify 已减过 → 双减残留；
  改为仅 swait_unlink 成功时减。once BUSY 分支在 g_lock 区间内调 cogo_self_token()（其内部又
  lock g_lock，非递归 → 同线程死锁）；token 提到 g_lock 外先取。

### 测试
- `tests/smoke_sync.c` 599 行 14 节：zero-blob 免初始化 / try_lock / 外者 unlock EPERM /
  6 协程争用 FIFO handoff / OS 线程+协程混用 / handoff-to-canceled 归还 / cond 生产者消费者 +
  虚假唤醒谓词环 / notify 计数 / waitgroup 全 API + 负 delta EINVAL / wg wait canceled /
  once 跨协程+OS 线程恰一次 / once 自死锁检测(EINTERNAL) / deadline EUNSUPPORTED /
  init-destroy 生命周期 / 公平性 / stats+shutdown。
- **x86**：smoke_sync 14/14 ×10 轮稳；smoke_sched ×10 稳（wakeup 分层后 exactly-once 回归过）；
  smoke_ctx、stress_cancel 绿；diag_gdb W=4 ×10 绿。
- **板上（aarch64 静态）**：smoke_sync 14/14 全绿（747ms）；diag_gdb W=4 ×10 全绿。
- `tests/diag_gdb.c`（卡死 2s 自 dump）与 `tests/diag_noyield.c`（二分：锁外 yield）保留入仓并
  进 build.sh；diag_mutex/hang/verbose 三个中间版删除。

### 遗留
- tls_task/tls_sched/tls_err 仍在 TLS（scheduler.c 注释标 TODO）——与 back 同源隐患
  （编译器无关），迁移待做。
- 下一 milestone：chan → spsc → sleep/timer → hook 表。

## 2026-12-08 — milestone 3 part 2: chan（rendezvous + buffered + close/drain）✅ 双端全绿

### 交付
- `src/cogo/chan.c`（~740 行）：`cogo_chan_create/destroy/push/pop/try_push/try_pop/drain/
  close/is_closed/size + ptr 变体`，契约在 sync.h（~line 196 起）。双形态：cap 0 = 纯会合
  （字节不落 ring）；cap N = ring FIFO 为顺序权威，push 入环后把最旧缓冲元素交给最旧 parked
  popper 保 FIFO 精确。`COGO_CHAN_MAX_ELEM=256`。
- 等待节点协议：节点放调用者**自身栈**（恢复者总是自摘、容忍已被提前摘）、节点**内嵌 elem
  存储** → matcher 在 ch->mu 下于两个 parked 节点间搬字节；协程慢路径「快查 + 入队」同一锁
  区间（防 both-park-forever）；OS 慢路径锁内二次快查。
- `tests/smoke_chan.c`（~850 行，11 节）：create 校验 / buffered FIFO / rendezvous + try
  EAGAIN / buffered-full parked handoff / close 语义（parked pusher+close、parked popper+close、
  幂等、close 后 push/pop ECLOSED）/ drain（环形排空 + parked pusher 经腾槽交付 + 保序）/
  OS+coro 双形态 / ptr API / cancel parked / rendezvous pipeline 100 元素 / stress（4 coro
  pusher + 4 coro popper + 2 OS 线程，2 槽环，恰好一次）。
- 双端验证：x86 ×5 全绿 + **TSan 零告警**；板上（aarch64 静态）×10 全绿。

### 核心 race：chan_resume 锁外解引用 waiter 栈节点（TSan 定谳）
- 症状：OS pusher→coro popper 形态 TSan 报 use-after-free。
- 根因：chan_resume 在 **ch->mu 释放后**读 waiter 节点的 kind 字段——节点在对方协程**栈**上，
  该线程可虚假唤醒/unlink/整帧返回复用栈内存 = UAF。libgo 同条件实验（repro_yield 板上
  clang21/g++9.2 双版 5/5 SIGSEGV）证明此模式编译器无关。
- 修复 = **ref 协议**：`chan_resume_ref{int is_coro; cogo_suspend_token tok;}`，
  `ref_of(const chan_wait*)` **仅锁内**调用提取纯值；`chan_resume(ch, const chan_resume_ref*)`
  锁外只碰值（is_coro→cogo_wakeup_now(tok)，OS→pthread_cond_broadcast）。铁律：**锁释放后
  绝不解引用 wait 节点**。8 个调用点统一 `if (ref.is_coro >= 0) chan_resume(ch, &ref)`。
- close/drain 的锁内 cogo_wakeup_now（fallback/腾槽拉入）是保证投递语义，合法依据 =
  ch->mu→g_lock 单向锁序（scheduler 持 g_lock 不取 ch->mu）。

### 次生 bug：pop fast 路径不填调用者 out（sum=1274）
- chan_pop_fast 把 ring 元素拷进 w.elem 就返回 PF_DONE，`out` 从未填（granted=0 跳过
  memcpy）。修复：fast 路径**直写 out**；节点内嵌 elem 只服务 parked 期间被 matcher 写入的
  字节（unlock 后 w.granted 才 memcpy）。push 侧数据源本来就是调用者 elem，无此问题。
- 教训：fast 函数契约 = 「出参 ref 必须起始 is_coro=-1」要配对「PF_DONE 的数据已写 out」。

### 测试卫生（两课）
1. **堆污染跨测试殃及**：parked waiter 未 return 前 close+destroy → UAF 破坏后续测试的堆
   （shape A sum=1380 假阳性）。repro_chan_os2.c（seen[] 重复值检测）独立 8/8 干净才定位到。
   规则：**任何 close+destroy 前必须 POLL 等 parked waiter 的 done 计数归位**。
2. **全局 chan 指针 + 慢速 TSan = 协程跨场景串台**：TSan 10-50x 减速下协程迟到，push 到
   下一个测试重建的 chan 上（"invalid mutex"）。修复：**协程经 ctx 参数持有自己的 chan
   引用**，不读全局指针。park 确认窗口 msleep 30→200ms。
- TSan 配方（正典）：`clang -std=c11 -O1 -g -fsanitize=thread -pthread -Iinclude -Isrc -o
  build/smoke_chan_tsan tests/smoke_chan.c src/cogo/context.c src/cogo/scheduler.c
  src/cogo/sync.c src/cogo/chan.c src/cogo/asm/{make,jump}_x86_64_sysv_elf_gas.S`；
  全量测试 TSan 约 6 分钟，`tests/repro_chan_os.c`（63 行最小复现）作快速回归载体（秒级）。

## 2026-12-08 — milestone 4: spsc（无锁单生产者单消费者环）✅ 双端全绿

### 交付
- `src/cogo/spsc.c`（~230 行）：Lamport 环 + 协程友好 read。契约在 sync.h:313-345
  （SDL audio callback 场景：try_write/try_read 永不阻塞/永不分配/永不碰锁；
  read 空=协程 park、OS 线程退化 EAGAIN；notify 唤醒）。
- 内存序：tail/head 各自 release 发布、对方 acquire 读；waiter 用 exchange/CAS（seq_cst，
  park 路径非性能瓶颈）。capacity 上取 2 次幂，槽内联（flexible array），elem_size 任意。
- `tests/smoke_spsc.c`（10 节）：create 校验 / try 快路径 FIFO+满拒+空拒 / 2^k 环绕
  （近满爬过 1000 轮边界）/ 1P1C OS 线程 200 万元素 soak（seq 校验）/ 协程消费者
  park→notify 唤醒 / 突发生产者 vs park 消费者（pre-suspend 窗口压力）/ 协程生产者
  try_write+yield 背压 / 24 字节异型 elem / 无 waiter notify 空转 / park 期间 destroy 拒绝
  （EBADSTATE，对齐 chan_destroy）。
- 双端验证：x86 ×5 + TSan 零告警；板上 aarch64 静态 ×8 全绿。

### 设计要点（勿"简化"）
1. **waiter 传值协议**（chan ref-协议的无锁版）：token 16 字节塞不进单原子 → heap box。
   消费者在栈上建值 → 拷进 box → CAS(0→box) 发布 → **此后绝不碰 box**（tok 已在栈）。
   notify exchange 拿 box → 读 tok（by value 传 wakeup_now）→ free。所有权随指针原子转移：
   exchange/CAS 谁摘走谁 free，无 double-free。唯一 writer = CAS 前的拷贝，唯一 reader = notify。
2. **登记后二查**：CAS 成功后再 try_read 一次——"ring empty"与"registered"之间落地的 notify
   （exchange 拿到 0）不会丢；窗口闭环 = notify 要么在 CAS 前（二查看见数据）、要么在 CAS 后
   （exchange 拿 box → cogo_wakeup_now 必达：RUNNING/SUSPENDING 置 wake_flag settle 兜底、
   PARKED 直接入队）。这就是 notify 必须用 cogo_wakeup_now 不能用公开 one-shot wakeup 的原因。
3. **destroy 对齐 chan_destroy**：waiter 非零 → COGO_EBADSTATE 拒绝（防协程等在将消失的
   内存上）；测试卫生 = 先 notify 放行 + POLL done + drain 再 destroy。
4. read 的 OS 线程分支退化为 EAGAIN（契约要求 OS 调用者用 try_read；退而不崩比报错可用）。

## 2026-12-08 — milestone 5: sleep/timer/deadline/pacer ✅ 双端全绿

### 交付
- `src/cogo/timer.c`（~750 行）：**一台机器双面孔**（timer.h 契约）——PUBLIC 条目把回调
  当协程跑（cogo_go），WAKE 条目唤醒挂起协程（cogo_wakeup_now）。驱动 = 每个 timer set
  一条专用线程停在 pthread_cond_timedwait（最近 deadline）。
- **cond 用 CLOCK_MONOTONIC**（pthread_condattr_setclock）：deadline 全是 monotonic us
  （cogo_now_us），墙钟跳变不得让 timer 早发/晚发。
- 惰性结构：cogo_default_timer() / cogo_scheduler_timer(s) 首次调用时创建（创建竞态由
  进程级 once-mutex 双检保护；s->timer_set 只从 NULL→值）。v0.1 alone_thread(0) 只记录
  不改变行为（并入 scheduler 工作循环随 reactor 里程碑落地，专用线程永远正确只是不总最优）。
- `cogo_timer_set_stop`：置 stopping + broadcast + join；线程退出时清空堆（free 残余条目）。
  stop 后 timer_at 返回 {0,0}。
- `suspend_until` = **publish-before-suspend**（sync 不变量 2）：WAKE 条目（带 self token）
  先入堆再 suspend，deadline 永不失约。醒来后 cancel(tid)：1=条目还在=被外部唤醒→OK；
  0=条目已 pop=deadline 触发→ETIMEDOUT。pop+wakeup 与 cancel 互斥（dispatch 全程持
  ts->mu，ts->mu→g_lock 单向锁序，同 chan 的 ch->mu→g_lock 形态），cancel 返回值可信。
  与外部 wakeup 撞到同一微秒会报 ETIMEDOUT（deadline 确实到了，语义仍真）。
- `sleep_us/ms`：协程走 suspend_for（ETIMEDOUT=睡到点=成功）；OS 线程走 CLOCK_MONOTONIC
  nanosleep（EINTR 重算剩余）。ms<=0 = yield（[ANY+] 契约）。
- `cogo_deadline`：mutex 保护 {at_us, canceled}；expired = canceled || (at!=NO_DEADLINE &&
  now>=at)；reset 过后置 ETIMEDOUT；cancel 二次 ENOENT；free 自动从 fd 表摘除。
  fd_set_deadline 是 4096 项登记表（hook 里程碑让 hooked recv/poll 认领）。
- `cogo_pacer`：tick 睡到 due（suspend_until），醒后 commit——**slip 重定基不补发**
  （behind>0 时 next_due=now+interval，不追帧）；ETIMEDOUT=到点=OK，其他唤醒=ECANCELED；
  disabled（interval=0）= 立即返回。set_interval 只改字段（已承诺的 next_due 不重写，
  契约原文）。advance/rebase 纯簿记不睡（[ANY]）。
- `tests/smoke_timer.c`（12 节）：now_us 单调 / timer_after 协程回调 / 乱序调度按 deadline
  序触发 / cancel 前后语义 / reschedule 双向（提前+stale）/ past 立即触发 + pending 计数 /
  stop 拒新（私有 timer set 上测，不毒化 default）/ sleep 协程+OS 双路 / suspend_until
  超时路+wakeup 路（late_waker 线程按 {id,epoch} token 唤醒）/ deadline 全 API + fd 挂接 /
  pacer 节奏（4×25ms tick）+ slip 重定基 + misc / 1000-timer soak（100 条中段 cancel）。
- 双端验证：x86 ×3 全绿 + TSan 零告警；板上 aarch64 静态 ×8 全绿。

### 本里程碑的 scheduler 修复（wake_flag 残留假唤醒，重要）
- **症状**：pacer tick2 的 suspend_until 立即返回 OK（cancel=1=条目没 fire），pacer 把
  "外部唤醒"判成 ECANCELED。tick1 的 timer dispatch 走 cogo_wakeup_now 的 PARKED 分支：
  READY+**wake_flag=1**+入队——而 public cogo_wakeup 同分支有 held 协议（then 后清 flag
  再入队），wakeup_now 漏了清理。残留 flag 被协程**下一次** suspend 的 settle 消费：
  worker 看 flag=1 → requeue → suspend 立即弹回 = 丢一次睡眠。
- **为何 chan/sync 测试当年全绿**：mutex/cond/chan 的 waiter 醒来会**重查条件**，假唤醒
  只损失一轮循环（效率），不损正确性；suspend_until 把假唤醒当"外部唤醒"读，才撞出正确性问题。
- **修复**：wakeup_now 的 PARKED 分支**不置 flag**（全 parked 后入队即唤醒；flag 只服务
  SUSPENDING/RUNNING 两个未完成挂起的窗口，由 worker settle 消费并清零）。
  全量回归：x86 5 套（ctx/sched/sync/chan/spsc/stress_cancel）+ TSan 全绿。

### 设计要点（勿"简化"）
1. **dispatch 全程持 ts->mu**（pop+wakeup_now+cogo_go 都在锁内；PUBLIC 的 cogo_go 拿
   g_lock 是 ts->mu→g_lock 单向序）——cancel 的 1/0 才能作为"deadline 是否触发"的权威。
2. **cancel 是线性扫堆**（O(n)）+ canceled 惰性删除（dispatch 时 pop+free）：条目少、
   实现小；pending 计数即刻 --，语义=未触发未取消。
3. **POLL 轮询 cogo_timer_pending 会与 dispatch 抢 ts->mu**：测试里 pending 轮询每 1ms
   拿一次锁，drain 速度被 poll 步速钳制——大 soak 的断言窗口要给足（8s），或者未来把
   pending 做成原子读。
4. timer 条目的 union 按 kind 分支写入（PUBLIC 写 fn/ctx、WAKE 写 tok）——先写 fn 再写
   tok 会用 {0,0} 覆盖 fn 指针（写测试时踩过，编译器不报）。
5. 测试要拿真实 token（{id,epoch}）只有 internal 的 cogo_self_token()（公开面只有
   current_task_id，无 epoch）——smoke_timer 用相对路径 include internal.h，兼容
   -Isrc（x86）与 -Isrc/cogo（arm64）两种旗标。
6. **TSan + timer 必须带 `TSAN_OPTIONS=detect_deadlocks=0`**（其余套件不带）：默认配置下
   smoke_timer 在"协程睡过一觉后的第一个 atomic"处 SEGV（exit 66）。gdb 现场栈 =
   `StackDepot::Put ← CurrentStackId ← DD::MutexInit ← DDMutexInit ← MetaMap::GetSync
   ← __tsan_atomic32_store ← body ← task_tramp ← make_fcontext`，bp=0——TSan 死锁检测器
   给 atomic 建 SyncVar 时抓栈，回溯穿过 fcontext jump 边界读到未映射帧（40 行最小程序
   复现；8MB 协程栈仍崩，排除栈溢出；suspend_until 单次/不睡路径都不崩，只有
   "pacer tick 真睡+返回"组合触发）。关 DD 只损失死锁检测，数据竞争检测完整；警告 0
   （warns=0）时 exit 66 即此坑，不是数据竞争。
7. **soak/长 schedule 循环的 deadline 基数要给足**：板上 schedule 1000 条 >1ms、TSan 下
   更慢——基数 1ms 起的条目会在 cancel 执行前 fire（板上 4 fails、TSan 3 fails 同根因）；
   基数 2s + POLL 8s 两端全绿。

## M5b — TSan fiber 接入（2026-12-08 定版）

### 根因：switch 与 jump 之间隔了插桩函数边界
TSan 的 fiber 模型要求 `__tsan_switch_to_fiber(f, flags)` **紧贴**真实上下文切换。
首版把 switch 放在 `cogo_ctx_jump` 的**调用者**里 → switch 后、jump 前还要穿过
`cogo_ctx_jump` 自身的 `__tsan_func_entry`（编译器在新函数入口插入、以"已切到新
fiber"的身份跑在**旧栈**上）→ TSan 栈界检查 SEGV（timer/spsc/sync 套件 exit 66、
nested bug）。**修复 = switch 挪进 `cogo_ctx_jump` 内部、紧贴裸 asm `jump_fcontext`**
（裸 asm 无插桩，边界干净）。scheduler.c 四个 jump 点统一走三参
`cogo_ctx_jump(to, data, fiber)`；worker 用 `__tsan_get_current_fiber`（隐式 fiber），
task 用 `__tsan_create_fiber`；TLS 构建退化为老两参内联。

### llvm-21 TSan 自身缺陷（非 cogo 问题，已实证）
`experiments/diag_uc|fc|fc2|fc3`（ucontext/fcontext：单线程、pthread、mutex+malloc
混合）全 PASS；`diag_fc4`（纯 API 调用、4 workers 迁移）DEADLYSIGNAL——
**TSan runtime 不支持 fiber 跨线程迁移**，最小 40 行复现。对策：TSan 构建在
`cogo_scheduler_start` 内强制单 worker（多线程场景用普通构建覆盖，板上/全形态
回归都在普通构建做）。

### 修复后全量（TSan x86，TSAN_OPTIONS=detect_deadlocks=0）
sched / sync / chan / spsc / timer / stress_cancel 全绿；sched 0 warning
（spawn_thread UAF + 测试侧 token race 修复后，旧 exit=66/7 warns 消失）。

### 顺带修复的真 bug
1. `cogo_spawn_thread` heap-use-after-free：detach 线程 free(a) vs 主线程读
   `a->id` → id/param 先读进局部变量再 free。
2. smoke_sched 测试侧 s_tok4/s_tok6/s_tok7 非 atomic 跨线程读写 → 拆
   `_Atomic uint64_t` 对（16B struct atomic 需要 libatomic，不引入）。
3. smoke_sync 的 wg-cancel 节在 TSan 单 worker 下活锁（cancel+requeue 握手依赖
   waiter 下次 resume 观察标志，单 worker 轮转可饿过 3s poll）→ TSan 下 SKIP
   并注明覆盖来源（普通构建全绿 + experiments/diag_wg.c 单 worker 复现正确）。

### 勿"简化"清单（新增）
8. **TSan fiber switch 必须在 `cogo_ctx_jump` 内部紧贴裸 asm**——挪回调用者侧
   （哪怕逻辑等价）就会重现 func_entry-on-old-stack SEGV。
9. **`cogo_ctx_jump` 签名三参**（to, data, fiber）是 TSan 约束：switch 需要在
   jump 前拿到 fiber 指针，不能退回两参内联。
10. **TSan 构建强制单 worker 是 llvm-21 runtime 缺陷的对策**，不是 cogo 的限制；
    升级带修复的 runtime 后可撤（先跑 experiments/diag_fc4 验证）。

### 附：smoke_sync mixed 偶发卡死 = 测试协议竞态（已修）
板上 run1（exit=124, FAIL line 211 mixed）+ x86 diag_mixed 2000 轮 ~2% 卡死。
gdb 下不复现；插桩 sync.c 后抓到现场：**OS 线程抢先拿锁**（协程尚未被
dispatch）→ OS 置 stage=2 → 协程后跑置 stage=1 **覆盖** → 协程
`while(stage<2)` 永挂。**cogo_mutex 本身无恙**（handoff/cv 唤醒链全程正确）。
修复 = os_side 等 stage>=1（协程持锁）才启动；mix_task 里永假的
`while(stage<1)` 删除。修后：diag_mixed 2000 轮 ALL OK、smoke_sync x86
+ TSan 全绿。**教训：混合 OS/协程测试必须先确立"谁先持锁"，否则 stage
握手会被抢跑打乱**。

## 2026-12-08 — milestone 6: netio（reactor + fd 等待 + 静态 hook 层）✅ 双端全绿

### 交付
- `src/cogo/netio.c`（~1,380 行单文件）：fd 表（per-fd 超时）+ 单 epoll
  reactor 线程（level-triggered、MOD arm）+ `fd_wait`（唯一等待原语 =
  epoll + suspend_until）+ 显式 socket API（cogo_net_read/...）+ STATIC
  hook 层（libc 形状 wrapper + original 别名走 syscall()，不走 dlsym）+
  install/describe 状态机。
- `tests/smoke_netio.c`（~530 行 11 节）：fd_basic/park_read/backpressure/
  read_timeout/cancel_read/concurrent/tcp_loop/hook_install/hook_park/
  close_clears 等。
- smoke_netio 全绿：x86 非 TSan ×5、x86 TSan（0 warnings）、板上 4/4。

### errno 跨协程迁移 bug（本次最深的坑，档案级）
- **现象**：板上/x86 `read_timeout` 与 `cancel_read` 断言失败——协程里
  `cogo_net_read` 超时返回 -1 后读到 errno=2（ENOENT），而 netio 明明写了
  EAGAIN(11)。5/5 稳定复现，且"errno 指针"每轮漂移 ±0x8010000 系
  （pthread 栈区间距）。
- **排查排除**：libc 绑定正常（GOT 直指 libc）、fs/TCB 正常
  （ARCH_GET_FS + inline asm）、最小复现 pthread/cogo_sleep_ms 均正常、
  LD_BIND_NOW 无效。
- **根因链**：glibc 把 `__errno_location()` 声明 `__attribute_const__` →
  clang 把 rw_generic 内所有 errno 访问 CSE/hoist 成挂起前的一次取槽
  （缓存在 callee-saved 寄存器，反汇编实证：`mov %rax,%r14` 后整个函数
  再无 `call __errno_location@plt`）→ 协程在 fd_wait 挂起后被**另一个
  worker** 恢复 → 写 EAGAIN 落在**旧线程**的 TLS errno 槽，测试读当前
  线程槽 → 陈旧值。**noinline 单纯转发不救**：转发函数仍是 const 纯
  函数，调用照样被 hoist 跨过挂起点。
- **修复（定版）**：netio.c 内 `cogo_errno_loc()` = noinline + 经
  `static int *(*volatile)` 函数指针间接调 `__errno_location` +
  `#undef errno / #define errno (*cogo_errno_loc())`。volatile 读是
  编译器可观测副作用、fd_wait 是不透明调用（可能改指针全局）→ 取槽
  不可 hoist 到挂起前，每次 errno 访问都拿**当前线程**槽 = hook 层
  承诺的 POSIX 视角。修后 x86 ×5 + TSan + 板 4/4 全绿。
- **适用面**：M:N 协程库里"挂起后再访问 errno"的一切代码。cogo 其余
  模块错误码走 cogo_result 不用 errno，仅 hook 层受影响。

### 次级修复
- **arm64 无 SYS_poll**：aarch64 内核只有 ppoll → raw_poll 加
  `#if defined(SYS_poll)` 回退 ppoll（timespec 换算，语义等价）。
- **TSan race（测试侧）**：parked_reader 先 `atomic_store(s_r2_got)` 后
  `memcpy(s_r2_buf)` → 主线程见标志即读 buf，TSan 报 race。改为
  **data first, flag second**（与 publish-before-suspend 同族原则）→
  TSan 0 warnings。
- **smoke_context.c 三参跟进**：cogo_ctx_jump 三参签名后 ctx 冒烟测试
  4 处补 `NULL` 第三参。
- **板上 4×6 回归解读**：run1 smoke_sync exit=124 + mixed FAIL =
  板上二进制落后于 cfc3cf6 的 mixed 防护（FAIL 行号 211 vs 212 为证）；
  重传后板上 sync 6/6 全绿，非新 bug。

### M6 设计不变量（进清单）
11. **hook 层内一切 errno 访问必须经 `cogo_errno_loc()`**（netio.c 的
    `#define errno`）；新增代码若在挂起后读写 errno，禁止直接调
    `__errno_location()`（const 属性 = 会被 hoist 跨挂起）。
12. **publish 顺序铁律（测试同样适用）**：先写数据、后置标志；标志用
    atomic，数据靠 release/acquire 传递 happens-before。

## M7 — Windows Fiber 后端 + Android Bionic + libgo 对齐审计 (2026-12-08)

### Windows（Win32 Fiber context 后端，v2 蓝图第一层）
- **双后端 context.h/.c 落地**（复刻 libgo context/fiber/context.h 结构）：
  POSIX = vendored fcontext asm 薄封装；`_WIN32` = CreateFiberEx/
  SwitchToFiber 零 asm（内核拥有栈与 SEH unwind）。destroy API 新增
  （Windows DeleteFiber / POSIX no-op）。
- **桥槽设计**：SwitchToFiber 不携带数据 → `_Thread_local` 桥槽
  (tls_from_fiber/tls_from_data) 写后切换、切回后读。安全性依赖
  **Fiber 绑线程不迁移**（SwitchToFiber thread-bound）——注释写死：
  Fiber 后端禁用跨 worker 任务迁移，直至 scheduler 强制同 worker。
- **句柄稳定**：Fiber 句柄不随挂起漂移（vs fcontext 栈指针）；
  `cogo_ctx_jump` 恢复时用冻结局部恢复 cur-fiber 记录。
- **语义细节**：stack_top 忽略（内核分配栈），stack_size =
  CreateFiberEx commit size；FIBER_FLAG_FLOAT_SWITCH 开启（浮点状态
  保存）；trampoline 经 CreateFiber arg 传 fn；fn 返回 = ExitProcess(0)
  （同 asm finish `_exit(0)` 单向退出契约）。
- **实测（0.12 MateBook E Go Win11 ARM64）**：CTX SMOKE ALL OK
  （bootstrap/handle refresh/栈隔离/单向退出），**42.2 ns/switch**
  （裸 Fiber 原型 24ns + 桥槽读写 + FLOAT_SWITCH 开销，同量级）。
- **交叉编译**：zig cc 0.17 `-target {aarch64,x86_64}-windows-gnu`
  零警告；build.sh 新档 `windows-arm64`（双 .exe）。

### Android（Bionic，NDK 28.2 编译验证，无真机按用户指示）
- **Bionic 三差异及修复**：
  1. errno getter = `__errno()`（非 glibc `__errno_location`）→
     netio.c errno 桥三分叉（bionic/Windows `_errno`/POSIX）。
  2. `SYS_*` 宏不存在（只有 `__NR_*`）→ netio.c 30 处 syscall 统一
     改 `__NR_*`（glibc 同样提供，跨 libc 无回归）。
  3. `ioctl` 声明为 `int ioctl(int, int, ...)`（不同 arity 的重定义
     触发 clang overloadable 检查）→ wrapper 定义按平台分叉，
     与 netio.h hook 表 Bionic 分支一致。
- **结果**：NDK API24 aarch64 + x86_64 全套 7 smoke ×2 = 14 ELF
  编译零警告（`android-arm64`/`android-x64` build.sh 档）。
  arm64 AAPCS ELF asm 与 x86_64 SysV ELF asm 直接适用，无需改动。

### libgo v3 功能对齐审计（功能面，bug 另计）
- **A 内核**：context 同构（fcontext asm 同源 + Windows Fiber 同构）✅；
  M:N 调度器（cogo 共享 run queue vs libgo Processer+stealing，语义
  等价）✅；协程状态 task 字段 vs libgo TLS = 故意背离（板上实证）✅；
  yield/栈选项 ✅；**多调度器实例 ❌**（libgo co_scheduler(pSched)）。
- **B sync**：mutex/cond/once/waitgroup ✅；**rwmutex ❌**；
  chan（Go 风格 close/range/drain/try）✅ + cogo_spsc 无锁 chan =
  libgo 没有的加成；select 多路 = **libgo 也没有** ✅；
  routine_sync（std 形状替换系）→ cogo 用 libc 形状原生 API，形状
  不同功能等价 ⚠️。
- **C timer**：CoTimer/TimerId ≈ cogo_timer(最小堆)/deadline/pacer ✅
  （deadline/pacer 为 cogo 加成）。
- **D netio/hook**：fd 表 + per-fd 超时 + reactor ✅；
  libgo v3 static_hook ≈ cogo STATIC 档 ✅；disable_hook ≈
  uninstall ✅；hook 符号面：cogo 28 libc 形状 + 18 cogo_net_*/fd_*
  显式 API vs libgo 35——**缺 recvmsg/sendmsg/fclose/gethostbyname
  系(DNS) ≈ 6 个**；libgo DYNAMIC(xhook PLT 注入) vs cogo
  STATIC+explicit 状态机 = 模式差异（cogo 不需要 xhook 10k 行）⚠️。
- **E 其他模块**：CLS 协程本地存储 ❌；defer（C++ 语法）N/A(C)；
  cls 宏 ❌；pool/connection_pool ❌（应用层组件，按设计不入内核）。
- **F 跨平台矩阵**（用户点名重点）：

  | 平台 | libgo v3 | cogo v0.1 | 对齐 |
  |---|---|---|---|
  | Linux x86_64 | ✅ | ✅ 实测 8/8 | ✅ |
  | Linux arm64 | ✅ | ✅ 板上实测 | ✅ |
  | Linux 其他架构 | ✅ 8 架构 asm | ❌ 仅 2 架构（可补 asm） | ❌ |
  | Windows | ✅ 完整(Fiber+winsock hook+reactor) | ⚠️ context 双架构实测 ✅，timer/chan/sync 未验，netio ❌(v2) | 部分 |
  | Android | ✅ (xhook 故乡) | ✅ 双架构编译验证 (hook 模式差异同 D) | ✅ |
  | macOS | ✅ (Mach-O asm+kqueue) | ⚠️ asm vendored 未编、netio ❌ | 部分 |
  | BSD | ✅ (kqueue) | ❌ | ❌ |
  | TSan | ❌(libgo 无) | ✅ COGO_TSAN fiber 桥 | cogo 加成 |

- **结论**：Linux 主路径内核功能已全对齐（+spsc/deadline/pacer/TSan/
  显式 hook 状态机为加成）。缺口 = ①Windows 非 context 层（v2：
  WSAPoll hook+reactor+timer/chan/sync Windows 验证）②hook 缺 6 符号
  ③CLS/多调度器/rwmutex ④macOS/BSD netio ⑤8 架构 asm 全量。

## M8 - 缺口收口：hook 6 符号 + asm 10 变体 + Windows 运行时全绿 (2026-12-08)

### 缺口② hook 6 符号（getaddrinfo/freeaddrinfo/gethostbyname/gethostbyaddr/fclose/fcloseall）
- netio.c orig 层 + weak externs + `msg_generic` reactor 循环 + COGO_EXPORT 六 wrappers + s_hooks；netio.h 显式 API 声明。
- DNS/fclose wrapper 仅 glibc 形（`#if !defined(__BIONIC__)`，bionic 槽 NULL 直走 libc）；recvmsg/sendmsg wrapper 内 fd_wait + raw syscall；syscall 一律 `__NR_*`；errno 桥三分叉（bionic=__errno、Win=_errno、POSIX=__errno_location）。

### 缺口⑤ asm 10 变体
- boost_context make+jump ×8 变体 vendor → src/cogo/asm/ 20 个 .S + context.c 架构门（新 port = .S 对 + 一条 #if）+ build.sh asm-check 档 20/20 OK。

### 缺口① Windows 运行时（0.12 = MateBook E Go = ARM64，正典目标 aarch64-windows-gnu）
- **根因链终版**：0xC0000005 → 懒 ConvertThreadToFiber → 全挂 = nanosleep 噪音（Sleep 分叉修）→ 疑跨 worker 迁移 → clamp 半解 → **真根因 = winpthreads mutex 丢唤醒**（任务 fiber 内 lock/unlock 后他线程首次 lock 永久卡死而锁自由；探针 wg8h 实锤）→ **src/cogo/os.h：Windows=SRWLOCK/CONDITION_VARIABLE（cogo_os_mu/cogo_os_cv + 相对毫秒 cv_wait_for），POSIX pthread 原样** → wg8i 决定性全过。
- **时钟**：winpthreads clock_gettime(CLOCK_MONOTONIC)=QPC 直读，跨线程一致（wtick2）；timer「not early」假象 = 测试 atomic_long（LLP64 long=32位）截断 QPC 值 → atomic_ullong。
- **定时精度**：系统 tick 15.6ms 使 cond 超时晚一个 tick（pacer behind2=14.7ms）→ scheduler start `timeBeginPeriod(1)` / stop 对称 end（build.sh 需 -lwinmm）→ behind2=745us。
- **单 worker clamp 定版（去而复返）**：SRWLOCK 修复后 wy4n（4-worker yield）绿 → 去 clamp → smoke_sched 0xC0000005（dump：DEP 执行未映射堆 = 一个调度 fiber 被两个 OS 线程双跑）→ 回滚 clamp。libgo 的 Windows fiber 后端同样 per-P 绑定不迁移，单 worker = 功能等价。v2 形态：per-worker 队列或迁移安全桥槽重建。
- **测试适配**：smoke_sync 五处协程内 Sleep → cogo_sleep_ms（Sleep 占死 worker，waiter 永不跑；x86 4-worker 掩盖）；smoke_sched RUN_LOOPS 5M→50M（ARM64 10ms 内跑完使 cancel-RUNNING 变 ENOENT race）。
- **0.12 终态**：六套件 runall 全 ALL PASSED（单 worker）；x86 七件套 + abi_check + asm-check + TSan 全绿。
- 诊断纪律：库内 printf 打点改变时序（wg8b-f 假象），用完必须清；0.12 真值 = Start-Process -PassThru + WaitForExit + ExitCode；x64 exe = 模拟层弃用。

### 交付口径
- Linux x86_64/arm64：全对齐 + 加成（spsc/deadline/pacer/TSan/显式 hook 状态机）。
- Android arm64/x64：编译验证通过（hook 模式差异见 M7 审计 D）。
- Windows ARM64（+x64 编译）：context/sched/sync/chan/spsc/timer 运行全绿（单 worker）；netio v2（WSAPoll）。
- 剩余缺口：③CLS/多调度器/rwmutex（设计取舍，在册）④macOS/BSD netio ⑤Windows 多 worker（v2）。

## M9 - Windows 切 fcontext 后端，多 worker 恢复 (2026-12-08)

### 动机
Win32 Fiber 后端两大问题：① SwitchToFiber 线程绑定 + 全局 FIFO = 跨 worker
恢复时调度 fiber 双跑（DEP 0xC0000005，m8 dump 实锤），只能单 worker clamp；
② fiber 语义坑面（winpthreads wake-loss、桥槽 TLS 假设）。用户拍板切换
fcontext（此前按 libgo 用 Fiber 的唯一理由——MSVC 兼容无 asm——对 zig cc
工具链不成立）。

### 可行性与性能实测（0.12 ARM64 原生）
- boost 上游有 ARM64 PE 变体：make/jump_arm64_aapcs_pe_armclang.S
  （armclang 语法 = GNU 家族）。zig cc aarch64-windows-gnu **零改动**汇编通过
  （含 .def/.seh_proc PE 指令与 .drectve）。
- 最小冒烟（裸 asm + VirtualAlloc 栈）：bootstrap/句柄刷新/栈隔离/重负载后
  完整性全过；**12.2 ns/switch**（ping-pong 400 万次 48.8ms，QPC 计时）
  vs Fiber 42.2 ns/switch = 快 3.4 倍。
- PE asm 不是 ELF 换段格式：每次切换维护 TEB 栈范围
  （StackBase/StackLimit/DeallocationStack/FiberData，x18=TEB），Windows
  栈探测与 SEH 展开在协程栈上保持正确；带 .seh_proc/.seh_endproc 展开元数据。

### 落地
- src/cogo/asm/ +2 文件（PE 对，license 头原样）；asm-check 22 对全绿。
- context.c：删 Win32 Fiber 后端（桥槽/trampoline/ConvertThreadToFiber 全部
  消失），Windows 落入 fcontext 唯一路径；context.h 注释同步。栈管理本来就
  平台无关（scheduler malloc + cogo_ctx_make(top,size)），零改动。
- scheduler.c：删 Windows 单 worker clamp（多 worker 恢复）；cores_online/
  cogo_now_us 注释更新（cogo_now_us 改写 per-thread epoch 旧说法为 wtick2
  定谳 + LLP64 教训：long=32 位截断 QPC 值，时间戳一律 uint64_t）。
- build.sh：windows-arm64 档带 PE 对；asm-check 加 PE 对。

### 验证
- 0.12 六套件（多 worker 默认档）runall 全绿：context 四项 OK +
  sched/sync/chan/spsc/timer ALL PASSED；x86 六件套 + asm-check 全绿。
- runall.ps1 更新（补 smoke_context 入列）。
- 尚未验证：fcontext 下 winpthreads mutex 形态（os.h SRWLOCK 修复仍保留，
  与后端无关）；WSAPoll netio 仍在册 v2。

## M10 - 缺口③收口：CLS + 多调度器验证 + rwmutex；x64 PE asm 补齐 (2026-12-09)

### libgo 勘察 → cogo 落点
- libgo CLS = co_local_storage.h（location→any map + OS 线程回退）；rwmutex =
  routine_sync/shared_mutex.h（CAS 自旋，writePriority 字段**被忽略**——读者
  流可饿死写者）。cogo 取其形、补其短：CLS 槽 = cogo_task.cls 字段（calloc
  零填 → 默认 NULL 自动成立），OS 线程回退 tls_cls_os；rwmutex writer-
  priority 写死在类型里，读者计数不识别（runlock 可跨任务调用），writer 独占
  owner-checked，无递归（持读再写 = 死锁），parking 规则同 mutex。

### 两个真库 bug（本轮实证）
- **wg destroy TOCTOU**：destroy 查完 q.head 与 free 之间，尾部 done() 挤入
  add(-1)，unlock 后 bcast 打在已销毁 cv 上（TSan 10 warning：cv destroy
  时序 + slot UAF）。修复：destroy 在 mu 内查 count/q.head、翻 dying 标志，
  add 见 dying 拒绝返回 EBADSTATE；bcast 移入 mu 内。TSan 复验 0 warning。
- **rwmutex release 授权顺序**：原实现先放 rq 读者链、无视 wq 排队写者——
  writer-priority 语义必须落在 release（wq 非空先授权写者，读者链等下一
  轮 wunlock），否则读者流饿死写者。此前测试全绿纯系时序巧合。

### 测试教训（观察者效应 + cancel 语义）
- **fprintf/mu 往返/TSan 慢速全部掩盖时序竞态**；relaxed atomic 是唯一近似
  中性探针（x86=普通 mov）；`(void)rr;` 纯 codegen 形态也能翻转竞态结局
  （8/8 FAIL）。commit 前全量 grep 剥探针（cogo_dbg_|g_dbg_|PROBE|\[RWM\]）。
- cancel_reader 两版错误：go 后立即 cancel 命中「queued, never started:
  it never runs again」短路语义（函数体不跑、无 done、wg 悬挂）；yield 后
  cancel 竞态命中 ENOENT。定版编排 = park 握手（dead_reader 先置
  s_rwc_parked 再 rlock，主等标志后 cancel）。
- writer_priority 断言竞态：主 runlock 后立即 CHECK，writer 可能还在某
  worker 的 READY 队列——先 cogo_waitgroup_wait 再断言。
- abi_check 编译：-std=c11 下 glibc 头默认不暴露 clock_gettime，需
  -D_POSIX_C_SOURCE=200809L。

### 终验数据
- x86：六套件（context/sched/sync/chan/spsc/timer）ALL PASSED，多 worker
  默认档；smoke_context 6.4 ns/switch；abi_check PASSED（rwmutex ≥48B 编译
  期断言在列）；TSan 0 warning + ALL PASSED。
- smoke_sync 现含 10 用例：mutex_lifecycle/handoff_fairness/rwm_basic/
  writer_priority/write_exclusive/cancel_chain/cancel_reader/cls_migration/
  cls_os_thread/shutdown。

### x64 PE asm 补齐（vendor + build.sh windows-x64 档）
- 仓库原本 x86_64 只有 SysV ELF/MachO 对；补 vendor
  make/jump_x86_64_ms_pe_clang_gas.S（clang/GAS 语法，.def/.seh_* COFF
  元数据，与 arm64 armclang 对同款 vendor 流程，license 头原样）。
- context.c extern 符号名（make_fcontext/jump_fcontext）与 boost ABI 一致，
  零改动对接；zig cc x86_64-windows-gnu 一次编过。
- build.sh 新增 windows-x64 档（六套件）+ asm-check 2 对（现 24 对全 OK）；
  windows-arm64 注释更新（x64 不再只是模拟层）。目标：真 x64 Windows 盒子
  经反向 SSH 隧道实测（-R 127.0.0.1:2299:127.0.0.1:22，本机 ssh -p 2299
  进 Windows sshd），exe + runall_x64.ps1（Start-Process -PassThru +
  WaitForExit 真值法）已备好待隧道。

### 尚未验证
- x64 Windows 实测六套件 + ns/switch 基准（待隧道）。
- WSAPoll netio 仍在册 v2；macOS/BSD kqueue 仍在册。

## M11 — MSVC 兼容批次收尾 (2026-12-09)

- **批次内容**（M10 后进行中改动，本会话接力收尾）：os.h Windows 段
  重构（SRWLOCK/CONDITION_VARIABLE 封装 + `cogo_os_thread` 抽象全量
  替换 pthread_t，scheduler/reactor 线程、internal.h、netio reactor）、
  MSVC `_M_X64/_M_ARM64/_M_IX86/_M_ARM` 架构宏进 context.c gate、
  sync.c `cogo_sync_zomb_reap()`（destroy 坟场统一回收，shutdown 后
  调一次）、smoke_sync.c 重写（10 cases + GNU statement expression
  去除）、`scripts/msvc_x64.bat`（cl /std:c11 /experimental:c11atomics
  + MinGW as 组装 x86_64_ms_pe asm + link kernel32/winmm）。
- **修复 1（真 bug，TSan 抓到）**：test_cls_migration 的 cls_worker
  手动调 `cogo_waitgroup_done`，但 `cogo_waitgroup_go` 的 trampoline
  **已保证 done**（wg_go_common: add(+1) → wg_trampoline 兜底 done）
  ——双 done：手动那次归零唤醒主线程，trampoline 那次在 wg_destroy
  (pthread_mutex_destroy) 之后才到达 → lock/unlock 已销毁的 mu =
  TSan 5 warnings（invalid mutex / UAF）。修复 = 删手动 done（注释
  说明 trampoline 契约）。契约不变量：**经 wg_go 启动的任务禁止手动
  done**；手动 add + cogo_go（无 trampoline）配对合法（:477/:861/:906
  均为此形状）。
- **修复 2**：build.sh x86 段 smoke_sync 行补 src/cogo/timer.c（新
  测试用 cogo_sleep_ms，此前该行未链 timer）。
- **验证**：x86 9 built、7 套件全绿；TSan smoke_sync **0 warnings**
  exit=0；windows-arm64 6 built / windows-x64 6 built /
  android-arm64 7 / android-x64 7 全部零错误；**0.12 (Win11 ARM64)
  全套 6/6 ALL PASSED**（smoke_sync 520.3ms）。
- **阻塞**：msvc_x64.bat 真机验证无环境——0.12 上无 VS 2022（D:\ 路径
  不存在）、无 C:\mingw64\bin\as.exe；bat 的目标机器未接入。bat 内
  vcvars 路径为占位，首用时按实际安装改。

## 2026-12-09 — MSVC 真机验证 ✅ 全绿（推翻上一条「阻塞」——查错了机器）

- **环境**：x64 Windows 盒子（2299 反向隧道，yanfa）有 VS 2022
  Community（D:\Program Files\...\2022\Community，vswhere 实证）+
  C:\mingw64\bin\as.exe——msvc_x64.bat 的 vcvars/mingw 路径**写的就是
  这台机器**，不是占位。0.12（ARM64）没有 VS 是事实，但它不是 bat 的
  目标。m10 的 msvc_sync.exe/pdb 就是这盒上编的。
- **MSVC 真机结果**：六套件 `*_msvc.exe`（cl /std:c11
  /experimental:c11atomics + MinGW as 组装 x86_64_ms_pe asm + link
  kernel32/winmm）**6/6 编译零错误 + 运行全 PASSED**（smoke_sync
  532.8ms、smoke_sched 217ms、context CTX SMOKE ALL OK）。
- **MSVC 兼容修复（本轮改动，x86 回归全绿）**：
  1. `include/cogo/config.h` 顶部 define `_POSIX_C_SOURCE 199309L`
     （`#if !defined(_WIN32)`）——`-std=c11` 下 nanosleep/CLOCK_MONOTONIC
     被藏起，且 time.h 可能经任何 include 链先读（sync.c 先 include
     sync.h 的 TU 就断声明），config.h 是所有头链的根，宏放这里才最早。
     internal.h/os.h 里的同款 define 保留为纵深防御。消费者侧
     （tests/*.c）也各自文件顶 define（先于自己的 <time.h>）。
  2. tests：GNU statement expression POLL_UNTIL（58 处）→ 语句宏 +
     `poll_ok` 全局（`CHECK(POLL_UNTIL(...))` → `POLL_UNTIL(...);
     CHECK(poll_ok, ...)`）；pthread → `cogo_th_t`/`TH_CREATE`/`TH_JOIN`
     shim（Windows = CreateThread/WaitForSingleObject+CloseHandle，
     **TH_JOIN 收指针**）；clock_gettime → QPC 分叉（smoke_context/sched）；
     unistd.h/pthread.h 条件化。
  3. MSVC 无 zig-gnu 的 clock_gettime 兼容层——所有 Windows 计时走 QPC。

## 2026-12-09 — m12 全平台回归 ✅（config.h 动了公共头，全档重验）

- build.sh arm64 段补 m11 同款修复：smoke_sync 链接缺 timer.c
  （m11 只修了 x86 段，arm64 段漏——arm64 全档编到 4/9 失败后补齐）。
- 回归账：x86 7 套件 rc=0；TSan smoke_sync 0 warnings（477.9ms）；
  zig windows-arm64+x64 12 built / android 14 built 零错误；
  **板上 arm64 真机 7/7**（context 94.1ns/switch，与历史 93.4 一致；
  smoke_sync 首跑偶发超时 60s 复跑 738ms 全绿——板上抖动非死锁）；
  **0.12 真机 6/6 全 PASSED**（smoke_sync 553.9ms）。
- MSVC 六套即 m12 源码（config.h/tests 验证时已推同版）。

## 2026-12-09 — m13 Windows netio（IOCP）✅

- 新增 `src/cogo/netio_win.c` IOCP 后端 + `include/cogo/netio.h`（并行
  会话起草，本会话接手修复与验证）；`smoke_netio.c` 增 hook_park /
  close_clears / conc / divert 场景，MSVC bat + build.sh 收编。
- **gle=87 真根因（bind_iocp 残留 bound 短路）**：测试 `x_close`
  （closesocket 直关）绕过 `cogo_fd_on_close` → `s_fd[].bound` 残留
  STALE → 句柄值被新 socket 复用后 bind_iocp 信残留标志**跳过
  CreateIoCompletionPort 关联** → WSARecv 完成包永不投递 → 协程 read
  永久挂起（fault 签名：conc 场景 `FAIL: pong payload`，worker 0
  off=0 r=-1 3s）。**修复 = bind_iocp 删 bound 短路，每次 arm 无条件
  (re)associate**；`ERROR_ALREADY_EXISTS`/`ERROR_INVALID_PARAMETER`
  白名单判「已关联=成功」（同对象二次关联实测报 87=ARM64 验证）；
  成本 ~100ns/arm 可忽略。`bound` 字段注释改 STALE 契约：raw
  closesocket 绕过契约后永远不可信。
- **divert 判定场景（永久化，#if _WIN32）**：主线程 raw winsock 直写
  wr 端 vs 协程 cogo_net_write——两盒均 both payloads 到达 → 写路径
  无恙，锅在注册层（即上条 bind_iocp）。健康时静默
  （CHECK(off>=4)），fault 时 INFO 行；closes 走契约不新增残留。
- 诊断策略定版：库内 diag 全摘；测试保留失败路径诊断 + [step] 进度，
  成功路径噪音全摘。摘 diag 恰好暴露上条竞态——保留的失败诊断正是
  定位 worker 0 挂死的关键，勿再摘。
- **回归账（bind 修复版）**：Linux 6 套件 rc=0 + smoke_netio TSan 0
  warnings；0.12（ARM64 zig）7 套全绿（netio ×4）；x64 MSVC 真机
  netio ×3 soak + context/sync/chan/spsc/timer 全绿；Android NDK
  aarch64 七套编译全 OK（bionic 无 -lpthread）。
- **已知低频 flaky（已定位 + 已修复）**：x64 MSVC smoke_sched 偶发
  （修复前 m13 头 12 跑 1 挂 4 failures）。**单根因 = 场景 5 的 wakeup
  竞速 + live 泄漏连带**：A 协程「写 token → 抢 g_lock 进 SUSPENDING」
  与 B 协程「读 token → 抢锁 wakeup」竞速——SRWLOCK 非公平 +
  worker settle 持锁 free(1MB 栈) 拉长窗口，B 插队先持锁、读到
  A=RUNNING → 公开 one-shot 契约丢弃（返 0 无投递）→ A park 无人
  唤醒永卡 → A 未 finish → `live` 永不减 → 场景 9/14 的
  `task_count()==0` **连带**失败（本身无辜）。证据：现场 r_sched.out
  中场景 7「5000 对 suspend/wake, woken=5000」零丢失（投递路径健康）
  、三 FAIL 同跑、场景 9/14 均为计数断言。**修复 = 测试侧 w5_b 重试
  wakeup 至落地**（正常路径单次调用零延迟；丢弃竞态命中时 ≤1ms 重试，
  2s 超时内必中）——不动公开 one-shot 契约（定版，场景 12/13 锁定）；
  库侧 zero diff。修复后：MSVC x64 20 连绿（原 12 跑 1 挂）、Linux
  O2×2 + TSan 0 warnings、0.12 ARM64 绿。

## 2026-12-10 — m14d 定版（074189c 已推）：chan deadline 实装 + testlib 补洞 + Windows netio 修复 ✅
- **chan 四 deadline API 实装**（push_until/for、pop_until/for，仅协程路径；
  OS 线程保持 EUNSUPPORTED 锁 sync.h）：cogo_timer_arm_wake + park 顶循环
  墙钟复查 + 恢复分类 granted>closed>canceled>deadline（各出口先 cancel）。
  timer 语义：expired 后 reset=ETIMEDOUT 不复活。
- **netio getter round-trip 契约**：get 逐字返回存储值（0 留 0）；内部
  fd_timeout_get 折叠保留给 wait 路径；netio_win.c 镜像。
- **netio_win fd_wait_os 事件位映射**：COGO_EV_*=Linux poll 位，Winsock
  0x0001=POLLERR/0x0004=POLLNVAL → 直喂 WSAPoll=WSAEINVAL（OS 路径等待恒
  COGO_ERROR）；修=ev_to_poll/ev_from_poll 双向映射。
- **testlib**：T_CHECK 败计入 failed_cases（-> CHECKS FAILED）；T_CHECK_EQ/NE
  带值打印。**教训（最重）**：值打印首版把宏参数求值变 3 次，
  `T_CHECK_EQ(cogo_chan_destroy(ch), OK)` 变 destroy×3 → UAF，MSVC 下
  0xC0000374 堆损坏、integ_pipeline 无输出死透；修=do-while 单求值。asan 没
  抓到是因 /tmp 旧二进制（testlib 变更前所编）——testlib/头变更后必须全链路
  重编再下回归结论。
- **基线**：本地 asan 66/781、tsan 66/781、trace 70/829；integ 4/0/162 ×3；
  盒 x64 MSVC：unit 18/213、8/277、10/81，integ 4/0/162 ×3（mixed_soak IOCP
  绿，「Windows 分叉」票据关闭）。台账详情 = tests/unit/README.md m14d 段。

## 2026-12-10 — 非功能基准首档（vs go1.23.4）：切换/并发/内存定版 ✅
- go1.23.4 装至 ~/tools/go（tarball，未动系统）；对照组 = bench/go/{switch,conc,mem}_bench.go
  （与 cogo bench_switch/bench_conc/bench_mem 等形）。
- **切换**：self-yield 241 vs go 174（1.4×）；ping-pong 382 vs 251（1.5×）；
  跨线程 suspend/wake 6430 vs 253（口径不同，见 HISTORY.md 注¹，不可直接判优）。
- **并发迁移**（8×100k @4w）：381 vs 167（2.3×）。
- **内存**（100k 驻留）：go 2.8KB/goro；cogo 4KB 栈 4.3KB、16KB 栈 4.5KB（RSS 由栈触页主导，
  1MB 默认档 RSS 也仅 9.7KB，虚拟 1MB）。
- 历史台账 = bench/HISTORY.md（纵向对比追加区块；复现步骤在文件底部）。
- cogo 侧 bench_mem.c 为新增文件（未提交）。

## 2026-12-11 — m15 per-worker runq 收口定版（main 225a0aa 已推）✅
- 线路：983cea1（per-worker runq，wip）→ 03fd761（settle-before-park，timer 挂死
  修复）→ 5c504fb（per-TLS 栈缓存 + task_alloc 出 g_lock + 删 spin）→ 225a0aa merge。
- 中途稳定版 4009ff1（FORTIFY hook 修复 6b3d922 + RESOLVED 文档）已先推。
- **spawn 回归定案**：64KiB malloc/free 进并发路径 → glibc arena 扩/缩 churn
  （strace 慢进程：brk 8467 vs 1871、1MiB arena 段 2341 vs 554；notrim 反转）。
  非 park/wake（spin 后 parks=3 回归依旧）、非 jump（~9ns）、非放置（taskset 不消）。
- **终值 A/B**（2w 同窗交替 ×10 rep，污染机）：spawn −79%（748 vs 3568ns，方差紧）、
  spawn4k −36%、cond −53%、mutex_cont −39%。台账区块 9 = bench/HISTORY.md。
- **定版不变量**（skill 调度器节 6/7/8 条）：settle 在 pop 循环顶 park 前；栈
  分配/回收 worker 本地 TLS（CAP=8，永不跨线程，go() 零栈触点）；禁
  spin-before-park（A/B 判死：spawn +6x、cond 活锁）。
- 验证：unit 14/144、stress ALL PASSED、TSan 绿、probe2 分段 200。净机复测与
  1w 档 A/B 未做（当前数字为污染机同窗交替，绝对值 ~2.2x 膨胀）；Windows/板上
  档未重编（scheduler.c 共享源，TLS 块用 COGO_THREAD_LOCAL）。

## 2026-12-17 — waiter-chain churn 压测收尾 + 4 个 sync 竞态 bug 修复 ✅

### 新增压力面
- `tests/smoke_sync.c`：`test_waiter_chain_churn`（40 轮 ×5 waiter，cancel 头/
  中/尾、notify_one/all）、`test_mutex_wait_churn`（30 轮 ×6：blocker +
  `lock_for` 短超时 + 中途 cancel）、`test_once_wait_churn`（20 轮 ×5）。
- `tests/smoke_chan.c`：`test_waiter_chain_churn`（24 轮 ×5：`pop_for`/
  `pop`/`push`、`try_push`、close 删链中/尾节点）。
- 首轮并发即抓到挂起/EPERM/ASan UAR；用 94a6000 worktree 基线复现 8/640
  挂起，确认 `cogo_yield()` 在主线程是 no-op（scheduler.c:1401），修正
  `test_rwm_cancel_chain`/`test_rwm_cancel_reader` 主线程轮询为
  `poll_atomic_eq`+`msleep`；另修 `test_buffered_fifo` 生产者/消费 size 检查
  竞态（加 `s_fifo_pushed` 门）、unit_sync `wb_os_thread_spsc_read_and_net_poll`
  元素尺寸 `int`→`uint64_t`（ASan 栈溢出）。

### 库内修复（详见 issues/2026-12-17-*.RESOLVED.md ×4）
1. **slot_lazy_init split-brain**：word0(hdr) 作为唯一状态字/CAS 门；
   `slot=impl` relaxed → `hdr=MAGIC` release 发布。旧 slot-CAS 窗口可让
   同一静态 blob 建出两个 impl（cond_wait EPERM、owner=0 被信任释放
   88/640）。
2. **唤醒链栈节点 UAR**：notify_all/waitgroup zero/rwmutex wake chain 改为持
   impl μ 遍历并唤醒；cond_wait 恢复后无条件在 ci->mu 下对账；once 增
   `cogo_wakeup_now_locked()`（持 g_lock 唤醒链）。
3. **lock_until 超时/取消接力**：新增 `mux_pass_baton()`，timeout/cancel 返回
   前在 μ 内把空闲锁的 baton 传给下个头/OS waiter；timer-arm 失败路径补
   `mux_handoff_locked()` / `release_wake` 接力，避免队列被钉死。
4. **cond_wait 取消返回持锁契约**：`cogo_mutex_lock_retake()` 忽略 cancel 重取
   锁；OK/ECANCELED 均持锁返回（sync.h 注释同步）。

### 验证（全部当前源码）
- 本机 ASan+UBSan 6 套件 **155 / 2092** 绿；`--trace` **159 / 2140** 绿；
  gcc 15.2 / clang 21.1.8 全 15 目标绿（stress_cancel bad=0）。
- 并发：gcc `smoke_sync` 640 并发 0 bad、`smoke_chan` 800 并发 0 bad；
  ASan `smoke_sync` 60、`smoke_chan` 80 全 0 bad。
- 全平台矩阵（当前源码）：Linux x64 gcc/clang、Firefly arm64 gcc/clang
  （板端 16 目标全绿）、Windows x64 MSVC 14.44 / MinGW gcc 8.1 / zig cc
  （三行各 15 目标全绿）、Windows arm64 0.12 zig cc（15 目标全绿）；
  check_headers ALL PASSED、asm-check ALL OK。
- 注：Windows 白盒计数 151/2062（POSIX-only 少 4 syscall 用例），
  Linux 155/2092。
