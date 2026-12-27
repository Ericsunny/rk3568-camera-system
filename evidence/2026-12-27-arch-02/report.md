# ARCH-02　目标架构与验收依据

**设计复核通过。** 现役入口继续使用主路 30 FPS 和副路 `latest15`。高频推理与事件选样分别准入。完成了实测复算、冻结规则回放和架构设计。本树只有文档与证据，未编写或部署新的架构实现。

[目标架构和迁移顺序](../../docs/improvement/arch-02-camera-inference.md) · [当前实现](../../docs/overview/architecture.md) · [逐段复算](raw.csv) · [历史输入索引](r03/source.sha256) · [输出原件](test.log) · [清单](SHA256SUMS)

## 范围与判据

| 检查项 | 证据与结果 | 判定 |
|---|---|---|
| 依据可追溯 | 复核 NPU-01 r03 原清单的 171 个文件和 ARCH-01 r01 覆盖层的 47 个文件。各自基线、当前主线和产品包分开记录 | PASS |
| 路径等价不被夸大 | [同输入头部哈希](r03/heads.csv)中 46 × 9 个张量、56,028,000 字节逻辑输出逐项一致。[历史判决](r03/decisions.csv)为 153 框、5 命中。验证的是该输入与模型 | PASS |
| 长短测分开复算 | [短段](r03/segments.csv)六个正式 F 逐帧段覆盖 16,200 帧，最差年龄 P99 为 52.596 ms。LF1 两种时钟各 588 个[滑动窗口](r03/hold-windows.csv)，采纳时钟均值 30.000670 Hz，最低 29.956327 Hz。长测无逐帧覆盖或年龄结论 | PASS |
| 测量不能改变推理规则 | [抽样记录](r03/sampling.csv)含热身与收尾，周期 15 的实例少读 73,214 次。逐帧日志与快照对齐 1,740 次，主路完成、结果采纳两套最大读数偏差为 0.016804、0.007177 Hz。[原判决](r03/decision.json)两套均通过 | PASS |
| 服务时间和帧龄分别报告 | [分段耗时](r03/stages.csv)共 16,194 笔 F 服务样本，244 笔超一帧，最长连续 4 笔。按 [B/F 配对结果](r03/pairs.csv)，均值与 P99 节省中位数 1.015904、0.749146 ms。B 并非正式输出实现 | PASS |
| 冻结策略兼容此批记录 | 从原候选构建策略与布局测试，70 个布局用例通过。15 段完整记录含 X 对照及热身、收尾。52,308 个主帧和 52,185 条已采纳结果逐条校对，53 次主动跳过、15 次重启连击。历史 46 帧配合合成时序，首次三连击在 296。[回放结果](policy-replay.json) | PASS |
| 高频与事件确认解耦 | 在六段 F 的完整记录中，20,896 条结果投影为 10,450 条同相位样本。连续三笔源标签跨度中位数逐段从 66.665 变为 133.331 ms。实测段均无命中，只能验证时序影响 | PASS |
| 可逐步集成 | 文档包含职责、数据所有权、输入输出、过载和停止、逐项切换、验收与回退。两图已在本地 Mermaid 11.12.0 和 Edge 渲染。和 GAP-01 的冲突预检只在日志末尾发现一处并发追加 | PASS |
| 新架构产品代码、硬件和发布 | 未实施。未把历史候选当作新版产品运行，未在本树构建新入口包 | 未执行 |

## 输入和命令

主线基线为 `2a185027c6a8603d7d9fcf550c57581b4e659de2`。变更为项目 README、docs/improvement 下的索引、工作日志、ARCH-02 设计、docs/overview/architecture.md 的链接和本目录证据。设计审查读取了当前录像主循环、采集与编码会话、副路 worker、RKNN 与 RGA、结果匹配、事件、写段、主管和监控。未写入任何旧工作树。

- NPU-01 r03 的原始 SHA256SUMS 摘要为 `9664acee0cad403de402f1729bd4be0e9367122209ae6e5f778cefd15dabd670`。原件来自 #68、IMX415 1080p30、640 × 360 副路、YOLOv8n 单模型 640 × 640、单 worker、单在途、latest、CPU/NPU/DMC 1800/1000/1560 MHz，无外部预览和事件写入。短测按[矩阵](r03/matrix.csv)预热 20 秒后计 90 秒。计时取相邻作业后一笔，每段 2,699 笔。F 的 S/D 段纳入逐帧评分，C 只计数。X 仅作诊断对照。
- ARCH-01 r01 基于 `1244c9d766f6a90b0ebcf5917a632419d11307d3`，覆盖层 SHA256 为 `54553e3dda0a4cdde59db28f7bc60ec27dfe1c9241ae99a49ce6606ea3f0dca4`。在该冻结输入的独立 Linux x86_64 副本运行 `make test-inference`，退出 0。只复用该版测试程序与规则。未将旧源码写回本树。
- 运行原件 `python -B crosscheck.py` 退出 0。回放驱动从 r03 清单逐项核对 15 对 main/side 数据，调用冻结的 `replay_results.live` 及 `historical`，退出 0。保留原脚本固定的 r02 身份校验，未用新版数据替换旧清单。初筛文件名同时匹配了 15 份 meta，按期望数量拒绝，改为精确两种文件名后复核。
- 在当前 Windows 工作区本地渲染 Markdown 和图。首次 npm 包清单拉取超时，改为读取官方固定版本 tarball 并核对 SHA512。首轮检查替换第一个图块后节点索引变化，检查器返回 1。修复选择方式后重跑通过。设计页六张表、两张图分别有 16 与 14 个节点，未发现页面横向溢出。未调用远端渲染或发布。

## 复算时序影响

在本证据目录执行。这里比较同一批结果上的两种取样方式，保留每段第一条结果的源序号相位。相位投影使用完整段，[输入列](cadence.csv.gz)由原表保留序号、标签、命中和作业号。该计算没有重新运行模型。

```bash
sha256sum --strict -c SHA256SUMS
python3 - <<'PY'
import collections, csv, gzip, statistics
groups = collections.defaultdict(list)
with gzip.open("cadence.csv.gz", "rt") as f:
    for row in csv.DictReader(f):
        assert int(row["hit"]) == 0
        groups[row["run"]].append((int(row["driver_seq"]), int(row["stamp_ns"])))
def span(rows):
    return statistics.median(b[1] - a[1] for a, b in zip(rows, rows[2:])) / 1e6
assert len(groups) == 6
for name, rows in groups.items():
    assert all((b[0] - a[0]) % 2**32 == 1 for a, b in zip(rows, rows[1:]))
    phase = [r for r in rows if r[0] % 2 == rows[0][0] % 2]
    print(name, len(rows), len(phase), span(rows), span(phase))
    assert (span(rows), span(phase)) == (66.665, 133.331)
PY
```

## 尚需验证

实际移植后的 ABI、默认输出逐字对照、所有失败出口、原生内存释放、默认频率和热稳态、多客户端并发、真实人员进出与录像交付、长期稳定性、降级与恢复均未验。上述边界需要产品实现和独立实板窗口。现阶段没有可在设备运行的 ARCH-02 二进制。没有采用运行时自动切档或并发多模型。
