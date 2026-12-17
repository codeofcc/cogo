# 缺陷：cogo_suspend_until / cogo_suspend_for 的 out token 在唤醒后才写出——挂起期间外部无法按文档模式 cogo_wakeup

- 日期：2026-12-16
- 提出方：白盒测试会话（W 系用例 W-22/W-23，WHITEBOX.md；连带 W-05）
- 严重度：**中（核心同步原语的可观测契约违约，API 形状问题）**
- 复现平台：x86_64（clang -O2，TSan 下同）+ ARM64 板，结果一致
- 复现用例：tests/unit/unit_timer.c `wb_suspend_for_woken`（cases=12 failed=1 唯一红项）

## 现象

协程内：

```c
cogo_result r = cogo_suspend_for(&tok, 500 * 1000);   /* 意图：发布 tok 后挂起 */
```

任务挂起期间（20ms 处采样）`cogo_token_is_valid(tok)` 返回 **0**、
`cogo_wakeup_now(tok)` 返回 **0**——tok 尚未写出。

- scheduler.c `cogo_suspend_until` 实现顺序：先 `cogo_suspend()`（挂起），
  **唤醒返回之后**才 `if (out) *out = token;`。
- 因此「外部 waker 拿 tok 唤醒」这一 out 参数存在的唯一目的不可能达成：
  waker 读到的永远是 0/垃圾或上一次挂起的旧 token（测试里正是旧 token 残留
  导致 is_valid=0，同一全局变量跨用例可见）。
- cogo.h 的 publish-before-suspend 注释（timer 侧 wake 条目自称遵守
  「Publish-before-suspend (sync invariant 2)」）只覆盖了 timer 内部条目；
  **面向用户的 \*out 没有发布**。
- 同类问题：cogo.h :186 文档模式「2. token = cogo_suspend(); … 4. cogo_wakeup(token)」
  具误导性——cogo_suspend() 的返回值同样要到 resume 时才可得，
  该模式照抄必然失效。正确姿势是任务内先 `wb_tok = cogo_self_token()` 再 suspend
  （白盒测试已按此修绿 unit_sched 的 wb_wakeup_now：cogo_self_token() 返回
  tls_token，挂起前即有效）。

## 白盒证据

- unit_timer `wb_suspend_for_woken`（x86 + ARM64）：
  `:303 cogo_token_is_valid(wb_sf_tok) == 1 (a=0, b=1)`
  `:304 cogo_wakeup_now(wb_sf_tok) == 1 (a=0, b=1)`
  `:308 atomic_load(&wb_sf_r) == COGO_OK (a=6, b=0)`（最终只能超时收场=ETIMEDOUT）
- 对照组：unit_sched `wb_wakeup_now` 改用 cogo_self_token() 预发布后全绿——
  证明 wakeup 机制本身正常，缺的只是 deadline 变体的 token 发布时机。

## 修复方向（phase 2）

`cogo_suspend_until/for` 在 `cogo_suspend()` 之前构造并写出 token：
`if (out) *out = cogo_self_token();`（此时协程必然在协程上下文，tls_token 有效），
再挂起；唤醒后按现有逻辑区分 OK/ETIMEDOUT。cogo.h 文档模式注释同步澄清：
「token 须经 cogo_self_token() 于挂起前发布；cogo_suspend() 的返回值仅 resume 后可得」。

## 回归口径

unit_timer 全绿（x86 + ARM64）；unit_sched wb_wakeup_now/wb_cancel_self 不回归；
TSan 无新报告。

## 处置（维护会话，已解决）

- 修复提交 **a40c787**：`cogo_suspend_until` 在 `cogo_suspend()` 之前 `if (out) *out = cogo_self_token();`（`COGO_NO_DEADLINE` 分支与 deadline 分支同律），`cogo_suspend_for` 经 `suspend_until` 获得同语义；`cogo.h` 文档模式同步改为「先 `cogo_self_token()` 发布，再 suspend」。
- 回归：unit_timer `wb_suspend_for_woken` 转绿（20/377，x86 + ARM64 + Win 全矩阵）；unit_sched `wb_wakeup_now`/`wb_cancel_self` 不回归。
