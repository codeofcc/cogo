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
