/* CB-prefixed and ED-prefixed instruction groups. Included from z80.c */

/* pfx = 0: plain CB; pfx = 1/2: DDCB / FDCB (displacement comes before opcode) */
static int exec_cb(Z80 *z, int pfx)
{
    uint16_t addr = 0;
    int op;
    if (pfx) {
        int8_t d = (int8_t)fetch8(z);
        addr = (uint16_t)(get_hlx(z, pfx) + d);
        op = fetch8(z);
        z->wz = addr;
    } else {
        op = fetch8(z); z->tc++;
        inc_r(z);
    }
    int x = op >> 6, y = (op >> 3) & 7, zz = op & 7;
    int mem = pfx || zz == 6;
    uint16_t maddr = pfx ? addr : HL16(z);
    uint8_t v = mem ? RD(z, maddr) : *reg8(z, zz, 0);
    uint8_t r = v;

    if (x == 0) {
        r = rot(z, y, v);
    } else if (x == 1) {
        uint8_t f = (z->f & FC) | FH;
        if (v & (1 << y)) { if (y == 7) f |= FS; }
        else f |= FZ | FP;
        uint8_t yx = mem ? (uint8_t)((pfx ? addr : z->wz) >> 8) : v;
        f |= yx & (FY | FX);
        z->f = f;
        return pfx ? 20 : (mem ? 12 : 8);
    } else if (x == 2) {
        r = v & ~(1 << y);
    } else {
        r = v | (1 << y);
    }

    if (mem) WR(z, maddr, r);
    if (pfx) { if (zz != 6) *reg8(z, zz, 0) = r; return 23; }
    if (!mem) *reg8(z, zz, 0) = r;
    return mem ? 15 : 8;
}

static void blk_flags_io(Z80 *z, uint8_t v, unsigned k)
{
    uint8_t f = (z->b & (FS | FY | FX));
    if (!z->b) f |= FZ;
    if (v & 0x80) f |= FN;
    if (k > 255) f |= FH | FC;
    f |= parity_tab[(uint8_t)((k & 7) ^ z->b)];
    z->f = f;
}

static int exec_ed(Z80 *z)
{
    int op = fetch8(z); z->tc++;
    inc_r(z);
    int x = op >> 6, y = (op >> 3) & 7, zz = op & 7, p = y >> 1, q = y & 1;

    if (x == 1) {
        switch (zz) {
        case 0: {
            uint8_t v = z->in(z->ctx, BC16(z));
            uint8_t f = (z->f & FC) | (v & (FS | FY | FX)) | parity_tab[v];
            if (!v) f |= FZ;
            z->f = f;
            if (y != 6) *reg8(z, y, 0) = v;
            z->wz = (uint16_t)(BC16(z) + 1);
            return 12;
        }
        case 1:
            z->out(z->ctx, BC16(z), y == 6 ? 0 : *reg8(z, y, 0));
            z->wz = (uint16_t)(BC16(z) + 1);
            return 12;
        case 2:
            if (q) adc_hl(z, get_rp(z, p, 0)); else sbc_hl(z, get_rp(z, p, 0));
            return 15;
        case 3: {
            uint16_t a = fetch16(z);
            if (q) set_rp(z, p, 0, rd16(z, a)); else wr16(z, a, get_rp(z, p, 0));
            z->wz = (uint16_t)(a + 1);
            return 20;
        }
        case 4: {
            uint8_t save = z->a, f, res;
            uint8_t v = save;
            z->a = 0;
            res = sub_core(z, v, 0, &f);
            z->a = res; z->f = f;
            return 8;
        }
        case 5:
            z->pc = pop16(z); z->wz = z->pc; z->iff1 = z->iff2;
            return 14;
        case 6: {
            static const uint8_t im_tab[8] = {0, 0, 1, 2, 0, 0, 1, 2};
            z->im = im_tab[y];
            return 8;
        }
        default:
            switch (y) {
            case 0: z->i = z->a; return 9;
            case 1: z->r = z->a; return 9;
            case 2: case 3: {
                uint8_t v = (y == 2) ? z->i : z->r;
                uint8_t f = (z->f & FC) | (v & (FS | FY | FX)) | (z->iff2 ? FP : 0);
                if (!v) f |= FZ;
                z->f = f; z->a = v;
                return 9;
            }
            case 4: {   /* RRD */
                uint8_t m = RD(z, HL16(z));
                WR(z, HL16(z), (uint8_t)((z->a << 4) | (m >> 4)));
                z->a = (uint8_t)((z->a & 0xf0) | (m & 0x0f));
                uint8_t f = (z->f & FC) | (z->a & (FS | FY | FX)) | parity_tab[z->a];
                if (!z->a) f |= FZ;
                z->f = f; z->wz = (uint16_t)(HL16(z) + 1);
                return 18;
            }
            case 5: {   /* RLD */
                uint8_t m = RD(z, HL16(z));
                WR(z, HL16(z), (uint8_t)((m << 4) | (z->a & 0x0f)));
                z->a = (uint8_t)((z->a & 0xf0) | (m >> 4));
                uint8_t f = (z->f & FC) | (z->a & (FS | FY | FX)) | parity_tab[z->a];
                if (!z->a) f |= FZ;
                z->f = f; z->wz = (uint16_t)(HL16(z) + 1);
                return 18;
            }
            default: return 8;
            }
        }
    }

    if (x == 2 && zz <= 3 && y >= 4) {
        int dec = y & 1, rep = y >= 6;
        int step = dec ? -1 : 1;
        int cyc = 16;
        int again = 0;
        switch (zz) {
        case 0: {   /* LDI/LDD/LDIR/LDDR */
            uint8_t v = RD(z, HL16(z));
            WR(z, DE16(z), v);
            set_hl(z, (uint16_t)(HL16(z) + step));
            set_de(z, (uint16_t)(DE16(z) + step));
            set_bc(z, (uint16_t)(BC16(z) - 1));
            uint8_t n = (uint8_t)(v + z->a);
            uint8_t f = z->f & (FS | FZ | FC);
            if (n & 0x02) f |= FY;
            if (n & 0x08) f |= FX;
            if (BC16(z)) { f |= FP; again = rep; }
            z->f = f;
            break;
        }
        case 1: {   /* CPI/CPD/CPIR/CPDR */
            uint8_t v = RD(z, HL16(z)), f;
            uint8_t res = sub_core(z, v, 0, &f);
            set_hl(z, (uint16_t)(HL16(z) + step));
            set_bc(z, (uint16_t)(BC16(z) - 1));
            f = (uint8_t)((f & (FS | FZ | FH | FN)) | (z->f & FC));
            uint8_t n = (uint8_t)(res - ((f & FH) ? 1 : 0));
            if (n & 0x02) f |= FY;
            if (n & 0x08) f |= FX;
            if (BC16(z)) { f |= FP; again = rep && res != 0; }
            z->f = f;
            z->wz = (uint16_t)(z->wz + step);
            break;
        }
        case 2: {   /* INI/IND/INIR/INDR */
            uint8_t v = z->in(z->ctx, BC16(z));
            WR(z, HL16(z), v);
            z->wz = (uint16_t)(BC16(z) + step);
            z->b--;
            set_hl(z, (uint16_t)(HL16(z) + step));
            unsigned k = v + ((z->c + step) & 0xff);
            blk_flags_io(z, v, k);
            again = rep && z->b;
            break;
        }
        default: {  /* OUTI/OUTD/OTIR/OTDR */
            uint8_t v = RD(z, HL16(z));
            z->b--;
            z->out(z->ctx, BC16(z), v);
            z->wz = (uint16_t)(BC16(z) + step);
            set_hl(z, (uint16_t)(HL16(z) + step));
            unsigned k = v + z->l;
            blk_flags_io(z, v, k);
            again = rep && z->b;
            break;
        }
        }
        if (again) { z->pc = (uint16_t)(z->pc - 2); z->wz = (uint16_t)(z->pc + 1); cyc = 21; }
        return cyc;
    }
    return 8;   /* undefined ED opcodes behave as NOP */
}
