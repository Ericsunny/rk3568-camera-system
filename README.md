# RK3568 Edge Camera System

**RK3568 端侧智能相机系统** · 单颗 IMX415 经 ISP 输出两路图像。主路持续编码 H.264，提供事件预录和 RTSP/TCP 预览。副路独立执行人员检测。连续命中后，系统从预录环提取前情，写入事件片段并核验 MP4 交付。

[快速开始](#快速开始) · [架构决策](docs/adr.md) · [同板验收](evidence/2026-12-12-entrance-delivery/README.md) · [双版本验收](docs/improvement/entrance-baseline.md) · [文档索引](docs/README.md)

![rkcammon 离线回放，展示主路帧率、检测接受频率和结果年龄分解](docs/demo.gif)

*离线加速回放 · [S22 看板导出的 19 个采样点](evidence/2026-12-12-entrance-delivery/final.csv)。切换到结果年龄，可查看源帧到结果就绪、就绪到主路接受各用了多久。该窗口没有人员命中，未展示触发录像。*

**[legacy/](legacy/README.md) 保存历史实验，不代表当前架构。** 现役服务从 [录像入口](src/recorder/main.cpp) 进入 [采集与录像主循环](src/recorder/evrec.c)，由 [RTSP 分发模块](src/preview/rtsp_hub.c) 处理预览。默认 `make` 和 `make entrance-next` 都可以在没有 `legacy/` 的源码树中构建。

## 为什么要分两路

- **推理变慢时，主路还要及时归还缓冲。** V4L2 主路通过 DMA-BUF 将 NV12 输入借给 MPP。先暂存编码包，核对输入归还且 QBUF 成功后，再交给预录环和预览。[发布顺序](src/recorder/dispatch.c)
- **迟到的阳性可能误触发。** 副路用 RGA 预处理和 RKNN 推理，只传结果。主路核对代次、序号和时间戳，拒绝超过 200 ms 的结果。主动降采样会牺牲部分覆盖率。[匹配逻辑](src/detect/result_match.c)
- **编码、预览和封装的节奏不同。** 预览连接各自维护发送进度。写段与 MP4 交付分开，恢复时核对意图日志、租约、文件和回执。冲突时保留现场。[交付恢复](src/service/reconcile.cpp)

## 系统架构

[推理与事件分层](docs/improvement/arch-02-camera-inference.md) 将选帧、推理后端、诊断和事件消费分开。[#68 实测](evidence/2026-12-27-arch-02-board/report.md)覆盖默认策略、双客户端和手动录像。定频 NC8 仅用于不触发录像的观测，正式入口仍用 SDK 和 `latest15`。下面是现役服务的运行路径。

```mermaid
flowchart LR
  S[IMX415] --> ISP[CSI-2 / ISP]
  ISP --> M[主路 1080p NV12]
  ISP --> D[副路 640×360 NV12]
  D --> W[独立检测进程 · RGA / RKNN]
  W -->|带来源的结果消息| E[主路事件状态机]
  M --> H[MPP H.264 编码]
  H --> R[预录环] --> E
  H --> T[RTSP/TCP]
  E --> F[事件文件] --> MP[MP4 交付]
```

在 #68 的 S21 配置中，主路为 1080p30，副路按 latest15 选帧。人员阈值 0.45，连续三次命中后，系统查找至少 3 秒前的可解码起点。前情不足、存储不可写或准入受限时可能拒绝开录。检查[事件策略](src/event/policy.c)和[前情逻辑](src/event/preroll.c)可区分检测命中与实际开录。

## 快速开始

### 无板验证

[成像质量测量](docs/improvement/iq-01-image-quality.md)可从 NV12 逐帧测量明暗截断、固定或移动区域的清晰度及亮度阶跃响应。运行 `make -f tests/iq/Makefile test`，不占用相机。

[独立多媒体实验](docs/improvement/media-01.md) 覆盖 vivid 采集队列、固定 MPP ROI、KMS、USB UVC 和曝光时序。Linux 主机备齐依赖后可运行 `make -C tools/media-lab -j2 check kms`，不需要接板。

在仓库根目录执行。看板测试只需 Node.js（已用 v24 验证），无需安装 npm 包或连接相机。

```sh
node --test web/monitor/test.mjs
```

Linux 主机准备 Make、GCC/G++（C++17）、Python 3、FFmpeg 和 ffprobe 后，可检查缓冲所有权、结果匹配、双客户端解码、写段中断和交付队列。

```sh
make -j2 test-entrance-next
make test-rtsp-clients test-journal test-supervision test-delivery-queue
```

### 双架构 CI

推送代码或更新 PR 时，[主机检查](.github/workflows/host-static.yml)按路径触发，在 Linux x86_64 和原生 ARM64 上分别运行 `static` 和 `static-arm64`。两项独立报告结果。修改采集、编码、资源管理或多媒体实验时，还会触发[多媒体离线检查](.github/workflows/media-lab.yml)。两个工作流都可以从 Actions 手动运行。

在任一上述架构的 Linux 主机上，安装 Bash、Make、GCC/G++、binutils 和对应的 ASan、UBSan 运行库后，可复现[核心检查](tools/ci/check-native.sh)。

```sh
bash tools/ci/check-native.sh
```

脚本在临时目录构建 `tools`、`spy` 和 `entrance-helpers`，用普通编译和 ASan/UBSan 插桩各跑一遍 `test-entrance-next`。脚本会核对 ELF 架构和插桩库，再用两个独立样例确认越界写入和有符号溢出都会报错退出。业务测试出现这些错误会直接失败。完整 `evrec` 仍需厂商 SDK，主机测试无法验证实板采流或硬件加速。

### 板端构建与使用

准备匹配的 Rockchip BSP、rkaiq、MPP、RGA、RKNN 和 YOLOv8n 模型。仓库不含厂商 SDK 或模型。先核对[依赖、设备权限和模型摘要](docs/overview/final-system.md#目标环境)，确认没有其他服务占用采集节点。

[服务健康与恢复条件](docs/improvement/rel-01-service-health.md)提供独立的只读检查，区分录制、检测、归档和时钟异常。仅在明确启用且完整收尾后才可请求重试。[#68 隔离实测](evidence/2026-12-27-rel-01-board/README.md)在三次受控进度超时后依次返回 75、75、1。默认启动策略保持不变。

**当前重构路径（#68）** 在配好目标工具链和 SDK 的环境中构建并检查清单。

```sh
make -j2 entrance-next
(cd build/entrance-next && sha256sum -c SHA256SUMS)
```

构建不会安装服务。部署依赖匹配的基础单元、3A 和独立录像目录，见[部署条件](docs/improvement/entrance-delivery.md)和[单元配置](deploy/entrance30/91-s21.conf)。已有服务运行时不要启动第二个实例。预览地址为 `rtsp://板卡地址:8554/live`，仅用于受控局域网。[本机看板](web/monitor/README.md)通过 SSH 读取快照。

<details>
<summary>历史 #62 镜像上的前台示例（默认 1080p15）</summary>

这组命令显式构建 [旧录像程序](legacy/tools/evrec.c)，可执行文件位于仓库根目录。请在已配置的空闲测试板上执行，末行使用尚不存在的绝对目录。

```sh
make -j2 entrance
./resolve_camera imx415-isp
./resolve_camera imx415-isp --selfpath
./camera_demo imx415-isp entrance /var/tmp/entrance-run-001
```

按 Ctrl+C 后等待退出，核对运行目录中 `*.delivery.json` 的状态、帧数和关联文件。没有人员配合时参见[手动触发](docs/overview/final-system.md)。此示例与 #68 验收配置分开使用。

</details>

## 实测与失败边界

[S21 配置](deploy/entrance30/91-s21.conf)默认把事件录像写入 eMMC。[录像写入保护](docs/improvement/rec-04-tf-storage.md)在介质错误后阻止新段，核验目录身份并在恢复前执行写入探测。可选 TF 卡另查设备身份和容量。[故障回归](evidence/2026-12-30-rec-04-storage/report.md)使用 Linux 主机和 QEMU 模拟。

[主路缺帧诊断](docs/improvement/gap-01-capture.md) 区分序号异常次数、正向缺号量和重开边界。可选内核证据分别提示 ISP 压力与链路错误。[#68 验收](evidence/2026-12-27-gap-01-board/report.md)中，模拟重开只增加一个边界，未将新序列误算成缺号。

[采集重开](docs/improvement/reopen-02-overlap.md)时，侧路先归还采集缓冲区。主路在收到本代释放确认后重开，旧检测进程可同时完成清理。处理新帧前仍须确认旧进程已退出。[r01 在 #68 的六对模拟重开](evidence/2026-12-27-reopen-02/report.md)中，跨代主帧间隔中位数从 530.42 ms 降至 424.03 ms，代内无缺号。[r02 补测](evidence/2026-12-27-reopen-02-review/report.md)覆盖首次打开失败的重试顺序，采用主机和 ARM64 用户态模拟。

[最终停流与末包发送](evidence/2026-12-27-reopen-03-worker-stop/report.md)在 #68 上复现了第二代检测进程的退出竞态。父进程停流时先撤下结果通道，关闭写端，保留读端至有界回收结束。两次受控末包都发送成功，均未被采纳。原 16 段验收通过，覆盖首次重开失败后成功和重试耗尽。实板故障通过进程内注入模拟。

| 场景 | 记录 | 条件与限制 |
| --- | --- | --- |
| [S21 正式窗口](evidence/2026-12-12-entrance-delivery/README.md) | 源检查 120 帧，30.0008 FPS，缺口 0 | 首次启动因沿用旧归档根被拒，回退后改用独立目录。短窗口不代表长期稳定性 |
| [S20 手动事件](evidence/2026-12-12-entrance-delivery/event_20240618-120122-01.delivery.json) | 前情 3433.3 ms，164 帧 | eMMC 单次交付。手动事件不验证人员召回率 |
| [预览负载](evidence/2026-12-09-rkcammon-rtsp-load/README.md) | 源帧至主路接受 P95 从 60.714 到 60.853 ms | 空场 8 × 30 秒，零路与一路正常拉流交错，未覆盖慢客户端 |
| [历史副路故障注入](evidence/2026-11-19-final-selfpath-fault/run-01/summary.json) | 57 条过期或错代阳性均未被接受，主路完成 363/363 帧 | 约 15 FPS，后续新鲜阳性仍可触发 |

[历史优化对照](evidence/2026-11-20-entrance-release/README.md)中，改变 INT8 扫描顺序后，两进程 CPU 从 22.65 降至 15.09 ms/主帧。另一次对照保持连续扫描，改用联合监听后，接受延迟 P95 从 104.81 降至 76.32 ms。人员对照未证明开录同步提前。

- 主线只有一颗 IMX415。OV8858 属于[历史双摄实验](docs/pipeline/dual-camera.md)，侧摄短测出现 CSI CRC 后停止，未验证独立双摄同步。
- DMA-BUF 用于部分路径。尚未证明全链路零拷贝、断电持久性、冷启动救援、跨板性能或长期无人值守可靠性。工程延迟不能替代基于标注数据的识别准确率。
- [测量契约](docs/improvement/measurement-contract.md) · [录像回收](docs/improvement/recording-retention.md) · [源码范围](docs/acceptance/source-status.md) · [终端工具](tools/README.md) · [许可证](LICENSE)
- [事件有效性评价](docs/improvement/evt-01-event-evaluation.md)对照人工标注，区分来源触发、完整可回放覆盖和误触发。运行 `make -f tests/events/Makefile test` 生成临时交付样本并验证。
- [事件录像离线工具](docs/improvement/offline-recording.md)支持受管 SD 预检、按检测来源跨段回放、副本恢复和 MMS 向量检索。
