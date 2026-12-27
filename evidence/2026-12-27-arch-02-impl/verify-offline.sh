#!/usr/bin/env bash
# Fresh source exports only. No camera access, service or frequency changes.
set -euo pipefail
export LC_ALL=C.UTF-8 PYTHONDONTWRITEBYTECODE=1
umask 077
ulimit -c 0
E=$(cd "$(dirname "$0")" && pwd)
base=$(realpath "$1")
R02=$(realpath "$2")
R03=$(realpath "$3")
d=$(realpath "$DEPS")
cc="$ARM_CC"
cxx="$ARM_CXX"
test "$base" != "$PWD"
for path in build arm-check compat-check wire-check compare evrec r02-host.json r03-host.json; do
    if [ -e "$path" ]; then echo "use a new source export: $path" >&2; exit 1; fi
done
export INCS="-I$d/usr/include -I$d/usr/include/rga -I$d/root/npu/3rdparty/rknpu2/include"
export LD_LIBRARY_PATH="$(dirname "$cxx")/../lib"
sysroot=$("$cc" -print-sysroot)
arm() (
    make -j2 CC="$cc" CXX="$cxx" INCS="$INCS" LDFLAGS="-L$d/lib -Wl,-rpath-link,$d/lib/aarch64-linux-gnu" "$@"
)
sha256sum --strict --quiet -c "$E/source.sha256"
(cd "$base" && sha256sum --strict --quiet -c "$E/base.sha256")
(cd "$R02" && sha256sum --strict --quiet -c "$E/r02.sha256")
(cd "$R03" && sha256sum --strict --quiet -c "$E/r03.sha256")

echo BASE_START
make -j2 INCS="$INCS" test-frame test-selfpath test-detector test-entrance-next test-ready-exec
echo BASE_HOST_OK
make -j2 INCS="$INCS" test-event-media test-supervision test-delivery-queue test-journal test-rtsp-clients
echo BASE_REGRESSIONS_OK
arm entrance-next
(cd build/entrance-next && sha256sum -c --strict SHA256SUMS && cat SHA256SUMS)
sha256sum -c --quiet --strict source.sha256
echo BASE_ARM_OK
python3 tests/integration/observe_options.py qemu-aarch64-static -L "$sysroot" -E "LD_LIBRARY_PATH=$d/lib:$d/lib/aarch64-linux-gnu" build/entrance-next/evrec
mkdir arm-check
flags=(-ffunction-sections -fdata-sections -O2 -Wall -Werror -pthread -DHAVE_RGA -DHAVE_RKNN)
cc_test() { "$cc" -static -std=c11 "${flags[@]}" "$@"; }
cxx_test() { "$cxx" -static -std=c++17 "${flags[@]}" "$@"; }
cc_test tests/unit/test_inference_policy.c src/detect/{result_match,acceptance}.c src/event/policy.c -o arm-check/accept
cc_test tests/unit/test_run_policy.c -o arm-check/plan
cc_test tests/integration/replay_results.c src/detect/{result_match,acceptance}.c src/event/policy.c -o arm-check/replay
cxx_test -Wextra tests/unit/test_yolo_layout.cpp src/detect/yolo.cpp -o arm-check/layout
cxx_test -Wextra $INCS tests/unit/test_detector.cpp src/detect/{yolo,rga_preprocess,rknn_session}.cpp -lm -o arm-check/detector
"$cc" "${flags[@]}" $INCS -c tests/unit/test_yolo_equivalence.c -o arm-check/historical.o
cxx_test arm-check/historical.o src/detect/yolo.cpp -Wl,--gc-sections -lm -o arm-check/historical
for t in accept plan layout detector historical; do
  readelf -h arm-check/"$t" | grep 'Machine:.*AArch64'
  timeout 120 qemu-aarch64-static arm-check/"$t"
done
printf '%s\n' '#!/bin/sh' 'exec qemu-aarch64-static "$(dirname "$0")/replay" "$@"' > arm-check/runner
chmod u+x arm-check/runner
sha256sum arm-check/{accept,plan,layout,detector,historical,replay}
echo ARM_CHECK_PASS

make build/host-next/replay_results
function dataset() { if [ "$1" = r02 ]; then echo "$R02"; else echo "$R03"; fi; }
for revision in r02 r03; do
    python3 tests/integration/replay_results.py "$(dataset "$revision")" --revision "$revision" > "$revision-host.json"
    cat "$revision-host.json"
    python3 tests/integration/replay_results.py "$(dataset "$revision")" --revision "$revision" --tool arm-check/runner > "$revision-arm.json"
    cmp "$revision-host.json" "$revision-arm.json"
    echo PASS_REVISION_"$revision"
done
for revision in r02 r03; do
    if [ "$revision" = r02 ]; then other=r03; else other=r02; fi
    if python3 tests/integration/replay_results.py "$(dataset "$revision")" --revision "$other" >"$revision-wrong.log" 2>&1; then exit 7; fi
    grep 'not the frozen S12' "$revision-wrong.log"
done
echo PASS_REVISION_GUARDS

"$cc" -O2 -Wall -Wextra -Werror -c tests/board/segment_faults.c -o arm-check/segment_faults.o
"$cc" -std=gnu11 -O2 -Wall -Werror -static tests/unit/test_frame.c src/capture/frame.c -o arm-check/frame
qemu-aarch64-static arm-check/frame
sha256sum --strict --quiet -c "$E/source.sha256"
echo PASS_EXTRA_ARM

mkdir compat-check
gcc -O1 -Wall -Wextra -Werror -Itools tools/tests/test_evrec_metrics.c -o compat-check/metrics
gcc -O1 -Wall -Wextra -Werror -pthread tools/tests/test_evrec_pipeline.c -o compat-check/pipeline
timeout 10 compat-check/metrics compat-check
timeout 15 compat-check/pipeline
timeout 30 python3 tools/tests/test_evrec_detection_policy.py
arm evrec
readelf -h evrec |grep 'Machine:.*AArch64'
sha256sum evrec
sha256sum --strict --quiet -c "$E/source.sha256"
echo PASS_COMPAT
bash "$E/messages.sh" "$base" "$cc"
bash "$E/compare.sh" "$base" "$PWD" compare
bash tools/ci/check-native.sh x86_64
sha256sum --strict --quiet -c "$E/source.sha256"
echo PASS_NATIVE_CI
export ASAN_OPTIONS=detect_leaks=1:halt_on_error=1
export UBSAN_OPTIONS=halt_on_error=1:print_stacktrace=1
flags='-fsanitize=address,undefined -fno-sanitize-recover=all -fno-omit-frame-pointer -fno-pie -no-pie -g'
make -j2 HOST_NEXT=build/asan HOST_CC="gcc $flags" HOST_CXX="g++ $flags" INCS="$INCS" test-detector test-selfpath test-inference
gcc $flags -std=gnu11 -O1 -Wall -Werror -fdata-sections -ffunction-sections -DHAVE_RGA -DHAVE_RKNN -pthread $INCS -DENTRANCE_NEXT tests/unit/test_confirmation.c src/storage/volume.c src/event/{policy,preroll}.c src/storage/{segment_writer,segment_io,journal}.c \
  src/detect/{selfpath,acceptance,result_match}.c src/health/side_trace.c -Wl,--gc-sections,--wrap=clock_gettime -lm -o build/asan/test_confirmation
ffmpeg -nostdin -loglevel error -f lavfi -i testsrc2=size=1280x720:rate=15 -frames:v 1 -c:v libx264 -preset ultrafast -qp 16 -f h264 build/asan/event-idr.h264
for i in {0..12}; do
    timeout 20 build/asan/test_confirmation build/asan/event-idr.h264 "$i"
done
sha256sum --strict --quiet -c "$E/source.sha256"
echo PASS_EXTRA_SANITIZERS
echo PASS_OFFLINE_REPRODUCTION
