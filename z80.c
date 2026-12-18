/* Compact Z80 core (documented + common undocumented behaviour, no contention) */
#include "z80.h"
#include <string.h>

#include "z80_alu.inc"
#include "z80_cb.inc"

void z80_reset(Z80 *z)
{
    void *ctx = z->ctx;
    uint8_t (*rd)(void *, uint16_t) = z->rd;
    void (*wr)(void *, uint16_t, uint8_t) = z->wr;
    uint8_t (*in)(void *, uint16_t) = z->in;
    void (*out)(void *, uint16_t, uint8_t) = z->out;
    memset(z, 0, sizeof *z);
    z->ctx = ctx; z->rd = rd; z->wr = wr; z->in = in; z->out = out;
    z->a = z->f = 0xff;
    z->sp = 0xffff;
    if (!parity_ready) init_parity();
}

/* effective address of (HL) or (IX/IY+d); fetches the displacement when indexed */
static inline uint16_t maddr(Z80 *z, int pfx)
{
    if (!pfx) return HL16(z);
    int8_t d = (int8_t)fetch8(z);
    uint16_t a = (uint16_t)(get_hlx(z, pfx) + d);
    z->wz = a;
    return a;
}

int z80_interrupt(Z80 *z)
{
    if (!z->iff1 || z->ei_pending) return 0;
    z->halted = 0;
    z->iff1 = z->iff2 = 0;
    inc_r(z);
    push16(z, z->pc);
    int cyc;
    if (z->im == 2) {
        z->pc = rd16(z, (uint16_t)((z->i << 8) | 0xff));
        cyc = 19;
    } else {
        z->pc = 0x38;
        cyc = 13;
    }
    z->wz = z->pc;
    z->t += cyc + z->dly;
    return cyc + z->dly;
}

int z80_step(Z80 *z)
{
    int pfx = 0, cyc = 0, op;

    z->ei_pending = 0;
    z->tc = 0; z->dly = 0;
    if (z->halted) { inc_r(z); z->t += 4; return 4; }

    for (;;) {
        op = fetch8(z); z->tc++; inc_r(z);
        if (op == 0xdd) { pfx = 1; cyc += 4; continue; }
        if (op == 0xfd) { pfx = 2; cyc += 4; continue; }
        break;
    }

    int x = op >> 6, y = (op >> 3) & 7, zz = op & 7, p = y >> 1, q = y & 1;

    switch (x) {
    case 0:
        switch (zz) {
        case 0:
            if (y == 0) cyc += 4;
            else if (y == 1) {
                uint8_t t;
                t = z->a; z->a = z->a2; z->a2 = t;
                t = z->f; z->f = z->f2; z->f2 = t;
                cyc += 4;
            } else if (y == 2) {
                z->tc += 1;
                int8_t d = (int8_t)fetch8(z);
                if (--z->b) { z->tc += 5; z->pc = (uint16_t)(z->pc + d); z->wz = z->pc; cyc += 13; }
                else cyc += 8;
            } else if (y == 3) {
                int8_t d = (int8_t)fetch8(z);
                z->tc += 5; z->pc = (uint16_t)(z->pc + d); z->wz = z->pc; cyc += 12;
            } else {
                int8_t d = (int8_t)fetch8(z);
                if (cond(z, y - 4)) { z->tc += 5; z->pc = (uint16_t)(z->pc + d); z->wz = z->pc; cyc += 12; }
                else cyc += 7;
            }
            break;
        case 1:
            if (!q) { set_rp(z, p, pfx, fetch16(z)); cyc += 10; }
            else { z->tc += 7; set_hlx(z, pfx, add16(z, get_hlx(z, pfx), get_rp(z, p, pfx))); cyc += 11; }
            break;
        case 2:
            if (!q) {
                if (p == 0) { WR(z, BC16(z), z->a); z->wz = (uint16_t)(((BC16(z) + 1) & 0xff) | (z->a << 8)); cyc += 7; }
                else if (p == 1) { WR(z, DE16(z), z->a); z->wz = (uint16_t)(((DE16(z) + 1) & 0xff) | (z->a << 8)); cyc += 7; }
                else if (p == 2) { uint16_t a = fetch16(z); wr16(z, a, get_hlx(z, pfx)); z->wz = (uint16_t)(a + 1); cyc += 16; }
                else { uint16_t a = fetch16(z); WR(z, a, z->a); z->wz = (uint16_t)(((a + 1) & 0xff) | (z->a << 8)); cyc += 13; }
            } else {
                if (p == 0) { z->a = RD(z, BC16(z)); z->wz = (uint16_t)(BC16(z) + 1); cyc += 7; }
                else if (p == 1) { z->a = RD(z, DE16(z)); z->wz = (uint16_t)(DE16(z) + 1); cyc += 7; }
                else if (p == 2) { uint16_t a = fetch16(z); set_hlx(z, pfx, rd16(z, a)); z->wz = (uint16_t)(a + 1); cyc += 16; }
                else { uint16_t a = fetch16(z); z->a = RD(z, a); z->wz = (uint16_t)(a + 1); cyc += 13; }
            }
            break;
        case 3:
            z->tc += 2;
            set_rp(z, p, pfx, (uint16_t)(get_rp(z, p, pfx) + (q ? -1 : 1)));
            cyc += 6;
            break;
        case 4: case 5:
            if (y == 6) {
                uint16_t a = maddr(z, pfx);
                uint8_t v = RD(z, a); z->tc += 1;
                WR(z, a, zz == 4 ? inc8(z, v) : dec8(z, v));
                cyc += pfx ? 19 : 11;
            } else {
                uint8_t *r = reg8(z, y, pfx);
                *r = zz == 4 ? inc8(z, *r) : dec8(z, *r);
                cyc += 4;
            }
            break;
        case 6:
            if (y == 6) {
                uint16_t a = maddr(z, pfx);
                WR(z, a, fetch8(z));
                cyc += pfx ? 15 : 10;
            } else {
                *reg8(z, y, pfx) = fetch8(z);
                cyc += 7;
            }
            break;
        default:
            switch (y) {
            case 0: { uint8_t c = z->a >> 7; z->a = (uint8_t)((z->a << 1) | c);
                      z->f = (z->f & (FS | FZ | FP)) | (z->a & (FY | FX)) | c; break; }
            case 1: { uint8_t c = z->a & 1; z->a = (uint8_t)((z->a >> 1) | (c << 7));
                      z->f = (z->f & (FS | FZ | FP)) | (z->a & (FY | FX)) | c; break; }
            case 2: { uint8_t c = z->a >> 7; z->a = (uint8_t)((z->a << 1) | (z->f & FC));
                      z->f = (z->f & (FS | FZ | FP)) | (z->a & (FY | FX)) | c; break; }
            case 3: { uint8_t c = z->a & 1; z->a = (uint8_t)((z->a >> 1) | ((z->f & FC) << 7));
                      z->f = (z->f & (FS | FZ | FP)) | (z->a & (FY | FX)) | c; break; }
            case 4: daa(z); break;
            case 5: z->a = (uint8_t)~z->a;
                    z->f = (z->f & (FS | FZ | FP | FC)) | FH | FN | (z->a & (FY | FX)); break;
            case 6: z->f = (z->f & (FS | FZ | FP)) | (z->a & (FY | FX)) | FC; break;
            default: { int c = z->f & FC;
                       z->f = (z->f & (FS | FZ | FP)) | (z->a & (FY | FX)) | (c ? FH : FC); break; }
            }
            cyc += 4;
            break;
        }
        break;

    case 1:
        if (y == 6 && zz == 6) { z->halted = 1; cyc += 4; }
        else if (zz == 6) { uint16_t a = maddr(z, pfx); *reg8(z, y, 0) = RD(z, a); cyc += pfx ? 15 : 7; }
        else if (y == 6) { uint16_t a = maddr(z, pfx); WR(z, a, *reg8(z, zz, 0)); cyc += pfx ? 15 : 7; }
        else { *reg8(z, y, pfx) = *reg8(z, zz, pfx); cyc += 4; }
        break;

    case 2:
        if (zz == 6) { uint16_t a = maddr(z, pfx); alu(z, y, RD(z, a)); cyc += pfx ? 15 : 7; }
        else { alu(z, y, *reg8(z, zz, pfx)); cyc += 4; }
        break;

    default:
        switch (zz) {
        case 0:
            z->tc += 1;
            if (cond(z, y)) { z->pc = pop16(z); z->wz = z->pc; cyc += 11; } else cyc += 5;
            break;
        case 1:
            if (!q) {
                uint16_t v = pop16(z);
                if (p == 0) set_bc(z, v);
                else if (p == 1) set_de(z, v);
                else if (p == 2) set_hlx(z, pfx, v);
                else set_af(z, v);
                cyc += 10;
            } else if (p == 0) { z->pc = pop16(z); z->wz = z->pc; cyc += 10; }
            else if (p == 1) {
                uint8_t t;
                t = z->b; z->b = z->b2; z->b2 = t;
                t = z->c; z->c = z->c2; z->c2 = t;
                t = z->d; z->d = z->d2; z->d2 = t;
                t = z->e; z->e = z->e2; z->e2 = t;
                t = z->h; z->h = z->h2; z->h2 = t;
                t = z->l; z->l = z->l2; z->l2 = t;
                cyc += 4;
            }
            else if (p == 2) { z->pc = get_hlx(z, pfx); cyc += 4; }
            else { z->tc += 2; z->sp = get_hlx(z, pfx); cyc += 6; }
            break;
        case 2: {
            uint16_t nn = fetch16(z);
            if (cond(z, y)) z->pc = nn;
            z->wz = nn; cyc += 10;
            break;
        }
        case 3:
            switch (y) {
            case 0: z->pc = fetch16(z); z->wz = z->pc; cyc += 10; break;
            case 1: cyc = exec_cb(z, pfx); break;
            case 2: { uint8_t n = fetch8(z); z->out(z->ctx, (uint16_t)((z->a << 8) | n), z->a);
                      z->wz = (uint16_t)(((n + 1) & 0xff) | (z->a << 8)); cyc += 11; break; }
            case 3: { uint8_t n = fetch8(z); uint16_t port = (uint16_t)((z->a << 8) | n);
                      z->a = z->in(z->ctx, port); z->wz = (uint16_t)(port + 1); cyc += 11; break; }
            case 4: { uint16_t v = rd16(z, z->sp); wr16(z, z->sp, get_hlx(z, pfx));
                      set_hlx(z, pfx, v); z->wz = v; cyc += 19; break; }
            case 5: { uint16_t t = DE16(z); set_de(z, HL16(z)); set_hl(z, t); cyc += 4; break; }
            case 6: z->iff1 = z->iff2 = 0; cyc += 4; break;
            default: z->iff1 = z->iff2 = 1; z->ei_pending = 1; cyc += 4; break;
            }
            break;
        case 4: {
            uint16_t nn = fetch16(z);
            z->wz = nn;
            if (cond(z, y)) { z->tc += 1; push16(z, z->pc); z->pc = nn; cyc += 17; } else cyc += 10;
            break;
        }
        case 5:
            if (!q) {
                uint16_t v = p == 0 ? BC16(z) : p == 1 ? DE16(z) : p == 2 ? get_hlx(z, pfx) : AF16(z);
                z->tc += 1; push16(z, v); cyc += 11;
            } else if (p == 0) {
                uint16_t nn = fetch16(z);
                z->tc += 1; push16(z, z->pc); z->pc = nn; z->wz = nn; cyc += 17;
            } else {
                cyc += exec_ed(z);   /* p == 2; DD/FD already consumed above */
            }
            break;
        case 6:
            alu(z, y, fetch8(z)); cyc += 7;
            break;
        default:
            z->tc += 1; push16(z, z->pc); z->pc = (uint16_t)(y * 8); z->wz = z->pc; cyc += 11;
            break;
        }
        break;
    }

    z->t += cyc + z->dly;
    return cyc + z->dly;
}
