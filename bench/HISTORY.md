# 非功能基准历史数据（纵向对比台账）

用途：cogo 每轮改库后重跑追加新区块，与历史区块对比看性能走势；横向对照组 = Go。
复测方法：本文件底部「复现步骤」。口径变更必须新开列并注明，禁止静默改口径。

## 环境指纹

| 项 | 值 |
|---|---|
| 机器 | i7-8750H 12 核（Linux 7.0.0-44-generic, Ubuntu 26.04） |
| cogo 编译 | clang -std=c11 -O2（本地默认栈 1MB，asm x86_64 sysv） |
| Go 对照 | go1.23.4 linux/amd64（~/tools/go，GC 默认参数） |
| 日期 | 2026-12-10 |

## 区块 1 — 2026-12-10 · cogo @ 3f9551c（m14d 后）

### 切换速度（ns/次，3 轮中位）

| 形态 | cogo | go1.23.4 | cogo/go |
|---|---|---|---|
| self-yield（200k 次队列往返） | 241（240–353） | 174（144–227） | 1.4× |
| ping-pong（2×100k 次交替） | 382（362–403） | 251（250–254） | 1.5× |
| suspend/wake 跨线程（20k 往返） | 6430（6353–6508） | 253¹ | ~25×¹ |

¹ **口径不同**：cogo 形态 = 独立 OS 线程自旋 waker + token 唤醒（真跨线程，futex/系统调用级）；
go 形态 = 同进程 channel send/recv（main goroutine 阻塞 send，被唤醒者可能同 P 直接交接，无系统调用）。
此行只能说明「cogo 跨线程唤醒」与「go 同线程 channel 交接」的成本差，**不可直接判优**。
后续可补：go 用 LockOSThread 独立线程发值的严格等形变体。

### 并发迁移（8 协程 × 100k yield @ 4 worker/4 P，ns/yield，3 轮中位）

| cogo | go | cogo/go |
|---|---|---|
| 381（377–438） | 167（160–176） | 2.3× |

### 内存（100k 驻留协程，各持 64B 私有状态 + 一次唤醒，RSS 直读 /proc/self/status）

| 配置 | 每协程 RSS | 虚拟/协程 | 备注 |
|---|---|---|---|
| go（栈 2KB 起步可增长） | **2818 B** | 3 KB | 基准口径 |
| cogo 栈 4KB | 4293 B | 4 KB | 最小栈档（最小 4096） |
| cogo 栈 16KB | 4455 B | 16 KB | 推荐档 |
| cogo 栈 64KB | 4454 B | 64 KB | RSS 与 16KB 几乎同（触页少） |
| cogo 默认 1MB | 9708 B | 1 MB | RSS=栈触页 ~5KB + 任务结构；虚拟 1MB/协程 |

要点：cogo 驻留 RSS 由「栈触页数」主导，4KB/16KB/64KB 档 RSS 几乎不变（~4.3–4.5KB/协程）；
1MB 档 RSS 也只 9.7KB（虚拟保留大但提交小）。go 每 goroutine 2.8KB（含 runtime 元数据）。
cogo 16KB 档 RSS ≈ go 的 1.6×；4KB 档 ≈ 1.5×。

### spawn 吞吐（100k 协程创建）

go: 582 / 525 ms（~5.5μs/个）。cogo 未单测（spawn 混在 mem 基准里，待补独立计时）。

## 复现步骤

```bash
# cogo 侧（~/projects/cogo）
clang -std=c11 -O2 -Iinclude -o /tmp/b_switch tests/bench_switch.c \
  src/cogo/{context,scheduler,sync,chan,spsc,timer,netio}.c \
  src/cogo/asm/{make,jump}_x86_64_sysv_elf_gas.S -lpthread -ldl
# 同法编 bench_conc.c -> /tmp/b_conc、bench_mem.c -> /tmp/b_mem
/tmp/b_switch && /tmp/b_conc && /tmp/b_mem 4 && /tmp/b_mem 16 && /tmp/b_mem 64 && /tmp/b_mem 0

# go 侧（~/projects/cogo/bench/go，go 在 ~/tools/go/bin）
cd bench/go && go build -o switch_bench switch_bench.go && go build -o conc_bench conc_bench.go && go build -o mem_bench mem_bench.go
./switch_bench && ./conc_bench && ./mem_bench
```

## 追加规范

新区块模板：`## 区块 N — 日期 · cogo @ <commit>（简述改动）`，同表结构；口径改了就新开列并在备注注明。
