# entrance30 双版本离线验收

比较已发布的 S26（R）和固定构建（M），再独立核对原服务恢复。工具只读取本地证据。唯一实时操作是 [status_v4.py](../../tools/validation/entrance/status_v4.py) 连接调用方指定的本机监督器状态套接字。它不发控制消息。工具不会启停服务、部署、连接远端、打开相机或读取视频。

## 复测工具

从仓库根目录运行。Linux 需 Python 3.8 及以上和支持 C++17、ASan 与 UBSan 的 g++。Linux 用例会创建短期的本地测试套接字，并用项目实际 C++ 发布器的普通版和插桩版核对 ABI。[双架构 CI](../../.github/workflows/host-static.yml) 在原生 x86_64 和 AArch64 上执行同一套用例。未发现用例、出现跳过或执行失败均会阻止该作业通过。

```bash
tool=tools/validation/entrance
python3 -B -m unittest discover -s "$tool" -v
```

要先查看一组完全合成的输入，可在新目录生成 host 模拟数据。这里的 locks 是下一节生成的两个清单。示例中的名义速率、包头、动作时间、媒体摘要、解码结果和恢复状态都是测试夹具。

```bash
PYTHONPATH="$tool" python3 -B -c 'from pathlib import Path; from test_compare import fixture; fixture(Path("example"), Path("locks"))'
python3 -B "$tool/compare.py" locks example example-output
```

## 固定输入

[正式清单](../../tools/validation/entrance/s26.sha256) 取自发布记录 `f4f0fc3fcb06a8563088274cd53c6338538ee067:evidence/2026-12-15-ssrc-release/installed.sha256`。它锁定 S26 发布时的 12 个文件，不证明当前板端仍匹配。独立可信的 `approved.sha256` 应来自同一源码树和 SDK 条件下审核过的构建，不能从待验包自身导出。保留原始 LF、顺序和文件名。

```bash
python3 -B "$tool/manifest.py" freeze "$tool/s26.sha256" candidate.tar.gz approved.sha256 locks --source 1a78937116faa622458ee4a5061ac99e84458a2f
python3 -B "$tool/manifest.py" verify /path/to/unpacked-release approved.sha256
```

示例 SHA 只用于该提交的构建。输入归档为 gzip tar，根下只有 8 个可执行文件、4 个 config/*.env、SHA256SUMS 和 config.sha256，无目录占位项、别名、重复项和链接。按文件名逐项比较、核配置和 ELF 架构。verify 只读已知路径，不扫描录像目录。在独立证据目录另存源码归档、工具链、头文件、依赖及模型摘要、构建命令、各 ELF 的 readelf -W -h -l -d -V 输出。冻结结果和观测数据分开保管。摘要提供一致性检查，来源可信度仍需由操作者确认。

## 采样与数据准备

板侧须另获授权。以下命令只适用于已获准、已有运行实例的独立窗口。使用与监督器相同的有效 UID。PID 来自已核实的 camera_service，不能沿用上轮 PID。各轮使用空的私有输出目录。连续记录覆盖预热、空载、触发、冷却和最后一次交付后的新巡检。这里按每秒一次、示例总长 300 点，空载保持至第 115 点完成，随即按动作表测试。

```bash
python3 -B "$tool/status_v4.py" "$PID" --count 300 > capture.jsonl
head -n 115 capture.jsonl > steady.jsonl
tail -n +116 capture.jsonl > load.jsonl
```

恢复后在正式预览核验完成、两路测试客户端均断开时，再单独记录 63 点。

```bash
python3 -B "$tool/status_v4.py" "$RESTORED_PID" --count 63 > progress.jsonl
```

每点保存 boot ID、UID、SO_PEERCRED、进程、单调时间和墙钟、原始 616 字节消息。仅接受小端、v4 监督器和内嵌 v3 进度。缺少端点、截断、异常退出时保留原始输出和退出码，不能补行。采样器不验证外部操作记录。原视频留在源端，只用获准的脱敏导出数据。

## 证据目录 · schema 1

见[完整示例生成器](../../tools/validation/entrance/test_compare.py)和[媒体字段示例](../../tools/validation/entrance/test_media_checks.py)。实际核验需要操作者提供现场记录和独立工具导出，不能把示例切换为 board 或回填缺项。

| 相对路径 | 来源与约定 |
| --- | --- |
| run.json | kind 为 host-simulation 或 board，分别标示主机夹具和实板原件 |
| transition.json | 按 [STEPS](../../tools/validation/entrance/compare.py) 的 11 个阶段依序记录 step、ok、mono_ns。包含守护就绪、空闲、正式停服请求及释放、R/M 各自启动和释放、原服务重启与就绪、撤守护。资源未释放时停止后续测试，失败和中断照实记，禁止补写成功 |
| R、M、restore 各自的 context.json | schema、kind、role、instance、port、parameters 按 PROFILE 记录有效配置。boot_id、aiq_instance、media_sha256、libraries_sha256、unit_sha256、governor、cpu_list、clients、scene 描述同板同条件。分别核验拓扑、运行库、原单元与覆盖项摘要，clients 为客户端组合及版本。另存原始 argv、温度、频率和负载，人工复核测试可比性 |
| 三组各自的 observed.sha256 | 按锁定清单同顺序对实际运行包 12 个文件重新计算，不复制包内清单。核实运行路径与 PID，独立校验同级程序，禁止混用 |
| R 和 M 各自的 steady.jsonl、load.jsonl | 同一份连续捕获按上述边界划分，启动目录私有、端口均为 18596、未启用逐帧记录。两组依次运行 |
| rtsp/sessions.json 与三份同名 CSV | primary、secondary、reconnect 为两个同时在线的 TCP 客户端及第二路重连。导出 SETUP 的 transport 值、play_ns、end_ns、严格解码统计。samples 取 v4 中实际采样时刻 preview_ns 及 clients，去除重复旧样本。CSV 仅存 header_hex 和 payload_len，前者包括固定 RTP 头与 NAL 首字节或 FU-A 两字节，后者是全部 RTP 负载长度 |
| events/index.json 和三个事件各自的 .json、.packets.csv、.delivery.json | 独立导出动作时刻、触发来源、IDR 检查、原始视频字节数、源和输出 SHA256、两次严格软件解码统计、积压与临时文件数。保留原始元数据和包表字节以复算摘要。时刻统一用板端 CLOCK_MONOTONIC 纳秒，包表相对毫秒只在同一事件内使用 |
| restore/context.json 额外字段与 preview.framemd5、progress.jsonl | 原单元已就绪、无 inflight、armed=default、无额外重启、preview_exit 为零、preview_instance 匹配。8554 新连接实际解码 31 帧，时间基准 1/90000。framemd5 直接写独立文件，避免厂商库标准输出混入 |

## 判定

1. 空载跳过 20 秒，取首个足 90 秒的窗口，主路用 completed 与 complete_ns，采纳用 accepted 与 valid_ns。分别要求 29.9–30.1 FPS、14.9–15.1 Hz。带载另列速率，核对跨窗身份与增量，不能据此推算逐帧覆盖或 P99。
2. 每组三个独立事件，依次为无预览、双预览、录像中第二路重连。每次等冷却和预录就绪。主、次预览各严格解码至少 180 帧，至少三个连续双在线采样。按 preview_ns 核对全部有效 v4 采样的 PLAY 人数，三个事件都需要现场采样，第三个事件需覆盖断开前和重连后。对照每条连接的 SSRC、序号、单 NAL、分片、时间戳和完整访问单元。
3. 分别核验事件、回执、四个摘要、帧数、前情、交付排空与归档巡检。closed_ns 可由对应 target_left 的 cooldown_until_ns 减去配置的 2 秒冷却取得。精确后录需要独立的 last_hit_ns。当前正式状态未提供该字段，缺少时省略它并保留 postroll 为 UNVERIFIED，不能用人员离开时刻代替。合成夹具单独覆盖完整与缺失路径。
4. 末次巡检不得早于首次观测到第三次交付完成且队列排空的时刻。恢复核验使用 S26 清单、同实例的 63 点和 29 个有效预览步长。首次维护预算 40 分钟，至少留 10 分钟恢复。报告给出停服请求至正式就绪的时间。
5. 离线运行 `python3 -B "$tool/compare.py" locks run result`，结果目录必须是新路径。report.md 和 summary.csv 并列展示两版，results.json 保留数据和原因。退出码 0 为全部满足，1 为检测到失败，2 为未验证或输入不可用。任一错误、缺证或不可比都不能放行。隔离结果不覆盖候选的正式 8554 入口、升级部署、跨段、持续负载和硬件故障注入。
