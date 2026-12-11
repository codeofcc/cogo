# RESOLVED: hook recv/send "停靠失效" — 真根因是 FORTIFY_SOURCE 重定向，不是弱别名

- 状态：已修复并推送。fix commit **6b3d922**（main，2026-12-11）。
- 报告原文：2026-12-11-hook-recv-send-alias-missing-raw-syscall-bypasses-park.md

## 根因（实测实锤，推翻报告假设）

`gcc -D_FORTIFY_SOURCE>=2`（Ubuntu 在 -O1+ 默认开，本机=3）把调用方代码里的
`read/recv/recvfrom/poll` 重写为 `__read_chk/__recv_chk/__recvfrom_chk/__poll_chk`
（编译期已知 buffer 大小时）。这些是**不同符号名**，cogo 的 hook 层只定义了原名：

- 调用点反汇编（probe 二进制，conn_tramp）：`call 402180 <__recv_chk@plt>` —
  根本不进 cogo 的 `recv` hook，直落 libc 裸 syscall → 非阻塞 fd 无数据 →
  裸 EAGAIN 返回调用方，无人 park。
- 所以 `hook_recv=1`（cogo_netio_hook_active）只证表槽状态为 on，与实际分发无关。
- 报告的弱别名假设（"alias missing 先于条件检查走 raw"）不成立：两编译器 -O2
  反汇编均为条件前置；missing aliases 是 raw fallback 路径的别名解析报告，良性。
- 对照实验一锤定音：同一探针 `-U_FORTIFY_SOURCE -D_FORTIFY_SOURCE=0` 重编 →
  调用点变 `call <recv>`（cogo hook）→ iter=2 正常 park 拿到第二段 61B → 200。

## 复现要点（为什么此前"稳定版不复现"）

复现必须同时满足：
1. 调用方编译带 fortify（gcc 默认；ms 的 CMake 全局旗标带上了）；
2. 请求分段后第一段里**不含完整请求尾**（pad 在头内，`\r\n\r\n` 只在末尾），
   否则第一次 recv 就 break，park 路径根本不执行——初测的"分段 200 OK"全部因此无效。

## 修复（6b3d922）

- netio.c 增加 5 个 `_chk` 包装：`__read_chk/__recv_chk/__recvfrom_chk/__poll_chk/
  __ppoll_chk`，转发到同名 hook（三条件分派不变）。glibc 不加固
  send/sendto/recvmsg/sendmsg，无需包装；ppoll 无协程路径，原样转发。
- netio.c 顶部 `#undef _FORTIFY_SOURCE`：消费者全局旗标（如 CMake 超项目）不得
  污染本 TU，否则包装内部调用同名 hook 会被头文件 inline 再次重定向 → 无限递归。

## 验证

- 645B=584+61、gap 150ms、:9310/:9311：修复后 iter=2 hook park → 200 OK；
  库分别用「无 fortify」与「-D_FORTIFY_SOURCE=3」编译均绿；ms 风格探针
  （gcc -O2 -D_FORTIFY_SOURCE=3 -g）链修复库同样 200。
- describe 输出不变（missing aliases 列表保留，属 raw fallback 报告，与本 bug 无关；
  验收判据走"Chrome 分段请求 200"分支）。
- 回归：unit_sync 14 cases/144 checks 全过；stress_full 10 reps × 5 场景全过。

## mediaserver 侧待办（验收归属 ms 会话）

1. FETCHCONTENT 指向 cogo main >= **6b3d922**（已推送 origin/main）重建。
2. `ctest --test-dir build -R 'probe_ws'` 全绿收口。
