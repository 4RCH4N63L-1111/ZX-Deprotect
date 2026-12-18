#ifndef Z80_H
#define Z80_H
#include <stdint.h>

typedef struct Z80 Z80;
struct Z80 {
    uint8_t a, f, b, c, d, e, h, l;
    uint8_t a2, f2, b2, c2, d2, e2, h2, l2;
    uint8_t ixh, ixl, iyh, iyl;
    uint16_t sp, pc, wz;
    uint8_t i, r, iff1, iff2, im, halted, ei_pending;
    uint64_t t;                 /* running T-state count (start of current instruction) */
    uint32_t tc, dly;           /* offset within current instruction; accumulated contention delay */
    void *ctx;
    uint8_t (*rd)(void *, uint16_t);
    void (*wr)(void *, uint16_t, uint8_t);
    uint8_t (*in)(void *, uint16_t);
    void (*out)(void *, uint16_t, uint8_t);
};

void z80_reset(Z80 *z);
int  z80_step(Z80 *z);          /* execute one instruction, returns T-states used */
int  z80_interrupt(Z80 *z);     /* maskable interrupt, returns T-states (0 if refused) */

#endif
