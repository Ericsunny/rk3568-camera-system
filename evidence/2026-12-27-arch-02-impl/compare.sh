#!/usr/bin/env bash
# Compare the very same fixtures against baseline and candidate implementations.
set -euo pipefail
: "${INCS:?point INCS at the SDK includes}"
base=$(realpath "$1")
next=$(realpath "$2")
out=$(realpath -m "$3")
mkdir "$out"
for v in base next; do
    root=$base
    if [ "$v" = next ]; then root=$next; fi
    cd "$root"
    mkdir "$out/$v"
    dest="$out/$v"
    mkdir -p build/host-next
    flags=(-iquote "$root/tests/unit" -O1 -g -Wall -Werror -ffunction-sections -fdata-sections -pthread -DHAVE_RGA -DHAVE_RKNN)
    g++ -std=c++17 "${flags[@]}" -Wextra $INCS -include rknn_api.h -x c++ - src/detect/{yolo,rga_preprocess,rknn_session}.cpp \
        -o "$dest/detect" < "$base/tests/unit/test_detector.cpp"
    timeout 40 "$dest/detect" >"$dest/detector.stdout" 2>"$dest/detector.stderr"
    more=()
    if [ -f src/detect/acceptance.c ]; then more+=(src/detect/acceptance.c src/health/side_trace.c); fi
    # Only freeze the clock in the post-shutdown diagnostic assertion.
    # The ten recorder scenarios already use the fixture's controlled clock.
    sed '/^    g_streak=2;/i\    simulated_ns=stamp(210);' "$base/tests/unit/test_confirmation.c" >"$dest/fixture.c"
    grep -q 'simulated_ns=stamp(210);' "$dest/fixture.c"
    # A nested output directory must never participate in include lookup.
    cc "${flags[@]}" $INCS -DENTRANCE_NEXT -MMD -MF "$dest/fixture.d" -c -x c - \
        -o "$dest/fixture.o" <"$dest/fixture.c"
    grep -Fq "$root/tests/unit/../../src/recorder/evrec.c" "$dest/fixture.d"
    cc "${flags[@]}" $INCS -DENTRANCE_NEXT "$dest/fixture.o" src/storage/volume.c \
        src/event/{preroll,policy}.c src/storage/{segment_writer,segment_io,journal}.c \
        src/detect/{selfpath,result_match}.c "${more[@]}" \
        -Wl,--gc-sections,--wrap=clock_gettime -lm -o "$dest/confirmation"
    for i in {0..9}; do
        timeout 15 "$dest/confirmation" "$next/build/host-next/event-idr.h264" "$i" \
          >"$dest/confirmation$i.stdout" 2>"$dest/confirmation$i.stderr"
    done
done
cd "$out"
cmp base/fixture.c next/fixture.c
sha256sum base/fixture.c
for f in base/*.stdout; do
    name=$(basename "$f")
    cmp "$f" "next/$name"
    echo "MATCH $name $(wc -c < "$f")"
    sha256sum "$f" "next/$name"
    echo "BEGIN $name"
    cat "$f"
    echo "END $name"
done
echo PASS_FROZEN_STDOUT
