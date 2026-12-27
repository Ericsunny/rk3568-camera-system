# ARCH-02 实板窗口 01

**板端参数拒绝通过，未进入真实模型与相机联调。** 同一保护窗口在较早的 GAP-01 采集完成后因测试脚本异常结束，不能据此通过本分支。

| 验证项 | 结果 | 状态 |
|---|---|---|
| 板端真实候选的参数校验 | 未显式选择观测却指定 NC8，以及模型摘要不匹配，均在打开有效相机之前退出 1。见[原始输出](test.log)与[退出码](raw.csv) | PASS |
| 复核同输入探针 | [QEMU 输出](qemu.log)由模拟 SDK 和合成张量产生。固定测试模型摘要，四组各 46 帧、414 个张量、153 个框、5 次人员命中，输出哈希一致。均值诊断读取 46 或 6 次。属于主机模拟 | PASS |
| 同一窗口的控制程序 | 汇总异常，尚未启动 ARCH-02 流 | FAIL |
| 当前程序的 ISP、RGA、RKNN、录像与客户端 | 未执行。恢复后的运行数据只属于原正式包 | 待测 |
| 原系统验回 | 服务健康、实流与启动选择分别验证 | PASS |

板端参数拒绝的复现步骤只使用无效设备名与非模型文件，在校验过的隔离目录中执行。没有触发真实模型加载。

```bash
./evrec --selfpath-output nc8 -d /invalid/path -o ./invalid
./evrec -d /invalid/path -w 1920 -h 1080 --encoder-input dmabuf --fps 30 --gop 15 \
    --detect --model SHA256SUMS --det-score 0.45 --det-frames 3 --detect-every 1 \
    --npu-input dmabuf --detect-selfpath /invalid/side --selfpath-poll --selfpath-contiguous \
    --selfpath-observe --selfpath-policy latest --selfpath-output nc8 --selfpath-mean sampled -o ./invalid
```

## 窗口和恢复

本轮运行在 Linux 4.19.232 #68。主路为 IMX415 经 ISP 输出的 1920×1080 NV12，目标 30 FPS，GOP 15，DMA-BUF 输入。沿用 CPU interactive、NPU rknpu_ondemand、DMC dmc_ondemand。没有调频，没有替换正式程序、修改 3A 或切换系统。板端日历有偏差，日期按采集主机记录，时长和帧率用单调时钟计算。

[候选和构建摘要](identity.json)对应[包内 12 项清单](package.sha256)。主机上传、两端校验、设备探测和恢复命令的退出码及原始输入输出哈希在[执行索引](commands.csv)。交互式连接发起控制器返回 0，仅代表已启动。控制器在 G00 程序返回 0 后因汇总异常退出，[事件序列](events.jsonl)保留错误行。GAP 的 `frames` 是整数，推理统计中同名字段是表。输出进度时错误地访问整数的 `get` 方法。修订的测试脚本只输出通用状态和分段结果文件名。[格式回归](format-check.json)中 G00 来自本轮记录，其余为模拟字段。修订不会改变本轮已执行动作和结果。

[停服原始输出](after-stop.log)显示采集退出 0，编码与归还错误为零。主管因原有一组待处理的零字节文件报告失败。停前、停后及恢复后核对了同一对文件的路径、inode、大小、mtime 和内容摘要。旧文件全部保留。读取文件清单的第一次检查因 `head` 提前关管道返回 141，改用读完整个流的 `sed` 后返回 0。未改动录像目录。

[恢复检查](board.log)与[内核增量](kernel.log)包含原启动健康记录、本次进程和看门狗退出状态。记录末尾的 inactive 指一次性看门狗。控制器在异常退出路径恢复了 entrance30，媒体拓扑一致，3A 保持同一进程，正式包与配置校验通过，当前启动有 ready，下一次选择 `armed=default`。保留原有 NeedDaemonReload 记录，未执行 reload。板端 librga 报告兼容模式，内核也有 `rga2: unknown ioctl cmd!`，测试前已有相同信息。下述验回不等于已解决 RGA 兼容性。

[原服务连续状态](restore-status.jsonl.gz)含 63 个快照，62.264832340 秒新增 1,868 帧，30.000884 FPS，采纳数增加 934，按有效采纳时钟为 15.000245 Hz，序号缺口、编码和归还错误均为零。[本次 RTSP 解码](restore-preview.log)含 31 帧，90 kHz PTS 步长 2993–3008。保留混在标准输出的 RGA 提示，按完整帧校验行识别。只读复算见 [verify.py](verify.py)，在当前目录执行 `python3 -B verify.py`。只验证本轮已取得的证据。

原始脚本、执行参数、身份校验及未脱敏日志另存于私有证据目录。公开副本提取相关行，省略绝对试验路径、启动标识及录像名称，设备日志不包含图像或视频。各自保留前一阶段冻结输入。[本轮校验清单](SHA256SUMS)覆盖本目录文件。
