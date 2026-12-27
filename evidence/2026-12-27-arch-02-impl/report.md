# ARCH-02　相机推理、观测与事件分层验收

**本地开发自测通过，实板与产品发布待验。** 入口服务保持 `latest15`、标准 SDK 输出和每作业 RGB 均值检查。新增的 NC8 直读与 RGB 抽样只能在录制程序显式观测模式运行。观测分支不允许触发录像。该结论只覆盖本目录的源码与构建。早期的设计复核记录保留了实现前的状态。

[架构图与边界](../../docs/improvement/arch-02-camera-inference.md) · [设计期证据](../2026-12-27-arch-02/report.md) · [修改清单](scope.csv) · [原始日志](test.log) · [逐段数据](raw.csv) · [校验清单](SHA256SUMS)

## 判据和结果

| 条件 | 结果 | 判定 |
|---|---|---|
| 正式入口与默认行为保持 | 启动器、主管、交付等 7 个程序与 4 份配置同基线的 SHA-256 相同。检测器旧夹具与 10 个原有录像场景的 11 份标准输出逐字节一致。[输出原件](stdout.log) · [产物](products.csv) | PASS |
| 层之间仅共享必要数据 | RGA 只借用视图，采集先回队再推理。副路消息按值传递，进程管理通过只读回调发布 CSV。v3 进度包 448 字节、副路消息 144 字节、检测值 40 字节。基线、候选在 x86_64 与 AArch64 均核对字段偏移。[布局原件](wire.log) | PASS |
| 仅显式进入观测模式 | ARM64 QEMU 下检查 32 条 CLI 输入，包括帮助、8 个合法组合到达错误模型拒绝点、未知参数值、重复配置、空设备、双槽、手动触发。没有相机和有效模型。基于 SDK 替身另测合法摘要、缺少摘要和摘要错误 | PASS |
| 后端独立和所有权 | SDK 与 NC8 分别用 full、sampled，各 31 作业。NC8 每代绑定 9 份输出，每作业同步 9 份，不调用标准输出借还。56 处调用失败、11 个布局或内存异常、11 个销毁失败逐个注入。旧路径另注入 94 处失败。部分绑定可清理，失败不发布旧命中，重复关闭不重试已归还资源 | PASS |
| 布局与判决一致 | 主机标量和 ARM64 NEON 替身各自通过 70 组布局比较，逐项对照 14,871 个有序框，拒绝 111 个非法输入。旧解码器交叉对照另有 20 组、510 个框。合成张量检验布局与框语义。测试程序和交付 ELF 中均生成了 NEON 归约指令。[反汇编摘要](layers.log) | PASS |
| 诊断不污染业务 | `-1` 缺值和全黑的 `0` 分开统计。全量与抽样的缓存同步和作业次数一致。三份 CSV 轮转上限及写满错误有计数，延后判决不重复记。采纳时钟单测覆盖批量同刻、换代、无效时间与停顿 | PASS |
| 事件隔离与旧规则 | [13 个写入器场景](event-cases.csv)中，原有 10 个场景按原判据开段或拒绝，3 个观测场景各有一次模拟确认，业务连击、在场时间、开段和封口均为零。使用实际的匹配代码、预录和写入器，媒体来自 FFmpeg 合成夹具 | PASS |
| r02 与 r03 分开回放 | 两份固定摘要均逐文件核验。互换输入时明确拒绝。主机与 ARM64 输出分别逐字节相同。[r02](r02-result.json) · [r03](r03-result.json) | PASS |
| 回归和失效清理 | 帧、编码归还、预录、RTSP、监管与恢复、交付队列、分段及日志回归通过。无 legacy 的主机检查、ASan/UBSan 和 SDK 替身附加内存检查通过。两个用于验证检查工具的故障程序均按预期返回 1。[回归原件](regression.log.gz) | PASS |
| 两个交付独立 | 在临时源码副本用三方预演叠加 GAP-01 r01。两处重叠代码均无冲突。组合状态通过分类、事件、推理、r03、CLI 和 ARM64 构建。此项没有创建合并提交。[预演输入](merge-preview.csv) · [组合清单](combined.sha256) | PASS |
| 从完整导出复跑 | 重新校验输入，复跑[离线脚本](verify-offline.sh)，独立构建的 12 份交付文件与候选[逐字节相同](products.log)。[复跑原件](reproduction.log.gz) | PASS |
| 新 ELF 在 #68 的正确性、性能和恢复 | 当前设备状态、模型、内核、时钟、视频与 IRQ 未采集。本轮没有访问设备 | 未执行 |

## 如何读这些数字

主线基准为 `2a185027c6a8603d7d9fcf550c57581b4e659de2`。候选是同一基线上未提交的 [51 个工程文件](code.sha256)，包括构建、实现、工具兼容入口及测试。构建及回放输入分别列在 [基线](base.sha256)、[候选](source.sha256)、[r02](r02.sha256) 和 [r03](r03.sha256)。开发、自测、复核均由同一助手完成。此次没有独立人员验收。

| 记录来源 | 主帧 | 采纳 | 主动跳过 | 重新起算 | 额外检查 |
|---|---:|---:|---:|---:|---|
| r02 的 12 段旧流 | 41,849 | 41,711 | 82 | 12 | 保留当时观测问题，回放只检查结果匹配 |
| r03 的 15 段流 | 52,308 | 52,185 | 53 | 15 | 固定相位选中 26,093 条，按采纳时刻核对 345 个至少 5 秒的窗口 |

表中是有帧表的整段数据，含预热与边界。主帧与采纳次数的差包含首尾未配对，不能直接当作驱动丢帧。新代码的频率窗口用同代相邻端点的采纳数差除以有效时刻差，原主路完成时钟继续用于主路。没有新采纳时依赖健康与静默检查，不能用上一窗速率代表当前进度。

r03 实时段没有人员命中。历史 46 个采样判决中的 5 次命中为 292、294、296、298、300，使用合成时钟在 296 达到三连击。另插入 45 个明确为合成的阴性结果后，逐条计算的最长连击只有 1，固定相位投影仍在 296 模拟确认。两种做法对人员进出的召回与误报需要独立测量。历史实验的服务时间和吞吐不能作为新产品的性能结果。

## 复现与失败修订

Linux x86_64 5.4.0-216，GCC/G++ 9.4，GNU Make 4.2.1，AArch64 Rockchip GCC 9.3，QEMU 4.2.1。编译使用同一套 RGA、RKNN 与 MPP 头文件及 ARM64 运行库。主机执行 SDK 替身，QEMU 执行 AArch64 指令及参数校验。未在板上运行，无新的频率设置或性能测量。

在 Linux 源码根目录运行以下命令。导出环境变量 `DEPS` 指向包含 usr/include、root/npu 和 lib 的 SDK 依赖包，`ARM_CC` 和 `ARM_CXX` 指向上述交叉编译器，三个路径均用绝对路径。另需 ffmpeg、Python 3、GNU Make、qemu-aarch64-static。将 `R02` 和 `R03` 分别指向保存的 `2026-12-27-npu-01-direct` 和 `2026-12-27-npu-01-observation` 证据目录。可仅提供清单列出的原始元数据，两个目录均需保留各自原版 `SHA256SUMS`。无需原始视频或设备。

```bash
set -euo pipefail
# Linux x86_64, from the candidate tree. ARM_CC and ARM_CXX are absolute paths.
: "$DEPS" "$ARM_CC" "$ARM_CXX" "$R02" "$R03"
base=2a185027c6a8603d7d9fcf550c57581b4e659de2
E=evidence/2026-12-27-arch-02-impl
(cd "$E" && sha256sum --strict -c SHA256SUMS)
sha256sum --strict -c "$E/code.sha256"
R02=$(realpath "$R02")
R03=$(realpath "$R03")
export DEPS ARM_CC ARM_CXX
work=$(mktemp -d)
mkdir "$work/base" "$work/next"
git archive "$base" -- Makefile src tools tests config deploy legacy | tar -xf - -C "$work/base"
cut -c67- "$E/source.sha256" >"$work/paths"
printf '%s\n' "$E" >>"$work/paths"
tar -cf - -T "$work/paths" | tar -xf - -C "$work/next"
(cd "$work/next" && bash "$E/verify-offline.sh" "$work/base" "$R02" "$R03")
echo "$work"
```

[逐轮退出码与原始摘要](commands.csv)区分通过、预期失败和实际失败，可对照[分轮命令](commands.sh.txt.gz)及[环境与依赖](environment.log)。公开日志只替换本机目录前缀，保留原始命令及输出的 SHA-256。候选通过的判据为脚本正常退出、原有断言全过、每轮输入摘要与预期计数匹配、跨架构结果与冻结夹具对照一致。[早期失败日志](iterations.log.gz)记录了以下修订。

- 测试先行的编译失败覆盖缺少拆分模块、运行计划、设备后端、观测回调、校验入口和回放接口。按原用例重新验证。参数反例发现重复策略可覆盖先前选择，已在观测入口拒绝重复策略与设备。
- 原检测夹具间接依赖 RKNN 类型声明，移除头文件耦合后编译失败。[对照脚本](compare.sh)为两边显式引入相同 SDK 声明，仅把原确认夹具收尾的实时读钟固定为同一时刻。旧版指标、队列入口和策略用例另测通过。[布局探针](messages.sh)首轮缺 GNU 扩展声明，补入后两平台重跑。对照目录位于候选树内时，旧夹具曾误引用候选源码并在链接时失败。修正为从标准输入编译，在两组分别核对编译器生成的依赖清单。[首轮复跑记录](reproduction-failed.log.gz)与修正轮分开保存。
- 复用存储模块的摘要检查使三个无关程序的产物变化。诊断阶段用非 PIC 对象探测共享链接失败。最终保留原录像日志实现，校验器通过已打开的文件描述符和系统 sha256sum 独立核对模型。没有新增常驻进程。观测需要系统提供 /proc 和 /usr/bin/sha256sum。
- 复跑脚本通过后，首版汇总按文件名读取最后一个摘要，把单独编译的旧版 evrec 当成了产品。已限定产品清单范围，另对两个 build/entrance-next 目录的清单和 12 个文件逐个直接比较。根目录的兼容目标不参与交付。
- 代码重叠预演中调整了 Makefile 头文件声明位置。组合验证只使用同一基线上的固定源码输入。共同修改的五个文件中只有工作日志的追加位置冲突。合入时保留两个任务的记录，复测最终合并结果。

## 实板未执行项与下一步判据

以下是另获测试窗口后才可使用的观测冒烟命令，仅做过 Bash 语法检查。先核对 #68、IMX415 拓扑、3A 正常、无人预览、无在录，按单独授权完成原包校验、恢复保护与采集端释放。不得与正式流并行。用独立候选目录，设置 `LAB` 为已批准、空闲充足的录像卷试验目录。该命令不修改服务或频率。逐组人工复核前一组输出后方可继续。

```bash
set -euo pipefail
: "${LAB:?approved isolated directory on recording volume}"
test -d "$LAB" && test -x ./evrec && test -x ./resolve_camera
sha256sum --strict -c SHA256SUMS
model=$(sed -n 's/^MODEL=//p' config/final-demo.env)
echo "722d3aca582872b1b9a22ccc7cb3fee48e4c97fe725fcd138655db5ff7d1210d  $model" | sha256sum --strict -c -
main=$(./resolve_camera imx415-isp)
side=$(./resolve_camera imx415-isp --selfpath)
test -c "$main" && test -c "$side" && test "$main" != "$side"
run=$(mktemp -d "$LAB/arch02.XXXXXXXX")
uname -a >"$run/kernel"
dmesg >"$run/dmesg.before"
cat /proc/interrupts >"$run/irq.before"
v4l2-ctl -d "$main" --all >"$run/main.before"
v4l2-ctl -d "$side" --all >"$run/side.before"
run_trial() {
    local dir="$run/$1"
    mkdir "$dir"
    timeout --preserve-status -k 8s -s TERM 100s ./evrec -d "$main" -o "$dir/event" \
        -w 1920 -h 1080 --fps 30 --gop 15 --encoder-input dmabuf --recover 0 \
        --detect --model "$model" --det-score 0.45 --det-frames 3 --detect-every 1 \
        --npu-input dmabuf --detect-selfpath "$side" --selfpath-contiguous --selfpath-poll \
        --selfpath-observe --selfpath-policy "$2" --selfpath-output "$3" --selfpath-mean "$4" \
        --frame-metrics "$dir/main.csv" >"$dir/stdout" 2>"$dir/stderr"
    grep -E '^(selfpath observe|observation )' "$dir/stderr"
    grep -E '^observation accepted=[1-9][0-9]* .*worker_fault=0$' "$dir/stderr"
    wc -l "$dir"/main*.csv
}
run_trial reference latest15 sdk full
# Only in an authorized comparison after the reference passes its checks.
# run_trial sample latest15 sdk sampled
# run_trial native latest15 nc8 sampled
# run_trial fullrate latest nc8 sampled
dmesg >"$run/dmesg.after"
cat /proc/interrupts >"$run/irq.after"
```

检查主路帧率和序号、编码与归还错误、主路持有 P99、每代 DQ/Q、主动跳过和结果年龄、同源覆盖率、采纳时间窗、诊断缺值、内核增量与收尾状态。观测必须有有效采纳且无业务触发、无新录像、无进程异常与资源归还失败。完整日志须先排除写满和截断，单次冒烟不能替代同输入模型等价、同条件短测和 600 秒持续性验收。

仍缺默认调频、真实 ISP 与 RKNN 同步、断流重开、人员正负样本、真实写盘、双客户端和热稳态证据。正式事件与交付需要另用允许触发的参考档验证。结束后另验原包、原频率策略、服务健康、实流和下次选择 `armed=default`。失败时停止扩大测试并保留现场。本轮未发布候选，回退只需继续使用原包及默认配置。
