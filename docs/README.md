# 文档索引

## 当前主服务

现场看采集、推理和推流时，可直接进入 [rkcammon 使用说明](../tools/README.md#rkcammon-板端实时监控)和[单客户端对检测延迟的影响](../evidence/2026-12-09-rkcammon-rtsp-load/README.md)。

当前 #68 服务从 [entrance-next](improvement/entrance-delivery.md) 构建，[同板记录](../evidence/2026-12-12-entrance-delivery/README.md)列出验收范围。早期 #62 的[发布验收与复现命令](../evidence/2026-11-20-entrance-release/README.md)可进入副路 A/B、故障与重新构建数据。

- [架构与数据链路](overview/architecture.md)：硬件/控制通路、进程、线程、所有权和失败行为。
- [当前构建、部署与回归](improvement/entrance-delivery.md) · [SDK 依赖与 #62 历史配置](overview/final-system.md)
- [录像盘保留与回收](improvement/recording-retention.md)：启用受管目录、保护事件、处理中断与核对短测结果。
- [早期双缓冲与编码共享结果](improvement/project-review.md)：两项对照、人员事件、新鲜度与限制。
- [可复算数据](../evidence/2026-11-17-single-camera-release/README.md)：CSV/meta、摘要和来源哈希。
- [源码验证范围](acceptance/source-status.md) · [改进记录](improvement/README.md)

## 驱动与历史路径

[legacy/](../legacy/README.md) 保存 #62 录像和 RTSP、camd、早期 Python 服务、mini3a、静态 HDR 及 zerocopy。历史实验，不代表当前架构。

IMX415 主路录像与副路检测共享一颗传感器。需要 IMX415 + OV8858 两颗传感器时，从[双摄候选分支](https://github.com/Ericsunny/rk3568-camera-system/tree/codex/candidate-ov8858-dual-camera)查阅实现、构建方式和复核条件。

- [OV8858接入](bringup/ov8858-isp-integration.md) · [I²C排障](bringup/i2c-debug.md) · [首帧](bringup/first-frame.md)
- [驱动对照](bringup/driver-comparison.md) · [硬件操作](bringup/hardware-guide.md)
- [启动异常与恢复](runbook/boot-recovery.md) · [内核问题](stability/kernel-issues.md)
- [事件录像](pipeline/event-recording.md) · [事件治理](pipeline/event-governance.md) · [RTSP](pipeline/rtsp-multiclient.md)
- [编码输入](overview/encoder-input-choice.md) · [检测输入](overview/npu-input-choice.md)
- [服务](deployment/service.md) · [可靠性](stability/README.md) · [DRC](image/drc-validation.md) · [mini3a](../legacy/mini3a/README.md)
- [历史验收](acceptance/summary.md) · [复现环境](acceptance/reproduction.md) · [双摄历史采集实验](pipeline/dual-camera.md) · [旧编号](overview/document-history.md)

历史双路与独立工具结果保留各自版本和范围，不自动成为当前单路流水线、恢复或长期运行证明。
