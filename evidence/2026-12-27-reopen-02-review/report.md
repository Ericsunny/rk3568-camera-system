# REOPEN-02 合入前复核

**r02 的重试和回收回归通过。** 本次复核有两个独立问题。两者均已在主机复现，修正后原命令或原断言通过。这里的结果来自 Linux 主机模拟和 ARM64 用户态模拟。#68 的 [六对测量](../2026-12-27-reopen-02/report.md)对应 r01 提交 `155bb5f0258223be7ab04579ad9971e23598ac86`。r02 改动了恢复循环，尚无该修订的实板性能数据。

| 检查项 | 修正前 | 修正后 | 判定 |
|---|---|---|---|
| 侧路已确认释放但清理挂起，第一次重开失败 | 第二次配置格式时旧 PID 仍在，断言中止，退出码 134 | 第二次配置前 PID 已清零，waitpid 再次查询得到 ECHILD。生产模式第二次成功，累计使用 2 次 | PASS |
| 观测模式中旧进程被强制终止 | 增补异常路径 | 标记 worker_fault，拒绝第二次尝试，不发恢复通知 | PASS |
| 进程异常退出或挂起 | 仅验证观测模式 | 两种模式都回收 PID，只有观测模式把异常退出计为 worker_fault | PASS |
| 并行与 IDR | 正常单次重开仍需并行，IDR 失败仍需收尾 | 主路关闭时旧进程仍活着，IDR 成功和失败都完成回收 | PASS |
| MMAP 离线实验 | x86_64 和 ARM64 两项 CI 的释放表达式类型错误，VM 同一命令退出 2 | 替身改为返回失败状态，VM 重跑退出 0 | PASS |

## 复现条件

直接运行 `evrec` 默认允许重开两次，正式入口固定一次。r01 只在整个重试循环结束后检查旧 PID。若第一轮失败后立即重试，父进程有机会执行回收却延迟到最后一轮。多轮操作可能耗尽原退出预算。r02 每轮只执行一次打开和格式校验，返回重试循环先回收旧 PID。只有打开失败可继续，始终保留首次进入恢复时的编码步幅。退出信号、预算耗尽、格式不符、IDR 失败和回收失败均阻止继续。

[采集测试](../../tests/unit/test_capture_wait.c)使用真实子进程、管道和消息套接字。模拟时钟在首次 S_FMT 时增加 300 ms 并返回 EIO。子进程回执后保持挂起，等待父进程按预算处理。300 ms 是故障输入，不是性能样本。[通道测试](../../tests/unit/test_selfpath_reopen.c)同时覆盖观测模式和生产模式。父进程阻塞在内核调用期间，无法检查退出时限。

[MMAP 替身](../../tools/media-lab/mmap-only/rockchip/mpp_buffer.h)曾把两处 MPP 释放表达式展开成 void，与实际 SDK 的 MPP_RET 不一致。现在意外调用返回 -1，继续禁止实验误用 DMA-BUF。没有移除采集层的错误检查。首轮 [GitHub Actions 失败](https://github.com/Ericsunny/rk3568-camera-system/actions/runs/52121638590)和主机故障行见[测试输出](test.log)。

## 命令与输入

Ubuntu 20.04 x86_64，GCC 9.4，AArch64 Buildroot GCC 9.3，libdrm 2.4.107 开发头文件与运行库匹配。主机的 `INCS` 指向 MPP、RGA 和 RKNN 头文件。按照 [Makefile](../../Makefile) 运行下列目标。只有第二条使用 SDK 头文件。

```sh
make -C tools/media-lab -j2 check kms
make -j2 INCS="$INCS" test-selfpath test-event-media
```

[专项命令](commands.txt)记录额外的 ASan/UBSan 和 AArch64 测试路径。在单独解压的源码目录用 bash 执行，生成的临时目标文件保留在该目录，需设置 `INCS`、`cc`、`cxx` 及 `sysroot`。执行采集重开、子进程两项测试各 8 次，随后两项均在 qemu-aarch64-static 执行一次。命令组退出码 0。没有访问设备。

[各步退出码和原始输出哈希](raw.csv) · [相对受测 r01 的构建输入差异](inputs.csv) · [本目录校验](SHA256SUMS)

物理链路中断、硬件清理挂起、在线预览和录像在途恢复、长时间压力未验证。正常服务的运行包未变动。
