# [mediaserver 会话提交] hooked recv/send 在底层 alias missing 时直接 raw syscall，绕过停靠

- 提交：mediaserver c 改写会话（2026-12-11）
- 影响：静态链 cogo 的服务端，**recv/send 的 hook 停靠完全失效**（read/write/poll/close 正常）
- 症状：协程内 recv 对已注册 fd 在数据未到达时直接返回 -1/EAGAIN，而非停靠等待。
  实际后果：浏览器（Chrome/158）对 http server 发分段请求（645B 分 584+61 到达）时
  read_request 第二段读到 EAGAIN → 误判 bad request 回 400；cctest probe_ws 族
  hs_101/frame_echo 全挂（协程客户端 recv 101 响应 EAGAIN 泄漏）。

## 根因

hook 函数（netio.c 的 recv/send 包装）在 `__recvfrom`/`__sendto` alias 解析失败时
直接走 raw syscall 路径，**跳过 fd_registered/cogo_net_recv 分支**。
writev 反汇编可见同款模式：

```
3488d: cmpq $0x0, __writev      ; alias==NULL?
34895: je  34938                ; → 直接 raw syscall(SYS_writev)，registered 检查根本不执行
```

而 cogo_netio_describe 报告（ms 15:33:45 启动，HEAD a698921 干净版同样）：

```
libc aliases resolved: __read __write __poll __close __connect __socket __pipe __dup2 __nanosleep
aliases missing (raw syscall used): __readv __writev __recvfrom __sendto __accept ...
hook table: read=on write=on recv=on send=on poll=on close=on
```

read/write 的 alias（__read/__write）解析到了所以正常；recv/send 依赖的
__recvfrom/__sendto missing → 停靠逻辑被整体绕过。

## 证据链（全部实测）

1. 分段重放：整段 645B 单发 → 200；分段 584+61（gap 0.15s）→ 400（必现）
2. ms 侧插桩：`read_request stop got=584 n=-1 errno=11 coro=1`——协程上下文内
   recv 裸返 EAGAIN
3. 显式 API 对照：同一位置改调 `cogo_net_recv` 重试 → n2=61 成功等到第二段（200）
   ——cogo_net_recv 本身完全正常，坏的是 hook 分发
4. 独立探针（复刻 ms 结构：init+install+start+协程 accept/recv）复现：
   `recv n=-1 errno=11 coro=1 hook_recv=1`——三条件看似全过仍泄漏
5. /proc/pid/mem 直读 s_fd 表：`fd=6 registered=1 nonblocking=1 recv_to_us=0`
   ——fd_registered 条件实际为真；排除「未注册」假说
6. 反汇编：recv hook 机器码三条件齐全，但 alias missing 时先于条件检查走 raw

## 最小复现

`/tmp/ms-probe/probe_hook.c`（gcc -no-pie，链 libcogo.a；分段发 584+61 字节，
iter=2 recv 直接 EAGAIN 而非停靠）。两版 cogo 复现：工作树未提交版 + HEAD a698921。

## 建议修法

hook 内 alias missing 时不得裸 raw syscall 收场：orig 调用应回退到
`syscall(__NR_recvfrom/__NR_sendto)` 的**包装**并保持停靠逻辑可达（或强制解析
glibc recvfrom/sendto 别名）。修复判据：分段重放 200 + probe_ws 族 ctest 全绿
（mediaserver 侧 test：`ctest --test-dir build -R 'probe_ws'`）。

## 关联

- mediaserver 侧因此被阻断：Vue 前端浏览器 E2E（含录像导出 mp4 验证）待此修复后补验
- mediaserver 主构建树当前还编入了工作树未提交的 scheduler.c（15:33:59），
  probe_http_server 在该版本下卡死（干净 HEAD 不卡）——落定后主树回归应恢复
