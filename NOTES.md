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
