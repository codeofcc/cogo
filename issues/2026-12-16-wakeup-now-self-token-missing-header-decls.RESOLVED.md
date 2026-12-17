# 缺陷：cogo_wakeup_now / cogo_self_token 已定义但任何头文件均未声明——公共 API 不可见

- 日期：2026-12-16
- 提出方：白盒测试会话（W 系用例 W-05/W-06/W-08，WHITEBOX.md）
- 严重度：**低（API 表面问题；测试被迫 extern，属于声明遗漏而非功能缺陷）**
- 复现平台：全平台（clang -Wimplicit-function-declaration 直接报错）

## 现象

- `int cogo_wakeup_now(cogo_suspend_token)` — scheduler.c 内定义（COGO_EXPORT 与否待修时确认），
  include/ 下 grep 无声明。
- `cogo_suspend_token cogo_self_token(void)` — scheduler.c :1555 定义，同样无声明。
  它是「挂起前发布 token」的唯一公开途径（见 suspend-until-token issue），却是隐形的。

白盒测试为通过编译被迫在测试文件内 `extern` 两个函数——公共头缺声明，
用户代码同样无法合法调用。

## 修复方向（phase 2）

cogo.h（或 scheduler.h）补两行声明：

```c
COGO_EXPORT int cogo_wakeup_now(cogo_suspend_token token);
COGO_EXPORT cogo_suspend_token cogo_self_token(void);
```

并确认定义处的 COGO_EXPORT 标记；测试文件内的 extern 随之删除。

## 回归口径

全 5 个 unit 套件无 extern 仍编译通过；check_headers / abi_check 不回归。

## 处置（维护会话，已解决）

- 修复提交 **a40c787**：`include/cogo/cogo.h` 补 `COGO_EXPORT cogo_suspend_token cogo_self_token(void);` 与 `COGO_EXPORT int cogo_wakeup_now(cogo_suspend_token token);`（cogo.h:248/254），定义处带 COGO_EXPORT。
- 测试内 `extern` 声明已删（unit_timer.c；unit_sched.c 注释更新）；全平台全矩阵编译通过（2d2098f）。
