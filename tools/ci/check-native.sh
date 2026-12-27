#!/usr/bin/env bash
# Run from a checkout on a native Linux host. Build products stay in the copy.
set -euo pipefail
export LC_ALL=C
actual=$(uname -m)
expected=${1:-$actual}
if [[ $# -gt 1 || "$actual" != "$expected" ]]; then
    echo "Expected $expected, running on $actual" >&2
    exit 2
fi
case "$actual" in
    x86_64) machine=X86-64 ;;
    aarch64) machine=AArch64 ;;
    *) echo "Unsupported host: $actual" >&2; exit 2 ;;
esac

cd "$(dirname "$0")/../.."
work=$(mktemp -d)
trap 'rm -rf -- "$work"' EXIT
cp -R Makefile src tools tests config deploy "$work/"
cd "$work"
echo "Native host=$actual gcc=$(gcc -dumpfullversion) target=$(gcc -dumpmachine) kernel=$(uname -r)"

# Preserve the default-build dependency check without the SDK or legacy/.
make -Bn > default.plan
grep -Fq 'cd build/entrance-next && sha256sum ' default.plan
make -j2 tools spy entrance-helpers test-entrance-next

check_elf() {
    local header
    header=$(readelf -h "$1")
    grep -Eq "Machine:.*$machine" <<< "$header"
    echo "ELF $1 machine=$machine"
}
check_elf build/entrance-next/camera_service
check_elf rkcammon

# Override both compiler commands: host recipes use different flags per test.
# The release build and normal test objects must never inherit these flags.
flags=('-fsanitize=address,undefined' -fno-sanitize-recover=all -fno-omit-frame-pointer -g -fno-pie -no-pie)
export ASAN_OPTIONS=halt_on_error=1:detect_leaks=1
export UBSAN_OPTIONS=halt_on_error=1:print_stacktrace=1
# GCC 13 warns inside inlined libstdc++ regex code at -O2 with sanitizers.
# Keep -Werror in both passes and the usual -O2 in the normal C++ pass.
make -j2 HOST_NEXT=build/sanitized HOST_CXX_OPT=-O0 \
    HOST_CC="gcc ${flags[*]}" HOST_CXX="g++ ${flags[*]}" test-entrance-next
for exe in build/sanitized/{test_frame,test_ownership,camera_service}; do
    check_elf "$exe"
    libs=$(readelf -d "$exe")
    grep -F 'libasan.so' <<< "$libs"
    grep -F 'libubsan.so' <<< "$libs"
done

# Each deliberate fault must terminate with the matching diagnostic. The real
# suite above runs under set -e without any expected-failure exceptions.
gcc "${flags[@]}" -O0 -x c -o probe - <<'C'
#include <limits.h>
#include <stdlib.h>
int main(int argc, char **argv) {
    if (argc == 1) {
        volatile unsigned char *p = malloc(1);
        if (!p) return 2;
        p[argc] = 0;
        free((void *)p);
    } else {
        volatile int n = INT_MAX;
        n += argc;
    }
    return 0;
}
C
expect_failure() {
    local match=$1 rc=0
    shift
    ./probe "$@" > probe.log 2>&1 || rc=$?
    if [[ $rc == 0 ]] || ! grep -Fq "$match" probe.log; then
        cat probe.log >&2
        echo "Missing fatal diagnostic: $match (exit=$rc)" >&2
        exit 1
    fi
    echo "PASS expected diagnostic: $match (exit=$rc)"
}
expect_failure 'AddressSanitizer: heap-buffer-overflow'
expect_failure 'runtime error: signed integer overflow' overflow
echo "PASS native host=$actual normal + ASan/UBSan"
