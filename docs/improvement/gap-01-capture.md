# GAP-01　主路采集缺口与驱动证据

[采集边界](../../src/recorder/evrec.c) · [序号规则](../../src/capture/sequence.h) · [内核证据适配](../../src/health/capture_gaps.c) · [离线回放](../../evidence/2026-12-27-gap-01/report.md) · [实板验收](../../evidence/2026-12-27-gap-01-board/report.md)

只统计通过布局、缓冲区和时钟检查的主路 DQBUF。直接启动和受监督启动共用同一份采集历史。旧版从进度包读上一次 epoch，直接运行时没有上报，进度包的 epoch 不会更新。

## 读数

`rkcammon` 原有 `frame.gaps` 仍是同一采集代内的序号异常次数。`evrec` 在标准错误流输出 `capture_gap` 样例与 `capture_gap_summary` 累计分类。第一条立即报告，之后每秒至多一组。被限流的计数保留，下一次到期的已完成帧补报，正常退出也会汇总。逐条错误日志不是完整帧表。

| 字段 | 计数单位 | 判定 |
|---|---|---|
| `gaps` | 异常事件 | 同 epoch 的相邻有效序号以 32 位无符号相减，差不等于 1 就计一次 |
| `missing` | 正向缺号量 | 差在 2 到 2³¹−1 之间，累加差减一。100 到 104 记 1 次、3 个缺号。不能据此推算曝光次数或物理丢帧数 |
| `isp_pressure_hint` | 正向事件 | 仅同一时间窗内的 ISP 数据丢失或接收溢出提示。可进一步查带宽与供给，不能单凭这一项认定算力过载 |
| `link_error_hint` | 正向事件 | 仅同一路径的 MIPI PHY 或包错误提示。用户态调度抖动、慢编码、时间间隔大均不能单独归入此项 |
| `conflict` | 正向事件 | 同一窗口内两类信号都出现。只记一次，不重复归因 |
| `unknown` | 正向事件 | 无可信信号、未启用诊断、权限不足、时钟退化、间隔无效、采集失败后未正常回队或证据不完整 |
| `duplicate`、`backward` | 其他异常 | 差为 0 或差 ≥2³¹，后者含半空间歧义和可能的同代重置。都不增加缺号量 |
| `reopen_boundaries` | 跨代边界 | 前后各有一帧有效 DQ，epoch 不同。跨代不减序号。多次重开后才取得一帧只形成一个边界，首次出帧不形成边界 |
| `incomplete` | 诊断失败 | 读取异常、消息格式无效或读满预算导致放弃窗口。已包含在 unknown 中 |

每个进程分别满足下式，重开边界独立计数。

```text
gaps = isp_pressure_hint + link_error_hint + conflict + unknown + duplicate + backward
```

`recovery_count` 保留成功重开次数。边界日志的 `missing_known=0` 表示不能从两个不相干的序列计算丢了多少帧。正向跨越 UINT32_MAX 可以正常计量。副路主动跳过、IPC 丢失、结果拒绝、预录断点、段文件的 `source_gap_count` 和 RTSP 丢弃各有统计，互不累加。

## 什么时候可以关联驱动

默认不开内核日志。需要核对 #68 的 IMX415 直连路径时，在测试进程启动前显式指定 `CAMERA_GAP_KMSG=rkisp-vir0`。程序在初始化和成功重开后用 VIDIOC_QUERYCAP 检查 `rkisp_mainpath` 和 `platform:rkisp-vir0`，匹配才打开只读、非阻塞、执行时关闭的 `/dev/kmsg`，将独立读游标移到尾部。失败只关闭该证据来源，无需调整系统权限。检查启动行 `capture_gap evidence=rkisp-vir0` 或 `evidence=unavailable`。

1. 采集层在 DQ 校验后更新序号、epoch 和驱动时间。热路径不读取内核日志，不保存图像。
2. 成功 QBUF 后，仅在正向缺口且两端都是可信单调时间时取证。使用前开后闭的驱动时间窗，最长 1 秒，上界不晚于完成时刻。时间戳以微秒比较。提前读到的下一窗记录只留时间和两位提示。失败退出不再取证。
3. 只使用内核 facility 的指定设备前缀。匹配 `CIF_ISP_DATA_LOSS`、`MIPI error: overflow`、`MIPI error: phy`、`MIPI error: packet`，寄存器值必须非零。其他设备和经外部 CSI Host 的 CRC 日志不参与。每次最多处理 32 条记录，单次读取缓冲 4096 字节。发生覆盖或超预算时放弃本窗并尝试跳到尾部。只输出分类，不复制内核正文。
4. 这些信号只表明时间相关。BSP 使用的 printk 时间与 V4L2 时间来源需要分别核对。休眠、时钟偏移、中断限报、内核日志积压或记录晚到都会影响相关性。跨时钟或跨设备时应停用关联。没有报错不能证明链路正常。

在核对过的 4.19.232 SDK 中，`drivers/media/platform/rockchip/isp/capture_v21.c` 的 `mi_frame_end` 填写主副路序号和时间。该文件的 `update_mi` 在没有 next_buf 而写入 dummy buffer 时也会增加输出路径的 frameloss。`rkisp.c` 的 isp_err_cnt 在正常 FRAME_IN 时会清零。因此不把这两项简单相减充当过载计数。路由依据见 [设备解析](../../tools/resolve_camera.cpp)，原有 [rkcammon 观测](camera-perf-tool-design.md) 可辅助排查缓冲供给。

## 实板检查

#68 的三段主路检查共采集并归还 2,185 帧。第 120 次 DQBUF 在程序内模拟 EIO，前一代最后序号为 120，重开后首帧序号为 2，时间相隔 379.565 ms。`reopen_boundaries=1`，`missing_known=0`，同代的异常和缺号计数保持为零。两代都回读到 `evidence=rkisp-vir0`。未观察到同代跳号，ISP 或链路提示的正例仍只由受控输入验证。[逐帧数据](../../evidence/2026-12-27-gap-01-board/raw.csv)
