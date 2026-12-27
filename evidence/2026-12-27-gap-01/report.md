# GAP-01　主路采集缺帧分类验收

**本地验收通过，未实板验证。** 受监督与直接运行已共用采集历史。旧健康状态中的 `gaps` 继续表示同代异常次数。新增统计区分正向缺号、重复、倒退和恢复边界。只有显式启用同源内核证据时才给出 ISP 压力或链路异常提示。分类保存在 `evrec` 日志，未变更状态协议或网页。

[字段及边界](../../docs/improvement/gap-01-capture.md) · [代码哈希](code.sha256) · [测试原件](test.log) · [原始计数](raw.csv) · [退出码与私有原件摘要](commands.csv) · [证据校验](SHA256SUMS)

## 验收判据

| 检查项 | 实际结果 | 判定 |
|---|---|---|
| 同输入、同代原口径保持 | 12 帧脚本受监督前后均为 7 次，直接运行由 0 修复为 7。5 次正向事件共缺 8 个序号，重复 1、倒退 1。另有 1 次重开，首帧和连续回绕无误报 | PASS |
| 归因有据且互斥 | 主机模拟内核记录，8 次事件中 ISP 压力 2、链路错误 1、冲突 1、未知 2、重复 1、倒退 1。缺号 9，重开边界 1。[逐项断言](../../tests/unit/test_capture_gaps.c) | PASS |
| 无证据不猜测 | 时钟退化、未来时间、间隔过长、同窗两类报错、外部设备、用户态消息、日志读满预算和截断均有用例。正向缺口无证据归未知 | PASS |
| 设备故障不阻断采集 | [主机系统调用替身](../../tests/unit/test_capture_gap_source.c)验证默认不开设备、设备名与总线匹配、拒绝访问、seek 失败、EPIPE、无提前读取、重开换设备与句柄回收 | PASS |
| 旧板记录不误报 | r03 的 15 段主路元数据共 52,308 帧，每段从头建立历史。两种启动方式各回放一遍，逐行计数均为零。[输入摘要](inputs.csv)和[分段结果](replay.csv) | PASS |
| 边界与计数守恒 | 种子 3568，各 30,000 行、482 个跨代边界，逐次与独立计算比较。包含连续回绕、接近半空间大跳和多次重复。[复算](random.sh)和[输出](random.log) | PASS |
| 相关回归 | 基线与修复版均跑帧归属、副路、检测、事件、预录、编码输入、主管、交付、就绪、日志和 RTSP 客户端。x86_64 原生普通与 ASan/UBSan 流程通过，两项预期错误样例均返回 1 | PASS |
| ARM64 构建与替身 | 8 个程序、4 份配置清单校验通过，只有 evrec 变化。QEMU 运行分类与设备替身用例通过。[产物](products.csv) · [构建](build.log) · [ARM 输出](arm.log) · [诊断](arm-stderr.log) | PASS |
| #68 设备采集、真实日志相关性、用户态持有与恢复 | 未登录设备，未测当前内核、时钟、帧率、录像交付和恢复。此项不算通过 | 未执行 |

## 改动与复现

基线 `2a185027c6a8603d7d9fcf550c57581b4e659de2`，候选为其上的未提交文件。改动为 [Makefile](../../Makefile)、[采集主循环](../../src/recorder/evrec.c)、[序号规则](../../src/capture/sequence.h)、[接口](../../src/health/capture_gaps.h)、[诊断实现](../../src/health/capture_gaps.c)、两项单测与[主循环回放](../../tests/integration/replay_capture_gaps.c)。说明入口在 README、docs/improvement 的索引、工作日志和 GAP-01 说明。未改写原档或 NPU 候选。

Linux x86_64 5.4.0-216，GCC/G++ 9.4，GNU Make 4.2.1，AArch64 Rockchip GCC 9.3，QEMU 4.2.1。驱动依据来自编译 VM 的 4.19.232 SDK，和当前设备版本分开。无实板调频，无性能收益声明。

旧版只在 `report_progress` 活跃时更新 epoch。直接运行未启用该通道，第一次 STREAMON 后采集代为 1，而进度结构中仍为 0。复现器从基线逐字取出原判断和赋值，只模拟进度上报、重开计数和输入，未运行旧板端二进制。[原判断](before.c.txt) · [输入](frames.txt) · [旧输出](before.log) · [漏计断言](before-cli.log)。旧分类契约检查返回 12，旧直接运行计数检查返回 1。新回放调用录制模块实际的有效帧入口。样例中的 isp、link 等名称是输入标签，未注入内核证据时这些行一律按未知处理。驱动证据另由系统调用和消息替身注入。

在候选根目录用带 Rockchip 头文件的 Linux 环境执行。下面使用 Bash，预设 `DEPS` 为 BSP 依赖目录，`ARM_CC` 与 `ARM_CXX` 指向匹配的交叉编译器。旧版示例编译所需的 channel.h 已核对与基线一致。

```bash
set -euo pipefail
E=evidence/2026-12-27-gap-01
sha256sum -c "$E/code.sha256"
R=$(mktemp -d)
cc -std=c11 -Wall -Wextra -Werror -O2 -I. -x c "$E/before.c.txt" -o "$R/old"
"$R/old" 1 < "$E/frames.txt"
"$R/old" 0 < "$E/frames.txt"
export RGA_INC="$DEPS/usr/include/rga" RKNN_INC="$DEPS/root/npu/3rdparty/rknpu2/include"
export INCS="-I$DEPS/usr/include -I$RGA_INC -I$RKNN_INC"
make -j2 INCS="$INCS" test-frame test-selfpath test-detector test-entrance-next test-ready-exec
make -j2 INCS="$INCS" test-event-media test-supervision test-delivery-queue test-journal test-rtsp-clients
for mode in 0 1; do build/host-next/replay_capture_gaps "$mode" < "$E/frames.txt"; done
bash "$E/random.sh"
bash tools/ci/check-native.sh x86_64
make -j2 CC="$ARM_CC" CXX="$ARM_CXX" INCS="$INCS" \
  LDFLAGS="-L$DEPS/lib -Wl,-rpath-link,$DEPS/lib/aarch64-linux-gnu" entrance-next
(cd build/entrance-next && sha256sum --strict -c SHA256SUMS)
for name in test_capture_gaps test_capture_gap_source; do
  opts=()
  if [ "$name" = test_capture_gap_source ]; then
    opts+=(-Wl,--wrap=ioctl,--wrap=open,--wrap=lseek,--wrap=read,--wrap=close)
  fi
  "$ARM_CC" -std=c11 -O2 -Wall -Wextra -Werror "tests/unit/$name.c" \
    src/health/capture_gaps.c "${opts[@]}" -o "$R/$name"
  qemu-aarch64-static -L "$("$ARM_CC" -print-sysroot)" "$R/$name"
done
(cd "$E" && sha256sum --strict -c SHA256SUMS)
```

[回归总日志](regression.log.gz)含基线、修复版、早期接口缺失的编译失败和原生 CI，替换了两处本机路径前缀。未替换的命令、输出和错误流按名称与 [commands.csv](commands.csv) 中的哈希保留在私有目录。首次采集工具版本时 `pipefail` 下 `head` 提前关管道，返回 141。改用读完输入的 `sed` 后返回 0。初始回归、增补时钟和延迟汇总、重绑测试均分轮留存。候选完整复验对应 `candidate1-*`，不是初始集成轮。

回放原件的 NPU-01 r03 清单 SHA256 为 `9664acee0cad403de402f1729bd4be0e9367122209ae6e5f778cefd15dabd670`。取每个目录的 main.csv.gz，校验 [inputs.csv](inputs.csv) 中的原件哈希。按行输出段名、epoch、driver_sequence、driver_timestamp_ns，空格分隔。两种模式分别启动新回放进程并核对总行数和每行计数。回放将 DQ 和完成时间设置为驱动标签加 1 和 2 微秒，不重演硬件延迟。

## 实板复验边界

仅供另行批准的 #68 独占窗口。须先复查当前槽位、健康、无客户端、无在录，保护正式服务、3A 和恢复路径。下列步骤从空闲设备、原 3A 正常、候选包已独立上传并校验、当前目录为候选包根目录开始。命令不包含停服、调频或部署。用第二次独立运行模拟一次 DQBUF EIO 前，需将故障注入也纳入当次授权。

```bash
set -euo pipefail
sha256sum --strict -c SHA256SUMS
echo "5f05406c5e7aaa0a5bc6ad21e1241fa0ae92c986242a197b870eae635138e9de  evrec" | sha256sum -c -
dev=$(./resolve_camera imx415-isp)
out=$(mktemp -d /var/tmp/gap01.XXXXXXXX)
printf '%s\n' "$out"
uname -a > "$out/kernel"
cat /proc/interrupts > "$out/irq.before"
dmesg > "$out/kernel.before"
run_gap() {
    local label=$1
    shift
    CAMERA_GAP_KMSG=rkisp-vir0 timeout --preserve-status -s TERM -k 8s 20s \
      ./evrec -d "$dev" -w 1920 -h 1080 -o "$out/$label" --fps 30 --gop 15 \
      --encoder-input dmabuf --recover 1 --frame-metrics "$out/$label.csv" "$@" \
      >"$out/$label.stdout" 2>"$out/$label.stderr"
    grep -E 'capture_gap|capture reopened' "$out/$label.stderr"
    wc -l "$out/$label.csv"
}
run_gap baseline
# 仅在相应授权且基线健康时另行执行
# run_gap reopen --fault-sim dqbuf:120
dmesg > "$out/kernel.after"
cat /proc/interrupts > "$out/irq.after"
```

检查采集帧率、序号、标记、每次 QBUF、内核增量和计数守恒。重开成功后首帧应新增一个边界，不跨代累加缺号。故障注入不能证明存在真实的链路错误。真实过载或链路异常需有对应驱动证据，禁止为验证而拔线或改变时钟。测试后另验正式包、频率策略、3A、#68 服务、实流和 `armed=default`。本轮没有执行上述板端命令。
