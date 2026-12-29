# 录像写入故障与目录替换回归

2026-12-30 · 主机模拟。基线 `1877b99116e2bb48da7c57dc6b451a9db00184d5`。S21 保留默认 eMMC，TF 卡仍为显式选项。可从[设计说明](../../docs/improvement/rec-04-tf-storage.md)查看恢复条件和限制。

## 结果

[原始输出摘录](observations.log)按实验分组，保留选中行和各组最外层退出码。`red-host`、`red-small` 是基线观察脚本，返回 0 只表示采集完成。`em-red` 和 `pr-red` 分别为补入目录置换及流错误断言的中间版本，预期退出 1、2。不同轮次独立执行，不比较耗时。

| 检查项 | 改前观察 | 本轮结果 |
| --- | --- | --- |
| 写入失败立即限制新段 | 同步报 EIO 后仍有 `volume_ready=1`。 | PASS · 变为 0。事件 9 失败、10 未打开，完成两次探测后 11 封段。旧采样不能恢复准入。 |
| 流错误与延迟关闭错误 | 事件 17 返回 5，丢失 ENOSPC。 | PASS · 返回 28。事件 18 保留 105，同时关闭错误触发卷保护。 |
| 同名替换 | 事件 14 仍封段，替换目录出现临时 MP4，当前 run 在租约前被替换仍交付成功。 | PASS · 开段和封段报 ESTALE，替换目录无临时 MP4。正常目录和历史登记目录可交付。 |
| TF 卡容量 | 1836 MiB 可用时通过原预检。 | PASS · 默认恢复与回收合计需 2868 MiB。小卡在入口被拒，未创建启动产物。 |
| 虚拟卡移除和 FAT32 | 权限修改返回成功仍可能保留原模式。 | PASS · FAT32 被拒。ext4 正常封一段，第二段写入时移除控制器，失败一段，拒绝下一段，挂载点下层无文件。 |
| 默认配置与回归 | 普通 VM 系统盘无法模拟真实 eMMC 身份。 | PASS · 正式入口拒绝非 MMC 盘。显式 eMMC 模块、事务中断、回收、监督、媒体替身、ASan/UBSan 及交叉构建通过。 |

## 环境与复现

Linux 5.4.0-216-generic x86_64，GCC 9.4，FFmpeg 4.2.7。使用合成 H.264 与故障注入。QEMU 4.2.1 TCG 使用临时 2 GiB 和 4 GiB SD 镜像。未固定频率或测量性能。`Makefile`、`src`、`tools`、`tests`、`config`、`deploy` 下构建输入按文件名排序，逐行记录 SHA256、两个空格、相对路径与 LF，清单 SHA256 为 `cb3bd8234f9332a3fb327d3e12216821f2d09eb87df3de61bb7105c88dc99008`。

[回归入口](../../docs/improvement/rec-04-tf-storage.md#回归入口)列出常规命令。实际在 VM 执行下列目标，退出码均为 0。回放的 9 个合成用例在 VM 中执行，依赖历史表的 `Replay.test_historical_tables` 在 Windows 本机用 Python 3.12 执行，退出码 0。

```sh
make -j2 test-entrance-next build/host-next/camera_delivery
make -f tests/recording/Makefile sd recovery search delivery-paths
make -j2 test-journal
make test-supervision test-delivery-queue
make -f tests/reliability/Makefile test
make -j2 HOST_NEXT=build/sanitized HOST_CC="gcc -fsanitize=address,undefined -fno-sanitize-recover=all -fno-omit-frame-pointer -fno-pie -no-pie" test-volume test-segment-writer
```

配置开发依赖后执行 `make -j2 test-event-media` 与 Buildroot GCC 9.3 的 `make -j2 entrance-next`，均退出 0。摘录保留 13 组媒体结果与五个 AArch64 文件的类型和摘要。虚拟卡的挂载、设备移除和进程故障实验由隔离环境单独执行，不包含在上述 Make 目标里。

未连接开发板。未验证当前板端运行包、物理 eMMC 和 TF 卡、真实断电、持续吞吐或寿命。交叉编译结果仅证明构建成功。未改变部署配置。
