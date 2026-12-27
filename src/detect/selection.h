#pragma once
#include "sampling.h"

/* Evaluate only the newest dequeued sample after the bounded drain. */
struct side_phase { uint32_t parity; int fixed; };
static inline int side_drain(enum side_mode mode)
{
    return mode==SIDE_LATEST || mode==SIDE_HALF;
}
static inline int side_keep(struct side_phase *phase, enum side_mode mode,
                            uint32_t seq, uint64_t stamp, uint64_t dq)
{
    if (mode==SIDE_HALF) {
        if (!phase->fixed) {
            phase->parity=seq&1u;
            phase->fixed=1;
        }
        return (seq&1u)==phase->parity;
    }
    if (mode==SIDE_BUDGET) return dq<stamp || dq-stamp<=SIDE_BUDGET_NS;
    return mode==SIDE_FIFO || mode==SIDE_LATEST;
}
