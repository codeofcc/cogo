# 非功能基准历史数据（纵向对比台账）

用途：cogo 每轮改库后重跑追加新区块，与历史区块对比看性能走势；横向对照组 = Go。
复测方法：本文件底部「复现步骤」。口径变更必须新开列并注明，禁止静默改口径。

## 环境指纹

| 项 | 值 |
|---|---|
| 机器 | i7-8750H 12 核（Linux 7.0.0-44-generic, Ubuntu 26.04） |
| cogo 编译 | clang -std=c11 -O2（本地默认栈 1MB，asm x86_64 sysv） |
| Go 对照 | **go1.27.5** linux/amd64（~/tools/go，GC 默认参数；当前最新 stable） |
| 日期 | 2026-12-10 |

> 版本选择教训：首轮误装 go1.23.4（凭记忆写的版本号，未查 go.dev；该版已 EOL）。
> 1.27.5 重跑后 ping-pong 快 32%（251→171ns）、suspend/wake 快 34%（253→168ns）、
> self-yield 快 9%，但 conc 慢 20%（167→202ns）——**Go 版本对基准数字影响显著，
> 纵向对比必须锁定同版本**。1.23.4 数字见脚注²。

## 区块 1 — 2026-12-10 · cogo @ 3f9551c（m14d 后）

### 切换速度（ns/次，3 轮中位，go1.27.5）

| 形态 | cogo | go1.27.5 | cogo/go |
|---|---|---|---|
| self-yield（200k 次队列往返） | 241（240–353） | 158（157–161） | 1.5× |
| ping-pong（2×100k 次交替） | 382（362–403） | 171（169–178） | 2.2× |
| suspend/wake 跨线程（20k 往返） | 6430（6353–6508） | 168¹（165–173） | ~38×¹ |

¹ **口径不同**：cogo 形态 = 独立 OS 线程自旋 waker + token 唤醒（真跨线程，futex/系统调用级）；
go 形态 = 同进程 channel send/recv（main goroutine 阻塞 send，被唤醒者可能同 P 直接交接，无系统调用）。
此行只能说明「cogo 跨线程唤醒」与「go 同线程 channel 交接」的成本差，**不可直接判优**。
后续可补：go 用 LockOSThread 独立线程发值的严格等形变体。

### 并发迁移（8 协程 × 100k yield @ 4 worker/4 P，ns/yield，3 轮中位）

| cogo | go1.27.5 | cogo/go |
|---|---|---|
| 381（377–438） | 202（195–210） | 1.9× |

### 内存（100k 驻留协程，各持 64B 私有状态 + 一次唤醒，RSS 直读 /proc/self/status）

| 配置 | 每协程 RSS | 虚拟/协程 | 备注 |
|---|---|---|---|
| go1.27.5（栈 2KB 起步可增长） | **2891 B** | 3 KB | 基准口径 |
| cogo 栈 4KB | 4293 B | 4 KB | 最小栈档（最小 4096） |
| cogo 栈 16KB | 4455 B | 16 KB | 推荐档 |
| cogo 栈 64KB | 4454 B | 64 KB | RSS 与 16KB 几乎同（触页少） |
| cogo 默认 1MB | 9708 B | 1 MB | RSS=栈触页 ~5KB + 任务结构；虚拟 1MB/协程 |

要点：cogo 驻留 RSS 由「栈触页数」主导，4KB/16KB/64KB 档 RSS 几乎不变（~4.3–4.5KB/协程）；
1MB 档 RSS 也只 9.7KB（虚拟保留大但提交小）。go1.27.5 每 goroutine 2.9KB（含 runtime 元数据）。
cogo 16KB 档 RSS ≈ go 的 1.5×；4KB 档 ≈ 1.5×。

### spawn 吞吐（100k 协程创建）

go1.27.5: 506 / 494 ms（~5.0μs/个）。cogo 未单测（spawn 混在 mem 基准里，待补独立计时）。

² go1.23.4 首轮数字（已废弃，仅存版本敏感度对照）：self-yield 174、ping-pong 251、
suspend/wake 253、conc 167、mem 2818 B/goro、spawn 5.5μs/个。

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

## 区块 2 — 2026-12-10 · cogo @ 5bd73f6（全接口矩阵，17 形态）

环境指纹：同区块 1（i7-8750H / clang -O2 / go1.27.5）。cogo 侧 `tests/bench_api.c`，
Go 侧 `bench/go/api_bench.go`，子命令一一对应，每形态独立进程，3 轮取中位（区间=min–max）。
cogo_start(2,0)（2 worker）；Go GOMAXPROCS 默认。

### 全接口矩阵（ns/op，越小越好）

| 形态 | cogo 中位（3轮） | go1.27.5 中位 | 更快 | 倍数 | 等形性备注 |
|---|---|---|---|---|---|
| spawn（默认 1MB 栈 ×100k） | 4741（4310–5576） | 236（234–239） | **go ▲** | go 快 20.1× | go 无栈控制；cogo 4KB 档见下行 |
| spawn4k（4KB 栈 ×100k） | 1384（1300–2483） | N/A | — | — | cogo 专项：栈分配是 spawn 大头 |
| cls set/get | 2.3 | N/A | — | — | Go 无协程本地存储 |
| mutex 无争用 lock/unlock | 82.9 | 13.0 | **go ▲** | go 快 6.4× | |
| mutex_cont 8×125k 争用 | 569（563–597） | 63.5（50–64） | **go ▲** | go 快 9.0× | 争用均走各自调度器 park |
| cond 交替 ×50k | 731（711–735） | 37.5（35–38） | **go ▲** | go 快 19.5×¹ | ¹Go Cond.Wait 有 notify 计数快速路径，Signal 先入账则 Wait 不真 park；cogo cond_wait 必真 park |
| wg add/done/wait ×12500 轮 | 556（530–564） | 1431（1272–1612） | **cogo ▲** | cogo 快 2.6× | 双侧同形：8 常驻 worker + round 轮换 |
| once 快路径 ×1M | 18.6 | 0.5 | **go ▲** | go 快 35× | 双侧均为已初始化快路径 |
| chan_rdv cap=0 SPSC ×100k | 506（496–508） | 182（181–185） | **go ▲** | go 快 2.8× | rendezvous 每消息一次交接 |
| chan1 cap=1 SPSC ×100k | 388（379–389） | 146（136–150） | **go ▲** | go 快 2.7× | |
| chan64 cap=64 流水 ×1M | 124（122–128） | 48.8（48–53） | **go ▲** | go 快 2.5× | |
| chan_try 满 cap-1 try ×1M | 20.2（19.9–20.3） | 4.3（3.7–4.3） | **go ▲** | go 快 4.7× | Go=select/default |
| spsc ring ×10M | 28.3（23–32） | 56.3（55–57） | **cogo ▲** | cogo 快 2.0× | 不等形：cogo 无锁 ring vs Go buffered chan(1024)——Go 无公开无锁 ring |
| timer_arm ×10k | 86.3（86–87） | 282（279–286） | **cogo ▲** | cogo 快 3.3× | cogo timer_after vs time.NewTimer |
| pacer tick（interval=0）×1M | 2.4 | N/A | — | — | Go Ticker 0 间隔非法 |
| netio pipe 1B echo ×100k | 842（830–967） | 876（846–879） | ≈打平 | 0.96× | 双侧均「syscall→EAGAIN→park」内建；1 park/轮 |
| deadline new+reset+cancel+free ×100k | 1536（1530–1556） | 469（466–476） | **go ▲** | go 快 3.3×² | ²口径：cogo=4 op 显式生命周期；Go=WithTimeout+cancel 2 op，free 由 GC 代劳。按 op 折算 cogo 384 vs Go 235 ≈1.6× |

### 要点

- **netio 打平（0.96×）是本轮最重要结论**：fd_wait/reactor 的「syscall 先行、
  EAGAIN 才 park」快路径有效。首测曾得 113μs/轮——那是我基准自身的形态错误
  （手动 fd_wait_readable 与 net_read 内建等待重复 park，每轮 2 次 reactor 往返），
  修正后 842ns。教训：**基准必须用库的惯用路径，不得叠加手动等待**。
- cogo 显著占优：wg（2.6×）、spsc（2.0×）、timer_arm（3.3×）、netio（持平 0.96×）。
- cogo 显著落后：spawn 20×（默认 1MB 栈 malloc+触页；4KB 档 1384ns 收窄到 5.9×），
  sync 族 mutex/cond/once（6–35×，cogo 走调度器 park 与完整锁语义），chan 全档 2.5–2.8×，
  chan_try 4.7×。
- cls（2.3ns）/pacer（2.4ns）为纯本地操作，Go 无对应物，仅留 cogo 纵向基线。
- 全部 17 形态子命令同构入 `tests/bench_api.c` + `bench/go/api_bench.go`，改动功能后
  重跑同命令即可复测。

### 复现步骤（区块 2）

```bash
# cogo
clang -std=c11 -O2 -Iinclude -Isrc -o /tmp/b_api tests/bench_api.c \
  src/cogo/{context,scheduler,sync,chan,spsc,timer,netio}.c \
  src/cogo/asm/{make,jump}_x86_64_sysv_elf_gas.S -lpthread -ldl
for m in spawn spawn4k cls mutex mutex_cont cond wg once chan_rdv chan1 chan64 \
         chan_try spsc timer pacer netio deadline; do /tmp/b_api $m; done

# go
cd bench/go && go build -o api_bench api_bench.go
for m in spawn spawn4k cls mutex mutex_cont cond wg once chan_rdv chan1 chan64 \
         chan_try spsc timer pacer netio deadline; do ./api_bench $m; done
```

## 追加规范

新区块模板：`## 区块 N — 日期 · cogo @ <commit>（简述改动）`，同表结构；口径改了就新开列并在备注注明。
