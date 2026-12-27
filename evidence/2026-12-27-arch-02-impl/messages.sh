#!/usr/bin/env bash
# Run in a fresh candidate source directory. Compile against each header set.
set -euo pipefail
base=$(realpath "$1")
cc="$2"
mkdir wire-check
cat >wire-check/probe.c <<'END'
#define _GNU_SOURCE
#include "src/detect/selfpath.h"
#include "src/health/channel.h"
#include <stddef.h>
#include <stdio.h>
#define FIELD(t,m) printf("%s.%s=%zu/%zu\n",#t,#m,offsetof(struct t,m),sizeof(((struct t*)0)->m))
int main(void) {
    printf("progress_version=%d bytes=%zu packet=%zu detection=%zu\n",PROGRESS_VERSION,
           sizeof(struct progress_sample),sizeof(struct side_packet),sizeof(struct ep_detection));
    FIELD(progress_sample,gaps);
    FIELD(progress_sample,accepted);
    FIELD(progress_sample,valid_ns);
    FIELD(ep_detection,hit);
    FIELD(ep_detection,nd);
    FIELD(ep_detection,score);
    FIELD(ep_detection,maxscore);
    FIELD(ep_detection,mean);
    FIELD(ep_detection,input_hash);
    FIELD(ep_detection,output_hash);
    FIELD(side_packet,generation);
    FIELD(side_packet,driver_seq);
    FIELD(side_packet,driver_ns);
    FIELD(side_packet,detection);
    FIELD(side_packet,ready_ns);
    FIELD(side_packet,dq_ns);
    FIELD(side_packet,scale_ns);
    FIELD(side_packet,qbuf_ns);
    FIELD(side_packet,cpu_ns);
    FIELD(side_packet,serial);
    FIELD(side_packet,skipped);
    FIELD(side_packet,dq_total);
    FIELD(side_packet,q_total);
    FIELD(side_packet,breaks);
    FIELD(side_packet,send_lost);
    return 0;
}
END
for target in base next; do
    src="$base"
    if [ "$target" = next ]; then src=$PWD; fi
    flags=(-std=gnu11 -O2 -Wall -Werror -pthread -I"$src" wire-check/probe.c)
    gcc "${flags[@]}" -o wire-check/host
    "$cc" -static "${flags[@]}" -o wire-check/arm
    wire-check/host >"wire-check/$target.host"
    qemu-aarch64-static wire-check/arm >"wire-check/$target.arm"
    cmp "wire-check/$target.host" "wire-check/$target.arm"
done
cmp wire-check/{base,next}.host
cat wire-check/next.host
sha256sum wire-check/{base,next}.{host,arm}
echo PASS_MESSAGE_LAYOUTS
