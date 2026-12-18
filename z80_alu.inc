/* Helpers and ALU for the Z80 core. Included from z80.c */

#define FS 0x80
#define FZ 0x40
#define FY 0x20
#define FH 0x10
#define FX 0x08
#define FP 0x04
#define FN 0x02
#define FC 0x01

static uint8_t parity_tab[256];
static int parity_ready;

static void init_parity(void)
{
    for (int i = 0; i < 256; i++) {
        int p = 0;
        for (int b = 0; b < 8; b++) p ^= (i >> b) & 1;
        parity_tab[i] = p ? 0 : FP;
    }
    parity_ready = 1;
}

static inline uint8_t rd_t(Z80 *z, uint16_t a) { uint8_t v = z->rd(z->ctx, a); z->tc += 3; return v; }
static inline void wr_t(Z80 *z, uint16_t a, uint8_t v) { z->wr(z->ctx, a, v); z->tc += 3; }
#define RD(z, a)     rd_t((z), (uint16_t)(a))
#define WR(z, a, v)  wr_t((z), (uint16_t)(a), (uint8_t)(v))

static inline uint16_t rd16(Z80 *z, uint16_t a)
{
    uint8_t lo = RD(z, a);
    uint8_t hi = RD(z, (uint16_t)(a + 1));
    return (uint16_t)(lo | (hi << 8));
}
static inline void wr16(Z80 *z, uint16_t a, uint16_t v)
{
    WR(z, a, v & 0xff);
    WR(z, (uint16_t)(a + 1), v >> 8);
}
static inline void push16(Z80 *z, uint16_t v)
{
    z->sp--; WR(z, z->sp, v >> 8);
    z->sp--; WR(z, z->sp, v & 0xff);
}
static inline uint16_t pop16(Z80 *z)
{
    uint8_t lo = RD(z, z->sp++);
    uint8_t hi = RD(z, z->sp++);
    return (uint16_t)(lo | (hi << 8));
}
static inline uint8_t fetch8(Z80 *z) { return RD(z, z->pc++); }
static inline uint16_t fetch16(Z80 *z)
{
    uint8_t lo = fetch8(z);
    uint8_t hi = fetch8(z);
    return (uint16_t)(lo | (hi << 8));
}
static inline void inc_r(Z80 *z) { z->r = (uint8_t)((z->r & 0x80) | ((z->r + 1) & 0x7f)); }

#define BC16(z) ((uint16_t)(((z)->b << 8) | (z)->c))
#define DE16(z) ((uint16_t)(((z)->d << 8) | (z)->e))
#define HL16(z) ((uint16_t)(((z)->h << 8) | (z)->l))
#define AF16(z) ((uint16_t)(((z)->a << 8) | (z)->f))
#define IX16(z) ((uint16_t)(((z)->ixh << 8) | (z)->ixl))
#define IY16(z) ((uint16_t)(((z)->iyh << 8) | (z)->iyl))

static inline void set_bc(Z80 *z, uint16_t v) { z->b = v >> 8; z->c = v & 0xff; }
static inline void set_de(Z80 *z, uint16_t v) { z->d = v >> 8; z->e = v & 0xff; }
static inline void set_hl(Z80 *z, uint16_t v) { z->h = v >> 8; z->l = v & 0xff; }
static inline void set_af(Z80 *z, uint16_t v) { z->a = v >> 8; z->f = v & 0xff; }

/* pfx: 0 = HL, 1 = IX, 2 = IY */
static inline uint16_t get_hlx(Z80 *z, int pfx)
{
    return pfx == 0 ? HL16(z) : pfx == 1 ? IX16(z) : IY16(z);
}
static inline void set_hlx(Z80 *z, int pfx, uint16_t v)
{
    if (pfx == 0) set_hl(z, v);
    else if (pfx == 1) { z->ixh = v >> 8; z->ixl = v & 0xff; }
    else { z->iyh = v >> 8; z->iyl = v & 0xff; }
}

/* 8-bit register by index 0..7 = B C D E H L (HL) A; idx 6 must not be passed */
static inline uint8_t *reg8(Z80 *z, int idx, int pfx)
{
    switch (idx) {
    case 0: return &z->b;
    case 1: return &z->c;
    case 2: return &z->d;
    case 3: return &z->e;
    case 4: return pfx == 0 ? &z->h : pfx == 1 ? &z->ixh : &z->iyh;
    case 5: return pfx == 0 ? &z->l : pfx == 1 ? &z->ixl : &z->iyl;
    default: return &z->a;
    }
}

static inline uint16_t get_rp(Z80 *z, int p, int pfx)
{
    switch (p) {
    case 0: return BC16(z);
    case 1: return DE16(z);
    case 2: return get_hlx(z, pfx);
    default: return z->sp;
    }
}
static inline void set_rp(Z80 *z, int p, int pfx, uint16_t v)
{
    switch (p) {
    case 0: set_bc(z, v); break;
    case 1: set_de(z, v); break;
    case 2: set_hlx(z, pfx, v); break;
    default: z->sp = v; break;
    }
}

static inline int cond(Z80 *z, int cc)
{
    switch (cc) {
    case 0: return !(z->f & FZ);
    case 1: return  (z->f & FZ);
    case 2: return !(z->f & FC);
    case 3: return  (z->f & FC);
    case 4: return !(z->f & FP);
    case 5: return  (z->f & FP);
    case 6: return !(z->f & FS);
    default: return (z->f & FS);
    }
}

/* ---- 8-bit arithmetic ---- */
static void alu_add(Z80 *z, uint8_t v, int carry)
{
    unsigned r = z->a + v + carry;
    uint8_t res = (uint8_t)r;
    uint8_t f = res & (FS | FY | FX);
    if (!res) f |= FZ;
    if ((z->a ^ v ^ res) & 0x10) f |= FH;
    if (~(z->a ^ v) & (z->a ^ res) & 0x80) f |= FP;
    if (r > 0xff) f |= FC;
    z->a = res; z->f = f;
}
static uint8_t sub_core(Z80 *z, uint8_t v, int carry, uint8_t *fout)
{
    unsigned r = z->a - v - carry;
    uint8_t res = (uint8_t)r;
    uint8_t f = (res & (FS | FY | FX)) | FN;
    if (!res) f |= FZ;
    if ((z->a ^ v ^ res) & 0x10) f |= FH;
    if ((z->a ^ v) & (z->a ^ res) & 0x80) f |= FP;
    if (r > 0xff) f |= FC;
    *fout = f;
    return res;
}
static void alu_sub(Z80 *z, uint8_t v, int carry)
{
    uint8_t f; uint8_t res = sub_core(z, v, carry, &f);
    z->a = res; z->f = f;
}
static void alu_cp(Z80 *z, uint8_t v)
{
    uint8_t f; sub_core(z, v, 0, &f);
    f = (uint8_t)((f & ~(FY | FX)) | (v & (FY | FX)));
    z->f = f;
}
static void alu_logic(Z80 *z, int op, uint8_t v)
{
    if (op == 4) { z->a &= v; z->f = FH; }
    else if (op == 5) { z->a ^= v; z->f = 0; }
    else { z->a |= v; z->f = 0; }
    z->f |= (z->a & (FS | FY | FX)) | parity_tab[z->a];
    if (!z->a) z->f |= FZ;
}
/* op: 0 ADD 1 ADC 2 SUB 3 SBC 4 AND 5 XOR 6 OR 7 CP */
static void alu(Z80 *z, int op, uint8_t v)
{
    switch (op) {
    case 0: alu_add(z, v, 0); break;
    case 1: alu_add(z, v, z->f & FC); break;
    case 2: alu_sub(z, v, 0); break;
    case 3: alu_sub(z, v, z->f & FC); break;
    case 7: alu_cp(z, v); break;
    default: alu_logic(z, op, v); break;
    }
}

static uint8_t inc8(Z80 *z, uint8_t v)
{
    uint8_t r = v + 1;
    uint8_t f = (z->f & FC) | (r & (FS | FY | FX));
    if (!r) f |= FZ;
    if ((v & 0x0f) == 0x0f) f |= FH;
    if (v == 0x7f) f |= FP;
    z->f = f;
    return r;
}
static uint8_t dec8(Z80 *z, uint8_t v)
{
    uint8_t r = v - 1;
    uint8_t f = (z->f & FC) | (r & (FS | FY | FX)) | FN;
    if (!r) f |= FZ;
    if ((v & 0x0f) == 0) f |= FH;
    if (v == 0x80) f |= FP;
    z->f = f;
    return r;
}

/* ---- 16-bit arithmetic ---- */
static uint16_t add16(Z80 *z, uint16_t a, uint16_t b)
{
    unsigned r = a + b;
    uint8_t f = z->f & (FS | FZ | FP);
    f |= (r >> 8) & (FY | FX);
    if (((a ^ b ^ r) >> 8) & 0x10) f |= FH;
    if (r > 0xffff) f |= FC;
    z->f = f;
    z->wz = (uint16_t)(a + 1);
    return (uint16_t)r;
}
static void adc_hl(Z80 *z, uint16_t b)
{
    uint16_t a = HL16(z);
    unsigned r = a + b + (z->f & FC);
    uint16_t res = (uint16_t)r;
    uint8_t f = (res >> 8) & (FS | FY | FX);
    if (!res) f |= FZ;
    if (((a ^ b ^ res) >> 8) & 0x10) f |= FH;
    if (~(a ^ b) & (a ^ res) & 0x8000) f |= FP;
    if (r > 0xffff) f |= FC;
    z->f = f; z->wz = (uint16_t)(a + 1);
    set_hl(z, res);
}
static void sbc_hl(Z80 *z, uint16_t b)
{
    uint16_t a = HL16(z);
    unsigned r = a - b - (z->f & FC);
    uint16_t res = (uint16_t)r;
    uint8_t f = ((res >> 8) & (FS | FY | FX)) | FN;
    if (!res) f |= FZ;
    if (((a ^ b ^ res) >> 8) & 0x10) f |= FH;
    if ((a ^ b) & (a ^ res) & 0x8000) f |= FP;
    if (r > 0xffff) f |= FC;
    z->f = f; z->wz = (uint16_t)(a + 1);
    set_hl(z, res);
}

static void daa(Z80 *z)
{
    uint8_t a = z->a, corr = 0, f = z->f;
    int c = f & FC;
    if ((f & FH) || (a & 0x0f) > 9) corr |= 0x06;
    if (c || a > 0x99) { corr |= 0x60; c = 1; }
    uint8_t res = (f & FN) ? (uint8_t)(a - corr) : (uint8_t)(a + corr);
    uint8_t nf = (res & (FS | FY | FX)) | parity_tab[res] | (f & FN) | (c ? FC : 0);
    if (!res) nf |= FZ;
    if ((a ^ res) & 0x10) nf |= FH;
    z->a = res; z->f = nf;
}

/* ---- rotates / shifts (CB group); op: 0 RLC 1 RRC 2 RL 3 RR 4 SLA 5 SRA 6 SLL 7 SRL ---- */
static uint8_t rot(Z80 *z, int op, uint8_t v)
{
    uint8_t c, r;
    switch (op) {
    case 0: c = v >> 7; r = (uint8_t)((v << 1) | c); break;
    case 1: c = v & 1;  r = (uint8_t)((v >> 1) | (c << 7)); break;
    case 2: c = v >> 7; r = (uint8_t)((v << 1) | (z->f & FC)); break;
    case 3: c = v & 1;  r = (uint8_t)((v >> 1) | ((z->f & FC) << 7)); break;
    case 4: c = v >> 7; r = (uint8_t)(v << 1); break;
    case 5: c = v & 1;  r = (uint8_t)((v >> 1) | (v & 0x80)); break;
    case 6: c = v >> 7; r = (uint8_t)((v << 1) | 1); break;
    default: c = v & 1; r = (uint8_t)(v >> 1); break;
    }
    z->f = (r & (FS | FY | FX)) | parity_tab[r] | c;
    if (!r) z->f |= FZ;
    return r;
}
