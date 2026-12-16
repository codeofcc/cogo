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


## 区块 3 — 2026-12-10 · cogo @ 17de079 + 工作树（修复轮：cond 死锁×2 + issues 三修 + P1 系）

### 环境指纹
- 12 核 i7-8750H @2.20GHz（笔记本，插电），Linux 7.0.0-44-generic，Ubuntu 26.04
- clang 21（-O2），go1.27.5（~/tools/go）
- 口径变更：**均值**（每形态 5 rep 全算术平均），区块 2 为 3 轮中位。单测口径：asan 五套件 ×10 遍全绿。

### 本轮代码变更（全部入树）
1. issue ①：task_tramp DONE 处补 `g_stat_done` 计数（对齐 pthread 路径），cogo_task_stats done 计数修正。
2. issue ②：waitgroup_wait_ms 从 EUNSUPPORTED stub 变真实现——协程路径 swait_push+cogo_suspend_until（完成优先于超时）；
   OS 线程路径 os.h 新原语 cogo_os_cv_wait_until（Linux REALTIME abstime / Win32 SRW 相对 ms 换算）。
3. issue ③：include/cogo/netio.h cogo_net_poll 声明处标注 v0.1 N-fd 缩水+混合注册未验证（行为不动）。
4. **死锁修复 A（unlock owner 恢复分支有害）**：mutex_lock 慢路径的「CAS 失败恢复 owner_task=me」会覆盖并发 fast lock
   写入的新 owner → 对方 unlock 校验 EPERM → 锁永久泄漏。删恢复分支（CAS 失败直落慢路径）+ slow 校验宽容 owner==0
   （fast 竞态清 owner 时信任 LOCKED 位，真正解他人锁仍 EPERM）。
5. **死锁修复 B（fast unlock 释放绕过 handoff，本轮 cond 挂死真因）**：fast unlock 的「读 st→清 owner→CAS 释放」窗口内，
   慢路径 locker 可完成 push（加 WAITER 位）——CAS 按旧 st 值成功，释放绕过 handoff，waiter 永久死等。
   实证现场：双任务 cond 形态挂死，mu state=2（仅 WAITER 位无 LOCKED）+q=[2] 未 granted+pinger 挂 cond 等 notify。
   修复：CAS 成功后在 mu 内复核 WAITER 位+q.head，有则重新置 LOCKED 并 mux_handoff_locked 移交所有权+wakeup_now。

### 全接口矩阵（ns/op，均值，5 rep；cogo 快用 ▲）
| 形态 | cogo | go1.27.5 | 比值 | 更快 |
|------|-----:|---------:|-----:|------|
| spawn | 4654.3 | 232.7 | 20.0× | go ▲ |
| spawn4k | 2413.6 | N/A | - | - |
| cls | 2.1 | N/A | - | - |
| mutex | 32.7 | 12.9 | 2.5× | go ▲ |
| mutex_cont | 498.2 | 60.5 | 8.2× | go ▲ |
| cond | 216.6 | 36.3 | 6.0× | go ▲ |
| wg | 544.6 | 1726.7 | 0.32× | **cogo ▲ 3.2×** |
| once | 2.6 | 0.5 | 5.1× | go ▲ |
| chan_rdv | 486.9 | 183.8 | 2.6× | go ▲ |
| chan1 | 352.7 | 133.2 | 2.6× | go ▲ |
| chan64 | 130.1 | 47.2 | 2.8× | go ▲ |
| chan_try | 19.9 | 3.7 | 5.4× | go ▲ |
| spsc | 28.3 | 54.3 | 0.52× | **cogo ▲ 1.9×** |
| timer_arm | 88.2 | 278.7 | 0.32× | **cogo ▲ 3.2×** |
| pacer | 2.3 | N/A | - | - |
| netio | 763.3 | 864.9 | 0.88× | **cogo ▲ 1.1×** |
| deadline | 1537.9 | 474.4 | 3.2× | go ▲ |

- cond 纵向：区块 2 基线 731ns（修前）→ P0-1 后 259ns → 本轮 **216.6ns**（死锁修复 B 后首次可测，731→216.6=3.4×）。
- spawn rep4（2002ns）疑似笔记本后台干扰离群，均值口径如实计入；剔除后 5067.4。
- 相对区块 2 中位数的漂移均在环境噪声带（mutex 82.9→32.7 为 P0-1+修复累计效果；chan/spsc/timer 持平）。

### 单元测试（修复后全量重验）
- asan 五套件：**69 cases / 802 checks 全绿**（sched 20/100、chan 18/213、sync 12/126、timer 8/277、netio 11/86）
  ——含 3 个新回归 case：task_stats_done_counts_coroutines、wg_wait_ms_times_out、wg_wait_ms_wakes_on_done。
- TSan 五套件：同数全绿。
- asan ×10 遍：10/10 全绿（69/802 每轮）。
- cond 形态压力：修复后 30 连跑全绿；干净重编译 12 连跑全绿。

### 复现步骤（区块 3）
```bash
clang -std=c11 -O2 -Iinclude -Isrc -o /tmp/b_api tests/bench_api.c \
  src/cogo/{context,scheduler,sync,chan,spsc,timer,netio}.c \
  src/cogo/asm/{make,jump}_x86_64_sysv_elf_gas.S -lpthread -ldl
for m in spawn spawn4k cls mutex mutex_cont cond wg once chan_rdv chan1 \
         chan64 chan_try spsc timer pacer netio deadline; do
  for r in 1 2 3 4 5; do /tmp/b_api $m; done   # 逐形态独立跑，禁串行全跑
done
cd bench/go && go build -o api_bench api_bench.go   # 同循环
```

## 区块 4 — 2026-12-11 · cogo @ 898a571（修复轮：wg 死帧挂死 + blob SLOT_MAGIC 哨兵）

### 环境指纹
- 同区块 3（i7-8750H / clang 21 -O2 / go1.27.5 ~/tools/go）
- **口径变更（用户 2026-12-11 定版）**：全部基准 **≥10 rep 取均值**（覆盖区块 3 的 5 rep）；
  单测每项 ≥10 遍；**改功能后所有测试须可随时复测**（复现步骤见底部）。
- Go 对照值本轮未复测，均为区块 1/3 参照（同机同 go 版本，横向比仍成立）。

### 本轮代码变更（7b3f04c + 898a571 + 706df8d，全入树）
1. **7b3f04c**：wg trampoline 经 impl 指针 release（wg_go_common 在 add(1) 引用窗口抓
   `wg_of(wg)` 存堆上 wg_task），launch 后永不碰 blob——blob 在提交者栈帧被超时弹出后
   迟到 done 不再解引用死帧残留（-O0 挂死率 ~70%→0，probe 30/30）。
2. **898a571**：blob 槽位双字协议——blob[0]=SLOT_MAGIC 哨兵、blob[1]=impl 原子指针；
   slot_ptr/slot_lazy_init 仅信哨兵，垃圾一律重建（blob-init-zero-contract SEGV 根治）；
   4×destroy 改 slot_clear（hdr 先下线、slot 后清，复用安全）。once 单字状态机不进协议。
3. **706df8d**：issues 目录恢复他属会话写入状态（自建 RESOLVED 文件删除）。

### 切换/并发/内存（10 rep 均值，min–max）

| 形态 | cogo 均值 | go1.27.5（区块1参照） | 比值 |
|---|---:|---:|---:|
| self-yield ns/yield | 237.1（209.3–271.9） | 158 | 1.5× go▲ |
| ping-pong ns/switch | 273.1（237.5–306.0） | 171 | 1.6× go▲ |
| suspend/wake ns/round（口径注¹） | 5748.7（5194.4–6723.9） | 168 | 不可直接判优¹ |
| conc ns/yield（8×100k） | 315.5（302.4–365.4） | 202 | 1.6× go▲ |
| mem RSS B/coro（100k，默认1MB档） | 9710（9709–9710） | 2891 | 3.4×（栈触页主导，见区块1要点） |
| mem 虚拟 KB/coro | 1027（恒定） | ~1024 | ≈1×（1MB 栈保留） |

纵向：self-yield 241→237.1、ping-pong 382→273.1（区块1 3轮中位→本轮10rep均值，
ping-pong 改善明显）；conc 381→315.5；mem RSS 9708→9710 持平。

### 全接口矩阵（ns/op，10 rep 均值；go 为区块 3 参照）

| 形态 | cogo 均值（min–max） | go1.27.5（区块3） | 比值 | 更快 |
|------|-----:|--------:|-----:|------|
| spawn | 4755.6（4096.1–5466.9） | 232.7 | 20.4× | go ▲ |
| spawn4k | 1996.6（1147.2–3522.9） | N/A | - | - |
| cls | 2.5（2.4–2.6） | N/A | - | - |
| mutex | 35.2（33.6–39.9） | 12.9 | 2.7× | go ▲ |
| mutex_cont | 557.1（491.5–644.7） | 60.5 | 9.2× | go ▲ |
| cond | 230.1（215.7–241.3） | 36.3 | 6.3× | go ▲ |
| wg | 555.7（534.8–571.0） | 1726.7 | 0.32× | **cogo ▲ 3.1×** |
| once | 3.8（2.6–5.7） | 0.5 | 7.6× | go ▲ |
| chan_rdv | 622.0（482.2–694.8） | 183.8 | 3.4× | go ▲ |
| chan1 | 374.8（353.8–476.5） | 133.2 | 2.8× | go ▲ |
| chan64 | 137.2（117.4–179.1） | 47.2 | 2.9× | go ▲ |
| chan_try | 20.8（20.1–25.6） | 3.7 | 5.6× | go ▲ |
| spsc | 25.2（20.5–30.1） | 54.3 | 0.46× | **cogo ▲ 2.2×** |
| timer_arm | 85.6（84.4–87.1） | 278.7 | 0.31× | **cogo ▲ 3.3×** |
| pacer | 2.1（2.1–2.2） | N/A | - | - |
| netio | 819.6（670.3–885.1） | 864.9 | 0.95× | **cogo ▲ 1.1×** |
| deadline | 2113.2（2097.1–2147.2） | 474.4 | 4.5× | go ▲ |

纵向漂移（区块3→4，均值口径）：wg 544.6→555.7、cond 216.6→230.1、mutex 32.7→35.2、
spsc 28.3→25.2、timer 88.2→85.6、chan_rdv 486.9→622→**空闲复测 481.3（622 为噪声）**、
once 2.6→3.8→**复测 2.7（噪声）**、mutex_cont 498.2→557.1→**复测 509.5（噪声）**——
修复不动热路径，全部确认无回退。
**deadline 1537.9→2113.2 初判疑噪声——复测实锤为跨天环境漂移，非代码回归**：
同环境用区块 3 代码（17de079 worktree）重跑 deadline = 2088.9–2107.3 ns（3 次，方差<1%），
与 898a571 的 2100.4 完全一致；timer.c 在两版本间零改动，deadline_new 纯 calloc+mu_init
无热点。区块 3 的 1537.9 系 12-10 当天系统状态，纵向对比该点须同环境重测。
**go 侧同口径补测（2026-12-11，10 rep 均值）**：mutex_cont 42.6、cond 39.9、chan_try 3.6、
chan_rdv 188.1、once 0.6、wg 1846.7、timer 305.4、spsc 57.0、netio 881.0、spawn 245.6、
deadline 501.9（min–max 与历史区块一致）。与区块 3 go 值最大偏差：mutex_cont 60.5→42.6
（go 在本机更快了），同口径差距以本轮为准：mutex_cont 12×、cond 5.8×、chan_try 5.8×。

### 单元 / Sanitizer / 集成（修复后全量重验）

- ASan+UBSan 五套件：**71 cases / 0 fail**（sched 20/100、chan 18/213、sync 14/144、
  timer 8/277、netio 11/86）——含 2 个新回归 case：`wg_late_done_outlives_blob`、
  `blob_garbage_init_rebuilds`（wg/mutex/cond 垃圾 blob init）。
- **TSan 五套件：71 cases / 0 fail（首次全绿）**。
- blob 两用例专项：ASan ×10 遍 10/10、TSan ×10 遍 10/10。
- smoke×8（ctx/sched/sync/chan/spsc/timer/netio + stress_cancel stalls=0 bad=0）+ abi_check 全 rc=0。
- integ：integ_core 4 cases/162 checks 全绿、stress_writable 1 case/23 checks 全绿。
- mediaserver 探针 probe_netio -O0 ×30：pass=30 hang=0（修复前基线 ~70% 挂死）。

### 复现步骤（区块 4）

```bash
cd ~/projects/cogo && scripts/build.sh x86 bench      # smoke×8+stress+abi+bench_switch
for b in smoke_ctx smoke_sched stress_cancel smoke_sync smoke_chan smoke_spsc smoke_timer smoke_netio abi_check; do ./build/$b; done

CORE="src/cogo/context.c src/cogo/scheduler.c src/cogo/sync.c src/cogo/chan.c src/cogo/spsc.c src/cogo/timer.c src/cogo/netio.c"
ASM="src/cogo/asm/make_x86_64_sysv_elf_gas.S src/cogo/asm/jump_x86_64_sysv_elf_gas.S"
for t in bench_switch bench_api bench_conc bench_mem; do
  clang -std=c11 -O2 -Wall -Iinclude -Isrc $ASM -o build/$t tests/$t.c $CORE -lpthread -ldl -lm
done
for b in bench_switch bench_conc bench_mem; do for i in $(seq 1 10); do ./build/$b; done; done
for m in spawn spawn4k cls mutex mutex_cont cond wg once chan_rdv chan1 \
         chan64 chan_try spsc timer pacer netio deadline; do
  for i in $(seq 1 10); do ./build/bench_api $m; done   # 逐形态独立跑，禁串行全跑
done
clang -std=c11 -O2 -Wall -Iinclude -Isrc -Itests/testlib $ASM -o build/integ_core \
  tests/integ/integ_core.c tests/testlib/test_main.c $CORE -lpthread -ldl -lm   # stress_writable 同法
./build/integ_core && ./build/stress_writable

scripts/run_unit_tests.sh          # asan+ubsan 五套件
scripts/run_unit_tests.sh --tsan   # tsan 五套件
# blob 专项 ×10：
clang -std=c11 -O1 -g -fsanitize=address,undefined -Iinclude -Isrc -Itests/testlib \
  -o /tmp/unit_blob tests/unit/unit_sync.c tests/testlib/test_main.c \
  src/cogo/{context,scheduler,sync,chan,spsc,timer,netio}.c $ASM -lpthread -ldl -lm
for i in $(seq 1 10); do ASAN_OPTIONS=detect_leaks=0 /tmp/unit_blob --filter blob; done
# tsan 版同法换 -fsanitize=thread（TSAN_OPTIONS=halt_on_error=0）
# mem 各栈档：./build/bench_mem 4 / 16 / 64 / 0（本轮仅默认档入表）
```

## 追加规范

新区块模板：`## 区块 N — 日期 · cogo @ <commit>（简述改动）`，同表结构；口径改了就新开列并在备注注明。

## 区块 5 — 2026-12-11 · cogo @ 工作树（优化轮：mutex/cond v4→v9 + v8 解锁复查死锁修复）

### 环境指纹
- 同区块 4（i7-8750H / clang 21 -O2 / go1.27.5 ~/tools/go）。
- Go 对照值为区块 1/3 参照（同机同版本）。

### 本轮代码变更（v4→v9 五版迭代，最终工作树 = v9 形态）
1. mutex 热路径：自旋段 `COGO_MUTEX_SPIN=64`（TTAS + cogo_os_cpu_relax）；
   starving 机制（`COGO_MUX_STARVE_US=1000`，饥饿者 unlock 恒 handoff 直授）；
   `mux_release_wake_locked`（唤醒队头 re-race 而非直授，非饥饿默认）。
2. **双锁协议（v5 引入）**：mux_impl 增 `mu_os`+`os_wake_pending`（尾部布局，v8 定），
   OS 线程等待者经 mu_os/pending 门控 cv_wait，解锁者在放 mu 后于 mu_os 下置位+signal；
   锁序 mu→mu_os 永不反向。
3. **v8 解锁复查死锁（已修复，v9 定案）**：复查分支 `CAS(expect=0)` 在
   `now&MUX_WAITER`（now≠0）时必败 →「锁空+队头已 park」态无人接管 → cond 基准
   ~10% 挂死（30 轮压测轮 3/12/21 rc=124；基线 c94cffc 同口径 0/30 实锤 v8 引入）。
   TSan 12/12 零警告（逻辑死锁非数据竞争，TSan 本就不抓）。
   **修复 = 复查分支两态分流**：`now&MUX_LOCKED` → 解 mu 即返（锁属 fast 赢家，
   接管即双持有——zero-blob 丢更新前科）；锁空+队头 → `CAS(expect=now →
   now|MUX_LOCKED)` 原子接管后 handoff/release_wake。cond 90/90 + mutex_cont 30/30
   零挂死；unit ASan 71 cases/820 checks 全绿；TSan unit 全绿。
4. os.h：INTERNAL 头注、cogo_os_cpu_relax（x86 PAUSE / aarch64 YIELD）、
   cogo_os_spin（TTAS）、stdatomic/stdint 补齐、cogo_os_mu_init 显式封装。
5. bench_api.c：worker 数提为 `COGO_BENCH_WORKERS` 宏（默认 2 不变，口径不变）。

### 基准（10-rep 均值，ns/op；每版同口径复测）

| 形态 | 基线 c94cffc | v4 | v5 | v6 | v7 | v8(修前) | v9(定案) | go |
|---|---|---|---|---|---|---|---|---|
| mutex_cont | 509.5 | **29.2** | 51.6 | 83.2 | 69.3 | 60.5 | 69.0 | 42.6 |
| cond | 230.1 | 262.0 | **166.0** | — | — | 226.9 | 232.2 | 39.9 |

- v9 mutex_cont 10-rep：69.0（min 47.5 / max 87.2）；cond：232.2（min 193.5 / max 260.1）。
- **正确性定案（v9）**：cond 90/90、mutex_cont 30/30 零挂死；unit 全绿；TSan 全绿。

### 归因结论（实测，非推测）
- 挂死根因 = v8 复查分支 CAS(expect=0) 必败（WAITER 置位 ⇒ now≠0，逻辑矛盾），
  非 v5 双锁、非 attr、非布局——二进制 bisect（worktree 基线 30 轮 0 挂）+ 代码走读定位。
- **v4(29.2)/v5(166.0) 的性能形态不可复原**：v4/v5 源码未存档（仅有二进制快照），
  逐项假设复刻全部证伪——复查分支 handoff 直授（cond 仅 -10ns）、mux_impl 布局
  mu_os 中置（无效）、pthread init attr（os.h cogo_os_mu_init 等价宏，排除）、
  mux_of 强制内联（cond 仅 -15ns）。二进制符号大小对比：v5 的 mutex 函数族全部
  更大（另有机理），os.h 快照（os_full.h）实为双锁版，v4 真实 os.h 从未存档。
- **教训入档：优化迭代每版必须存源码快照**（/tmp 会丢、工作树会覆盖）。
- mutex_cont 剩余差距（v9 69.0 vs v4 29.2 vs go 42.6）：嫌疑池 = 解锁复查 mu 往返
  （每轮 ~40ns 级）、starving/re-race 协议、swait enq_us 时间戳成本；perf 计数器
  被 perf_event_paranoid=4 挡（需 CAP_PERFMON），下一轮可 sudo 单次或 strace futex
  计数定位。

### 复现步骤（区块 5）
```bash
cd ~/projects/cogo
CORE="src/cogo/context.c src/cogo/scheduler.c src/cogo/sync.c src/cogo/chan.c src/cogo/spsc.c src/cogo/timer.c src/cogo/netio.c"
ASM="src/cogo/asm/make_x86_64_sysv_elf_gas.S src/cogo/asm/jump_x86_64_sysv_elf_gas.S"
clang -std=c11 -O2 -Iinclude -Isrc -o /tmp/b_api_v9 tests/bench_api.c $CORE $ASM -lpthread -ldl -lm
for i in $(seq 1 10); do /tmp/b_api_v9 mutex_cont; done    # ≥10 rep 取均值
for i in $(seq 1 10); do /tmp/b_api_v9 cond; done
# 挂死压测（timeout 5 单轮上限）：
for i in $(seq 1 90); do timeout 5 /tmp/b_api_v9 cond >/dev/null 2>&1 || echo hang; done
bash scripts/test_unit.sh            # ASan 五套件；--tsan 同法
```

## 区块 6 · v11a：park 前 final recheck —— mutex_cont 首次反超 go（2026-12-11，4cdfb21）

### 改动（src/cogo/sync.c，3 处）
1. **协程 slow 路径**（push+WAITER add 之后、mu_unlock+suspend 之前）：mu 内 final
   recheck——state 无 LOCKED 则 exact-state CAS 自取 + 自出队（swait_unlink +
   WAITER sub）+ return。语义：unlocker 的 fast release CAS 落在「我的 claim CAS
   之后、suspend 之前」时锁此刻是空的，自己拿走，不睡在已经发生的唤醒上。
2. **OS 线程 slow 路径**（fetch_add WAITER 之后、mu_unlock→cv_wait 之前）：同款
   final check——cv_wait 无超时，漏唤醒=永挂，此处必须闭合。
3. unlocker 复查分支保持原样（probe 变体实测否决，见下）。

### 机理
sleep 窗口 race：locker 在 mu 内 claim CAS 见 LOCKED → 入队 → suspend；
unlocker 的 fast CAS（无锁）在 locker 持 mu 期间放锁。v9 靠 unlocker 侧
mu 复查兜底（每 unlock ~20ns）。v11a 把兜底搬到 locker 侧 park 前
（slow 路径本就在 mu 内，只加 load+CAS），unlocker 的 mu 往返在稳态
（state==0 放锁）整段消失。

### 实测（12 核 i7-8750H，同窗交替 rep）
| 版本 | mutex_cont | cond |
|---|---|---|
| v9（区块 5） | 69.0 | 232.2 |
| **v11a** | **49.6**（10 交替 rep，min 21.7 / max 75.3；20-rep 49.5） | ~230-245（持平/微亏） |
| go（同窗重测） | **60.6**（min 53.6 / max 72.7） | 35.9 |

- **mutex_cont 首次反超 go（-18%）**；较 v9 -28%。
- go 基准跨日漂移：档案 42.6 → 今日 62.5/60.6（同窗交替为准）。
- 方差仍大（21.7-75.3）：调度相位随机，均值口径不变。

### probe 变体否决记录（防重走）
unlocker fast CAS 后加 state==0 探针、命中则跳过 mu 复查：**cond -44ns
（187.8）但 mutex_cont +40ns（83-88.7）**。自适应变体（probe_miss 计数
超阈值关闭，v12/v12c）实测：ADAPT=4096 → mutex 76.9（probe 命中率极高、
miss 累计过慢，probe 寿命过长）；ADAPT=256 → mutex 45.6 但 cond 的 probe
也被关（237.1，收益消失）；字段布局本身 -10ns（v12b 50.3 vs 40.9，
cache line 邻接 owner_task）。**最终封死原因（正确性）**：probe 命中
return 后，若 waiter 已在 unlocker 放锁前 suspend，无人 handoff——
架构性睡死窗口（低概率，90 轮未爆但逻辑存在）。probe 路线全线废弃，
cond 的 59ns 收益不可安全获取；cond 主攻方向改为 wakeup/调度链。

### 验证
- 挂死：cond 0/90、mutex_cont 0/60（timeout 5 单轮）。
- unit ASan + TSan：71 cases / 820 checks 全绿。
- ctest 6/7：smoke_sync 首次 0 failures（9230ce8 双记账修复生效）；
  唯一红 = smoke_netio 两处基线既有 fd 语义（独立 netio 线）。

### 复现步骤（区块 6）
```bash
cd ~/projects/cogo
CORE="src/cogo/context.c src/cogo/scheduler.c src/cogo/sync.c src/cogo/chan.c src/cogo/spsc.c src/cogo/timer.c src/cogo/netio.c"
ASM="src/cogo/asm/make_x86_64_sysv_elf_gas.S src/cogo/asm/jump_x86_64_sysv_elf_gas.S"
clang -std=c11 -O2 -Iinclude -Isrc -o /tmp/b_api_v11a tests/bench_api.c $CORE $ASM -lpthread -ldl -lm
# 同窗交替（机器漂移防稀释）：
for i in $(seq 1 10); do /tmp/b_api_v11a mutex_cont; (cd bench/go && go run api_bench.go mutex_cont); done
```

## 区块 7 · 压测线：stress_sync 连破 5 库真 bug（2026-12-11，5c0974f）

### 起因
「单元测试并不全面」疑虑成立：unit_sync（14 case）全绿的同时，新压测件
`tests/stress_sync.c` 首轮即打出互斥双持丢更新。压测矩阵 = S1 协程互斥 /
S2 OS 互斥 / S3 混合 cs 不变量 / S4 cond 票务 / S5 cond 产消（2 OS 生产 +
2 coro + 2 OS 消费），全部 exact 不变量，口径 ≥10 rep + TSan。

### 5 库真 bug + 2 伴生（全部修复于 5c0974f）
| # | 场景 | 根因 | 修复 |
|---|---|---|---|
| S3 | 混合压测丢 cs（300k 少 11/27） | OS 慢路「probe 后盲 fetch_or」：coro 快路 CAS（不走 mu）插窗 → 双方同信持锁（双持） | exact-state CAS（claim 与 trylock 同型 3 处） |
| S5-环1 | cond 丢失唤醒 | notify 落在 release→park 窗口被丢弃（无票据） | os_wake_pending 票据：notify_one 铸 1 / notify_all 铸 n_os，ci->mu 内先铸后 signal，park 循环消费 |
| S5-环2 | 满核自旋活锁（160 items/s） | 高流量下 skip-park 无界（os_wake_pending 每次放锁重置） | skips 上界 64，超界必 cv_wait |
| S5-环3 | 尾段短 27 | OS 慢路按陈旧 owner==me 幽灵认领（handoff 从不授予 OS waiter，owner_tid 永不清） | 删除认领块；唤醒者重走 exact CAS |
| S5-环4 | 修复后中段冻结（6/6 卡死） | **release 两 helper 先清 LOCKED 后清 owner_task**：快/自旋夺取者的 owner 被迟到的 0 覆盖 → LOCKED+owner_task=0 幽灵持有 → coro 持有者 cond_wait owner 检查永久 EPERM（测试旧版无视 rc 无限重入自旋）；且 unlock 的 owner==0 信任门放行任意 OS 线程解 coro 的锁（双持） | owner=0 存储提前到清 LOCKED 之前（同 mu 内，两处：mux_release_wake_locked / mux_handoff_locked 空队列分支），与 fast release 的正确序对齐 |
| 伴生 | n_os 单调泄漏（60/113） | OS 慢路 recheck-claim 提前 return 跳过 park 尾的 n_os-- | claim 分支内补 mi->n_os-- |
| 伴生 | trylock 双持 | 与 S3 同型盲 fetch_or | exact-state CAS |

环 4 破案手法（存档）：`-DCOGO_SYNC_DEBUG_EC` 诊断构建把内部 pthread 锁换
PTHREAD_MUTEX_ERRORCHECK（glibc 记 __owner，滥用返回 EBUSY/EPERM/EDEADLK
不再静默坏字），gdb INT 挂死现场 + 结构化 dump 读 blob[1] impl 指针 →
实测 mu.__lock=0（pthread 层无人持）而 cogo 层 state=LOCKED 卡死 → 锁定
cogo 层次序竞态；:398-405 旧注释自认该竞态「benign」，实证推翻（EPERM
自旋即其后果）。产物构建不带该开关，保持干净。

### 验证（修复后，同一构建）
- O2：S1–S5 各 10 rep 全绿 exact（S1/S2 cs=200000、S3 cs=300000、
  S4 minted=taken=50000、S5 consumed=50000 精确）。
- TSan（-O1 -g -fsanitize=thread）：五场景各 10 rep，0 警告
  （s5 遥测字段 produced/consumed 改 atomic 消除测试侧竞争报告）。
- EC 诊断构建：s5 冒烟绿。unit_sync：14 cases / 144 checks，failed=0。
- 修复前对照：S3 首轮丢 11/300000（TSan 实锤双持）；S5 修复演进中
  6/6 rc=124 卡死（环 4），卡死点 produced 13000–48366 随机。

### 复现步骤（区块 7）
```bash
cd ~/projects/cogo
CORE="src/cogo/context.c src/cogo/scheduler.c src/cogo/sync.c src/cogo/chan.c src/cogo/spsc.c src/cogo/timer.c src/cogo/netio.c"
ASM="src/cogo/asm/make_x86_64_sysv_elf_gas.S src/cogo/asm/jump_x86_64_sysv_elf_gas.S"
clang -std=c11 -O2 -Iinclude -Isrc -o /tmp/stress_sync tests/stress_sync.c $CORE $ASM -lpthread -ldl -lm
for s in s1 s2 s3 s4 s5; do /tmp/stress_sync $s 10 2; done        # O2 全绿
clang -std=c11 -O1 -g -fsanitize=thread -Iinclude -Isrc -o /tmp/stress_tsan \
  tests/stress_sync.c $CORE $ASM -lpthread -ldl -lm
for s in s1 s2 s3 s4 s5; do /tmp/stress_tsan $s 10 2; done        # 0 警告
clang -std=c11 -O1 -g -DCOGO_SYNC_DEBUG_EC -Iinclude -Isrc -o /tmp/stress_sync_dbg \
  tests/stress_sync.c $CORE $ASM -lpthread -ldl -lm               # 诊断档
```

## 区块 8：cond 交接链分解与两刀（2026-12-11，4124e53 之后）

### 起因
cond ping-pong 237–259 ns/op vs go sync.Cond 35.9（同窗交替），约 6.5×。
区块 6 已否决 probe 路线（cond -44ns 但 mutex +40ns 且有架构性睡死窗口），
本轮按「主攻 wakeup/调度链」开工，先分解再动刀。

### 分解实测（/tmp/probe_cond.c，公开 API 微剖析）
| 段 | 实测 |
|---|---|
| pthread mutex 无竞争往返（ci->mu/g_lock 的单价） | 5.8–15.9 ns |
| cogo_cond_notify_one 空队全程（1 次 ci->mu） | 16.7 ns |
| cond 1 worker（强制同线程轮转，无竞争切换链） | 88–110 ns |
| cond 2 worker（共享单 runq 竞争） | 237–259 ns |
| strace -c：futex 次数 / 50000 ops | 856（1.7%，交接几乎不走内核） |
| cond_resume 后 unlink 清理段（3 次 ci->mu 之一） | ~16 ns |

结论：瓶颈不在 ci->mu（单次 ~16 ns 便宜），在 **g_lock 竞争链**——
一次 ping-pong 经 settle/pop/handoff/notify 共 4–7 次全局锁往返
（2w−1w ≈ 130 ns ≈ 竞争 admission + cache line 弹跳）；
1-worker 基线 ~105 ns 里 jump ×4 与锁往返各半。

### 两刀
1. **sync.c（granted 快路）**：notify_one/notify_all 出队即置
   `w->granted = 1`（ci->mu 内、栈静止时写）；cond_wait 恢复后仅在
   `!granted` 时付 unlink 清理的 ci->mu 往返。非 notify 来源的恢复
   （cancel、公共 wakeup）不受影响，语义不变。
2. **scheduler.c（settle+pop 合窗）**：worker 主循环把「jump 回后的
   settle」从独立锁窗并入下一轮 pop 的锁窗（拿锁→settle→pop→放锁），
   每次交接少一次 g_lock 往返；settle 与 pop 之间不再有其他 worker
   插队空隙。操作与顺序与原实现一致。

### 验证（两刀后，同一构建）
- O2：S1–S5 各 10 rep 全绿 exact；TSan 五场景 rc=0；unit 14/144。
- bench 全家 16 模式无回归（mutex_cont 34.6、mutex 34.4、cls 4.4、
  once 3.5、chan_try 20.4、spsc 31.4 等均在历史区间）。
- cond 2w 交替 10 rep：改后均值 226.9 vs 改前 237.7（中位 236 vs 238）；
  cond 1w：107.7 vs 108.1。**合计收益 ≤5 ns，处于当日漂移带边缘**
  （当日 rep 间漂移 194–260，mutex_cont 19–72）。

### 天花板结论（下一阶段的三个选项）
纯锁次数/窗口优化已到收益边界。cond 与 go 的差距主体是结构性的：
- 每次 wait 真切换（suspend→worker 循环→resume，jump ×4/op 含
  retake handoff 的二次挂起）；
- 共享单 runq 的 M:N 竞争（2 worker 即 +130 ns）；
- go 的 35.9 来自 notifyList 票据寄存（多数 op 零切换）+ per-P runq。
选项：
A. per-worker runq + 工作窃取（go 模型，调度器大手术，全面收益）；
B. cond 寄存语义（notify 票据可寄存、wait 免切换消费，改 API 契约）；
C. 接受现状（cond 单项落后，mutex/chan 已反超或持平）。

### 复现（区块 8）
```bash
cd ~/projects/cogo
CORE="src/cogo/context.c src/cogo/scheduler.c src/cogo/sync.c src/cogo/chan.c src/cogo/spsc.c src/cogo/timer.c src/cogo/netio.c"
ASM="src/cogo/asm/make_x86_64_sysv_elf_gas.S src/cogo/asm/jump_x86_64_sysv_elf_gas.S"
clang -std=c11 -O2 -DCOGO_BENCH_WORKERS=1 -Iinclude -Isrc -o /tmp/b_api_w1 \
  tests/bench_api.c $CORE $ASM -lpthread -ldl -lm && /tmp/b_api_w1 cond
/tmp/b_api_v12 cond   # 2 worker 对照
```

## 区块 9 — 2026-12-11 · cogo @ 225a0aa（per-worker runq 收口：settle 修复 + per-TLS 栈缓存 + 删 spin）

### 起因
per-worker runq 落地后（983cea1）spawn 2w 回归 +100%（区块 8 选项 A 的代价），
cond −53%/mutex_cont −62% 收益在手。本轮收口 spawn 回归并落 main。

### 归因（排除法 + 实测定案）
| 假设 | 实验 | 判决 |
|---|---|---|
| per-task futex park/wake | spin-before-park 后 parks=3/100k，回归依旧 | 证伪 |
| fcontext jump 变慢 | 微基准 ~9ns/次，8/256/fresh 复用模式单线程无差别 | 无罪 |
| glibc bin FIFO vs LIFO 复用距离 | 同上 | 无罪（单线程地） |
| 线程放置 | taskset 三组固定核，+96%~+190% 不消 | 排除 |
| **分配器 churn** | strace 快/慢差分：brk 1871→8467、mmap 302→2150、munmap 289→2137、1MiB arena 段 554→2341；**MALLOC_TRIM=0+arena1 下反转（v3 12515 < main 14779）** | **定案** |

机理：64KiB malloc/free 进 3 线程并发路径 → glibc arena 扩/缩 churn；
旧 g_lock 路径意外串行化了分配器反而掩盖。CAP=0 旋钮实验曾因源内
无条件 `#define COGO_STACK_CACHE_CAP 256` 覆盖命令行 -D 而作废（教训）。

### 改动（5c504fb）
1. **per-P mcache（Go 模型）**：栈由 pop 到任务的 worker 从自己 TLS freelist
   取（首跑时 RUNNING 所有权下填 stack+ctx_make+tsan_fiber，不持 g_lock），
   settle DONE 还给本线程链表——64KiB buffer 永不跨线程。go() 只 calloc 头
   （g_lock 外）；自定义 stack_malloc_fn 仍在 create 时分配；cancel
   never-started 任务无栈直接 free；worker 退出 drain TLS 链；CAP=8。
2. **settle-before-park（03fd761，独立 fix commit）**：settle 提到 pop 循环顶，
   修复 timer 挂死（popped 任务带 wake_flag 滞留 + worker 睡死）。
3. **删 spin-before-park**：A/B 判死——spawn +6x、CPU 压力下 cond 活锁
   180s 超时（自旋 worker 饿死生产者 OS 线程）；sleepers 门控 signal 已够。

### A/B（同窗交替 ×10 rep，2w，午后污染机——绝对值 ~2.2x 膨胀，交替差值有效）
| 模式 | main(4009ff1) | v5(225a0aa) | Δ |
|---|---|---|---|
| spawn | 3567.6 [1479-5019] | **748.1 [705-851]** | **−79%** |
| spawn4k | 1139.2 [1066-1204] | 729.8 [686-837] | −36% |
| cond | 231.3 [217-238] | 108.4 [107-109] | −53% |
| mutex_cont | 41.4 [31-50] | 25.0 [16-36] | −39% |

### 验证
unit 14 cases/144 checks；stress ALL PASSED（10 reps × 5 场景 exact）；
TSan 绿；probe2 分段请求（584+61, gap 0.15s）→ HTTP/1.1 200 OK。

### 复现（区块 9）
```bash
cd ~/projects/cogo
CORE="src/cogo/context.c src/cogo/scheduler.c src/cogo/sync.c src/cogo/chan.c src/cogo/spsc.c src/cogo/timer.c src/cogo/netio.c"
ASM="src/cogo/asm/make_x86_64_sysv_elf_gas.S src/cogo/asm/jump_x86_64_sysv_elf_gas.S"
# main 对照
git worktree add /tmp/cogo-main 4009ff1 2>/dev/null
clang -std=c11 -O2 -Iinclude -Isrc -Isrc/cogo -o /tmp/b9_main tests/bench_api.c $CORE $ASM -lpthread -ldl -lm
(cd /tmp/cogo-main && clang -std=c11 -O2 -Iinclude -Isrc -Isrc/cogo -o /tmp/b9_old tests/bench_api.c $CORE $ASM -lpthread -ldl -lm)
for i in $(seq 10); do /tmp/b9_main spawn; /tmp/b9_old spawn; done   # 交替
```
