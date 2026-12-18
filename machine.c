/* ZX Spectrum 48K machine: memory, ULA, keyboard, tape EAR input, ROM LD-BYTES trap */
#include "machine.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define FC 0x01   /* Z80 carry flag */

static void delay(Machine *m, unsigned d);
static unsigned contend(Machine *m, uint64_t now);
static uint8_t m_rd(void *c, uint16_t a)
{
    Machine *m = c;
    if (a >= 0x4000 && a < 0x8000 && m->contention) delay(m, contend(m, m->cpu.t + m->cpu.tc));
    return m->mem[a];
}
/* 48K ULA contention: lines 0..191 of the frame, first 128 T of each 224 T line */
static unsigned contend(Machine *m, uint64_t now)
{
    uint64_t f = now - m->frame_start;
    if (f < 14335 || f >= 14335 + 192 * 224) return 0;
    unsigned pos = (unsigned)((f - 14335) % 224);
    if (pos >= 128) return 0;
    static const uint8_t pat[8] = { 6, 5, 4, 3, 2, 1, 0, 0 };
    return pat[pos & 7];
}
static void delay(Machine *m, unsigned d) { m->cpu.tc += d; m->cpu.dly += d; }

static void m_wr(void *c, uint16_t a, uint8_t v)
{
    Machine *m = c;
    if (a < 0x4000) {     /* lost, but kept aside: a loader can load a copy of the ROM it expects over it (Three Weeks in Paradise 128k) */
        if (BASIC_ROM_PAGED(m)) { m->romw[a] = v; m->romw_set[a] = 1; if (m->rom_writable) { m->mem[a] = v; m->rom[a] = v; } }
        return;
    }
    if (a < 0x8000 && m->contention) delay(m, contend(m, m->cpu.t + m->cpu.tc));
    {   /* debug: ZXD_WW=addr (hex) prints every write to that address */
        static int ww = -2;
        if (ww == -2) { const char *e = getenv("ZXD_WW"); ww = e ? (int)strtol(e, NULL, 16) : -1; }
        if (ww == a) fprintf(stderr, "  write %04X=%02X at PC=%04X SP=%04X t=%.3fs pg=%02X\n", a, v, m->cpu.pc, m->cpu.sp, (m->cpu.t + m->cpu.tc) / 3500000.0, m->pg_reg);
    }
    m->mem[a] = v;
    if (m->pg_mir) {             /* bank 5 or 2 paged at C000: the two windows are the same RAM */
        if (m->pg_cur == 5) { if (a >= 0xC000) m->mem[a - 0x8000] = v; else if (a < 0x8000) m->mem[a + 0x8000] = v; }
        else { if (a >= 0xC000) m->mem[a - 0x4000] = v; else if (a >= 0x8000) m->mem[a + 0x4000] = v; }
    }
    if (m->track) { m->page_wt[a >> 8] = m->cpu.t; m->page_wfrom[a >> 8] = (uint8_t)(m->cpu.pc >> 8); }
}
/* 48K I/O contention.  An I/O cycle is 4 T-states starting at cpu.t + cpu.tc:
     high byte 40..7F, ULA port (bit 0 reset): check, then check again 1 T later (C:1,C:3)
     high byte 40..7F, other port:             four checks, one per T-state     (C:1,C:1,C:1,C:1)
     other high byte, ULA port:                no check, then check 1 T later   (N:1,C:3)
     other high byte, other port:              none                              (N:4)
   A check lands on one of the pattern's wait states; a second check after a wait can land on a fresh one. */
static void io_contend(Machine *m, uint16_t port)
{
    if (!m->contention) return;
    int hi = (port >> 8) >= 0x40 && (port >> 8) <= 0x7f;
    if (!(port & 1)) {
        if (hi) delay(m, contend(m, m->cpu.t + m->cpu.tc));
        delay(m, contend(m, m->cpu.t + m->cpu.tc + 1));
    } else if (hi) {
        for (int i = 0; i < 4; i++) { delay(m, contend(m, m->cpu.t + m->cpu.tc)); if (i < 3) m->cpu.tc++; }
    }
}

static const uint8_t *rom_img(Machine *m, int n)
{
    if (!m->plus3) return n ? m->rom : m->rom0;
    return n == 0 ? m->rom0 : n == 3 ? m->rom : m->p3rom[n - 1];
}

/* page in the ROM that 7FFD bit 4 (and on a +3, 1FFD bit 2 as the high bit) select */
static void rom_page(Machine *m)
{
    int sel = (m->pg_reg >> 4) & 1;
    if (m->plus3) sel |= (m->p3_reg >> 1) & 2;
    if (sel != m->rom_sel) { memcpy(m->mem, rom_img(m, sel), 16384); m->rom_sel = sel; }
}

void machine_repage_rom(Machine *m) { m->rom_sel = -1; rom_page(m); }

static void page_write(Machine *m, uint8_t v)
{
    m->pg_writes++;
    if (m->pg_lock) return;
    m->pg_reg = v;
    if (m->rom128) rom_page(m);
    unsigned nb = v & 7, ob = m->pg_cur;
    if (v & 0x20) m->pg_lock = 1;
    m->pg_seen |= 1u << nb;
    if (nb == ob) return;
    if (ob != 5 && ob != 2) memcpy(m->banks[ob], m->mem + 0xC000, 16384);
    if (nb == 5) memcpy(m->mem + 0xC000, m->mem + 0x4000, 16384);
    else if (nb == 2) memcpy(m->mem + 0xC000, m->mem + 0x8000, 16384);
    else memcpy(m->mem + 0xC000, m->banks[nb], 16384);
    m->pg_cur = (uint8_t)nb;
    m->pg_mir = nb == 5 || nb == 2;
}

/* The +3's uPD765 disk controller with no disk drive ready: enough for +3DOS to start up and give up on drive A.
   Command bytes go in at 3FFD; 2FFD is the main status (80 = ready for a command byte, D0 = a result byte to read). */
static void fdc_write(Machine *m, uint8_t v)
{
    static const uint8_t len[32] = { [2] = 9, [3] = 3, [4] = 2, [5] = 9, [6] = 9, [7] = 2, [8] = 1, [9] = 9, [10] = 2, [12] = 9,
                                     [13] = 6, [15] = 3, [17] = 9, [25] = 9, [29] = 9 };
    if (m->fdc_nr) return;                        /* a result is waiting to be read */
    if (!m->fdc_nc) m->fdc_need = len[v & 31] ? len[v & 31] : 1;
    m->fdc_cmd[m->fdc_nc++] = v;
    if (m->fdc_nc < m->fdc_need) return;
    uint8_t c = m->fdc_cmd[0] & 31, d = m->fdc_need > 1 ? m->fdc_cmd[1] & 3 : 0;
    m->fdc_nc = 0; m->fdc_ri = 0; m->fdc_nr = 0;
    switch (c) {
    case 3: break;                                                     /* SPECIFY */
    case 4: m->fdc_res[0] = d; m->fdc_nr = 1; break;                   /* SENSE DRIVE STATUS: not ready, not track 0 */
    case 7: case 15: m->fdc_st0 = 0x48 | d; m->fdc_int = 1; break;    /* RECALIBRATE / SEEK: ends at once, not ready */
    case 8:                                                            /* SENSE INTERRUPT STATUS */
        if (m->fdc_int) { m->fdc_res[0] = m->fdc_st0; m->fdc_res[1] = 0; m->fdc_nr = 2; m->fdc_int = 0; }
        else { m->fdc_res[0] = 0x80; m->fdc_nr = 1; }
        break;
    default:
        if (m->fdc_need >= 2) {                                        /* reads, writes, READ ID, FORMAT: not ready */
            m->fdc_res[0] = 0x48 | d; m->fdc_res[1] = 0; m->fdc_res[2] = 0;
            m->fdc_res[3] = m->fdc_cmd[2]; m->fdc_res[4] = m->fdc_cmd[3]; m->fdc_res[5] = m->fdc_cmd[4]; m->fdc_res[6] = m->fdc_cmd[5];
            m->fdc_nr = 7;
        } else { m->fdc_res[0] = 0x80; m->fdc_nr = 1; }                 /* invalid command */
    }
}

static uint8_t fdc_read(Machine *m)
{
    if (!m->fdc_nr) return 0xff;
    uint8_t v = m->fdc_res[m->fdc_ri++];
    if (m->fdc_ri >= m->fdc_nr) m->fdc_nr = 0;
    return v;
}

static void m_out(void *c, uint16_t port, uint8_t v)
{
    Machine *m = c;
    io_contend(m, port);
    if ((port & 0xC002) == 0x4000) page_write(m, v);      /* 7FFD: A15 low, A14 high, A1 low */
    if (m->plus3 && (port & 0xF002) == 0x1000 && !m->pg_lock) {   /* 1FFD: A15-A12 = 0001, A1 low */
        if ((v & 1) && !(m->p3_reg & 1) && getenv("ZXD_P3DBG")) fprintf(stderr, "  +3 special paging %02X at PC=%04X (not emulated)\n", v, m->cpu.pc);
        m->p3_reg = v; rom_page(m);
    }
    if (m->plus3 && (port & 0xF002) == 0x3000) fdc_write(m, v);          /* 3FFD: disk controller data */
    if (!(port & 1)) {
        m->border = v & 7;
        if (m->tape_on && m->cpu.pc >= 0x4000) m->bord_ram[v & 7]++;   /* border colours a loader in RAM writes (Elite Uni-Loader: rainbow) */
    }
}

/* advance tape position to the CPU's current time and return the EAR level */
static int tape_ear_at(Machine *m, uint64_t now)
{
    Tape *t = m->tape;
    if (!m->tape_on || !t) return 0;
    if (m->hold) { m->tt0 = now; return t->seg[m->tidx].level; }
    while (m->tidx < t->nseg && now >= m->tt0 + t->seg[m->tidx].len) {
        m->tt0 += t->seg[m->tidx].len;
        m->tidx++;
        if (m->tidx < t->nseg && t->seg[m->tidx].stop && m->hold_done != m->tidx + 1) {
            m->hold = 1; m->hold_t = m->tt0; m->nholds++; m->tt0 = now;
            return t->seg[m->tidx].level;
        }
    }
    return m->tidx < t->nseg ? t->seg[m->tidx].level : 0;
}

static int tape_ear(Machine *m) { return tape_ear_at(m, m->cpu.t); }

static uint8_t m_in(void *c, uint16_t port)
{
    Machine *m = c;
    if (!(port & 1)) {
        uint8_t v = 0x1f;
        for (int r = 0; r < 8; r++)
            if (!(port & (0x100 << r))) v &= m->keys[r];
        io_contend(m, port);
        int ear = tape_ear_at(m, m->cpu.t + m->cpu.tc + 1);
        if (m->tape_on && ear != m->ear_last) {
            m->epoch++;
            m->t_lastedge = m->cpu.t;
            m->ear_last = ear;
            if (m->edge_frame != m->frames) { m->edge_frame = m->frames; m->edges_in_frame = 0; }
            if (++m->edges_in_frame >= 8) m->heavy_t = m->cpu.t;
        }
        if (m->ear_invert && m->tape_on) ear ^= 1;
        return (uint8_t)(v | 0xa0 | (ear << 6));
    }
    /* Port 0x1F is the Kempston joystick port.  A plain 48K has no interface there, so the read returns whatever the
       ULA happens to be putting on the bus (the floating bus below), mostly 0xFF.  Speedlock's later series reads it
       256 times in its start-up check and takes a different path when the value is 0, so a fixed 0 breaks it. */
    /* The later Softlock (PHM Pegasus) takes the key of its decrypter from port 005F: IN C,(C); LD A,(HL); XOR C; LD (HL),A; ...
       It only works when that reads FF, so on a real 48K it depends on where the beam is when the block ends. */
    if (m->plus3) {     /* no floating bus on a +3: unattached ports read FF */
        if ((port & 0xF002) == 0x2000) return m->fdc_nr ? 0xD0 : 0x80;     /* 2FFD: disk controller status */
        if ((port & 0xF002) == 0x3000) return fdc_read(m);                  /* 3FFD: disk controller data */
        return 0xff;
    }
    if (m->joy_ff && ((port & 0xFF) == 0x1F || (port & 0xFF) == 0x7F)) return 0xff;
    if (port == 0x005F) {
        static const uint8_t sl2[] = { 0xED, 0x48, 0x7E, 0xA9, 0x77, 0x23, 0x1B, 0x7A, 0xB3 };
        for (unsigned k = 0; k <= 2; k += 2) { unsigned a = (uint16_t)(m->cpu.pc - k); if (a < 0xFF00 && !memcmp(m->mem + a, sl2, sizeof sl2)) return 0xff; }
    }
    {   /* unattached port: the ULA's floating bus */
        uint64_t f = m->cpu.t + m->cpu.tc + 2 - m->frame_start;
        if (f < 14338 || f >= 14338 + 192 * 224) return 0xff;
        unsigned line = (unsigned)((f - 14338) / 224), pos = (unsigned)((f - 14338) % 224);
        if (pos >= 128 || (pos & 7) >= 4) return 0xff;
        unsigned col = (pos >> 3) * 2 + ((pos & 2) ? 1 : 0);
        unsigned addr = (pos & 1) ? 0x5800 + (line >> 3) * 32 + col
                                  : 0x4000 | ((line & 0xC0) << 5) | ((line & 7) << 8) | ((line & 0x38) << 2) | col;
        return m->mem[addr];
    }
}

int machine_init(Machine *m, const char *rom_path, char *err, size_t errsz)
{
    memset(m, 0, sizeof *m);
    FILE *fp = fopen(rom_path, "rb");
    if (!fp) { snprintf(err, errsz, "cannot open ROM '%s'", rom_path); return -1; }
    size_t n = fread(m->rom, 1, sizeof m->rom, fp);
    int extra = fgetc(fp);
    fclose(fp);
    if (n != 16384 || extra != EOF) {
        snprintf(err, errsz, "'%s' is not a 16384-byte 48K ROM image", rom_path);
        return -1;
    }
    memcpy(m->mem, m->rom, sizeof m->rom);
    m->cpu.ctx = m;
    m->cpu.rd = m_rd; m->cpu.wr = m_wr; m->cpu.in = m_in; m->cpu.out = m_out;
    z80_reset(&m->cpu);
    memset(m->keys, 0xff, sizeof m->keys);
    m->trap_enabled = 1;
    m->contention = 1;
    m->pg_reg = 0x10; m->pg_seen = 1;           /* bank 0 at C000, ROM 1 (the 48K ROM, the only one we have) */
    return 0;
}

int machine_use_rom0(Machine *m, const char *path, char *err, size_t errsz)
{
    FILE *fp = fopen(path, "rb");
    if (!fp) { snprintf(err, errsz, "cannot open ROM '%s'", path); return -1; }
    size_t n = fread(m->rom0, 1, sizeof m->rom0, fp);
    int extra = fgetc(fp);
    fclose(fp);
    if (n != 16384 || extra != EOF) { snprintf(err, errsz, "'%s' is not a 16384-byte ROM image", path); return -1; }
    m->rom128 = 1; m->rom_sel = 0;
    memcpy(m->mem, m->rom0, 16384);
    m->pg_reg = 0; m->pg_seen = 1;
    return 0;
}

int machine_use_plus3(Machine *m, const char *prefix, char *err, size_t errsz)
{
    uint8_t img[4][16384];
    FILE *fp = fopen(prefix, "rb");
    if (fp) {                                    /* one 64K file: ROMs 0-3 in order */
        size_t n = fread(img, 1, sizeof img, fp);
        int extra = fgetc(fp);
        fclose(fp);
        if (n != sizeof img || extra != EOF) { snprintf(err, errsz, "'%s' is not a 65536-byte +3 ROM image", prefix); return -1; }
    } else for (int i = 0; i < 4; i++) {
        char path[512];
        snprintf(path, sizeof path, "%s%d.rom", prefix, i);
        if (!(fp = fopen(path, "rb"))) { snprintf(err, errsz, "cannot open +3 ROM '%s'", path); return -1; }
        size_t n = fread(img[i], 1, 16384, fp);
        int extra = fgetc(fp);
        fclose(fp);
        if (n != 16384 || extra != EOF) { snprintf(err, errsz, "'%s' is not a 16384-byte ROM image", path); return -1; }
    }
    memcpy(m->rom0, img[0], 16384); memcpy(m->p3rom[0], img[1], 16384); memcpy(m->p3rom[1], img[2], 16384); memcpy(m->rom, img[3], 16384);
    m->rom128 = 1; m->plus3 = 1; m->rom_sel = 0; m->p3_reg = 0;
    memcpy(m->mem, m->rom0, 16384);
    m->pg_reg = 0; m->pg_seen = 1;
    return 0;
}

void machine_free(Machine *m) { free(m->xfers); m->xfers = NULL; }

void machine_tape_play(Machine *m, Tape *t)
{
    m->tape = t; m->tape_on = 1; m->tidx = 0; m->tt0 = m->cpu.t; m->hold = 0; m->hold_done = 0; m->nholds = 0;
    m->ear_last = 0; m->epoch++; m->t_lastedge = m->cpu.t;
}

void machine_tape_release(Machine *m)
{
    if (!m->hold) return;
    m->hold = 0; m->hold_done = m->tidx + 1; m->tt0 = m->cpu.t; m->epoch++; m->t_lastedge = m->cpu.t;
}

/* keyboard matrix: row (port high byte bit), column bit */
void machine_press_key(Machine *m, char key)
{
    static const char *rows[8] = { "\0ZXCV", "ASDFG", "QWERT", "12345", "09876", "POIUY", "\nLKJH", " \0MNB" };
    memset(m->keys, 0xff, sizeof m->keys);
    if (!key) return;
    if (key >= 'a' && key <= 'z') key = (char)(key - 32);
    for (int r = 0; r < 8; r++)
        for (int c = 0; c < 5; c++)
            if (rows[r][c] == key && key) { m->keys[r] &= (uint8_t)~(1 << c); return; }
}

int machine_tape_done(Machine *m)
{
    if (!m->tape_on) return 0;
    tape_ear(m);
    return m->tidx >= m->tape->nseg;
}

/* ROM LD-BYTES (0x0556) fast-load: A = flag, carry = LOAD, DE = length, IX = address.
   alt: entered at 0562, past LD-BYTES' own INC D / EX AF,AF' / DEC D / DI / border / PUSH SA/LD-RET (Driller (Hit
   Squad) calls 0562 itself); the flag and the LOAD carry are then in A' and F'. */
unsigned machine_trap_delay;   /* --int-phase N: T-states added after the first fast-loaded ROM block.  On a real machine the time a tape
                                 block ends is random against the frame interrupt; here it is the same on every run, and for a
                                 Speedlock variant it put an interrupt into a decrypter keyed on R every time (Athena, Mag Max) */
static int rom_trap(Machine *m, int alt)
{
    Z80 *z = &m->cpu;
    uint8_t want = alt ? z->a2 : z->a, fl = alt ? z->f2 : z->f;
    Tape *t = m->tape;
    tape_ear(m);
    /* Which block would the real ROM loader pick up?  It syncs on the next pilot tone it sees, so the
       block currently under the tape head still counts if we are before its data; blocks whose data
       has already started (or that are custom/turbo) cannot be taken over by the shortcut. */
    size_t bi = 0, found = (size_t)-1;
    while (bi < t->nblk && t->blk[bi].first + t->blk[bi].nseg <= m->tidx) bi++;
    for (; bi < t->nblk; bi++) {
        TBlock *k = &t->blk[bi];
        if (!k->data && k->id == 0x20) continue;              /* plain pause */
        if (!k->data || !k->standard) break;                  /* custom loader territory: run it for real */
        if (k->dstart <= m->tidx) continue;                   /* too late for this one */
        if (k->data[0] == want) { found = bi; break; }        /* flag byte matches what LD-BYTES wants */
    }
    if (found == (size_t)-1) return 0;

    TBlock *k = &t->blk[found];
    int load = fl & FC;
    uint16_t de = (uint16_t)((z->d << 8) | z->e);
    if (alt && k->len != (size_t)de + 2) return 0;   /* a direct 0562 caller may read one long block in pieces (Pole Position) */
    uint16_t ix = (uint16_t)((z->ixh << 8) | z->ixl);
    uint8_t par = k->data[0];
    size_t i = 0;
    int ok = 1;
    for (; i < de; i++) {
        if (1 + i >= k->len) { ok = 0; break; }
        uint8_t b = k->data[1 + i];
        uint16_t a = (uint16_t)(ix + i);
        if (load) m_wr(m, a, b);
        else if (m->mem[a] != b) { ok = 0; break; }
        par ^= b;
    }
    if (ok) {
        if (1 + (size_t)de >= k->len) ok = 0;
        else ok = (par ^ k->data[1 + de]) == 0;
    }
    ix = (uint16_t)(ix + i); de = (uint16_t)(de - i);
    z->ixh = ix >> 8; z->ixl = ix & 0xff;
    z->d = de >> 8; z->e = de & 0xff;
    if (ok) { z->a = 0; z->h = 0; z->f = 0x93; }   /* what the ROM leaves after its final "LD A,H / CP 1 / RET" (checksum byte 0) */
    else z->f = (uint8_t)(z->f & ~FC);

    uint16_t ret = (uint16_t)(m->mem[z->sp] | (m->mem[(uint16_t)(z->sp + 1)] << 8));
    z->sp += 2;
    z->pc = ret;

    m->tidx = k->pstart;                         /* tape head is now at the end of the data... */
    m->tt0 = z->t;                               /* ...and the trailing pause plays out from this moment */
    m->epoch++; m->t_lastedge = z->t;
    m->trapped_blocks++;
    m->heavy_t = z->t;
    /* --int-phase: the frame interrupt comes at another point of what follows.  Only once, after the first fast-loaded block:
       added after every block, 1/4 frame times 4 blocks is a whole frame and changes nothing (Brian Bloodaxe) */
    if (m->trapped_blocks == 1) z->t += machine_trap_delay;
    return 1;
}

static void log_xfer(Machine *m, uint16_t src, uint16_t dst)
{
    if (m->xfer_epoch[dst >> 8] == m->epoch + 1) return;
    m->xfer_epoch[dst >> 8] = m->epoch + 1;
    if (m->nx == m->cx) {
        m->cx = m->cx ? m->cx * 2 : 1024;
        m->xfers = realloc(m->xfers, m->cx * sizeof(Xfer));
        if (!m->xfers) { m->nx = m->cx = 0; return; }
    }
    m->xfers[m->nx++] = (Xfer){ m->cpu.t, dst, src, m->epoch };
}

int machine_step(Machine *m)
{
    Z80 *z = &m->cpu;

    if (z->t >= m->frame_start + FRAME_T) { m->frame_start += FRAME_T; m->frames++; m->int_pending = 1; }
    if (m->int_pending) {
        if (z->t - m->frame_start >= 32) m->int_pending = 0;
        else if (z80_interrupt(z)) m->int_pending = 0;
    }

    uint16_t pc = z->pc;
    if (pc == 0x0556 && BASIC_ROM_PAGED(m) && m->tape_on && m->trap_enabled && rom_trap(m, 0)) return 10;
    if (pc == 0x0562 && BASIC_ROM_PAGED(m) && m->tape_on && m->trap_enabled) {
        uint16_t prev = m->ring[(m->ringi - 1) & 63];          /* jumped here, not run on from 0556 (where the trap declined) */
        if ((prev < 0x0556 || prev > 0x0561) && rom_trap(m, 1)) return 10;
    }

    if (pc >= 0x4000) {
        if (m->track) {
            m->page_hit[pc >> 8] = 1;
            m->page_last[pc >> 8] = m->frames;
            m->page_ever[pc >> 8] = 1;
        }
        if (m->tape_on && !m->first_ram_seen) {
            m->first_ram_seen = 1;
            m->first_ram_pc = pc;
            memcpy(m->first_ram_mem, m->mem, sizeof m->mem);
            #define W16(a) ((uint16_t)(m->mem[a] | (m->mem[(a) + 1] << 8)))
            m->sv_prog = W16(0x5c53); m->sv_vars = W16(0x5c4b); m->sv_eline = W16(0x5c59);
            m->sv_stkend = W16(0x5c65); m->sv_ramtop = W16(0x5cb2);
        }
    }

    int c = z80_step(z);

    m->ring[m->ringi++ & 63] = pc;
    if (m->mem[0x5C3A] != m->errdbg_prev) { m->errdbg_prev = m->mem[0x5C3A]; if (m->errdbg_prev != 0xFF) { m->errdbg_pc = pc; for (int k = 0; k < 64; k++) m->ringcp[k] = m->ring[(m->ringi + k) & 63]; m->errdbg_stkend = (uint16_t)(m->mem[0x5C65] | m->mem[0x5C66] << 8); m->errdbg_sp = z->sp; for (int k = 0; k < 12; k++) m->errdbg_stk[k] = m->mem[(z->sp + k) & 0xffff]; } }
    if (z->pc == 8) { m->rst8_sp = z->sp; m->rst8_ret = (uint16_t)(m->mem[z->sp] | m->mem[(z->sp + 1) & 0xffff] << 8); m->rst8_n++; }
    for (int w = 0; w < 2; w++)
        if (m->watch_en[w] && !m->watch_hit[w] && z->pc == m->watch_pc[w]) {
            int sig_ok = 1;
            for (int k = 0; k < m->watch_siglen[w]; k++) if (m->mem[(z->pc + k) & 0xffff] != m->watch_sig[w][k]) { sig_ok = 0; break; }
            if (!sig_ok) {
                if (getenv("ZXD_DBG")) { fprintf(stderr, "  watch %04X: code differs:", z->pc); for (int k = 0; k < m->watch_siglen[w]; k++) fprintf(stderr, " %02X/%02X", m->mem[(z->pc + k) & 0xffff], m->watch_sig[w][k]); fprintf(stderr, "\n"); }
                continue;
            }
            m->watch_hit[w] = 1;
            memcpy(m->watch_mem[w], m->mem, sizeof m->mem);
            memcpy(m->watch_banks[w], m->banks, sizeof m->banks);
            m->watch_cur[w] = m->pg_cur; m->watch_reg[w] = m->pg_reg; m->watch_sp[w] = z->sp;
        }

    if (m->track && z->pc >= 0x4000) {
        int d = (int)z->pc - (int)pc;
        if ((d >= 0x100 || d <= -0x100) && (z->pc >> 8) != (pc >> 8)) log_xfer(m, pc, z->pc);
    }
    return c;
}

void machine_run_frames(Machine *m, unsigned n)
{
    uint64_t end = m->cpu.t + (uint64_t)n * FRAME_T;
    while (m->cpu.t < end && !m->watch_hit[1]) machine_step(m);     /* stop at the watched start address: a fast-loaded game can start before the boot keys are done */
}

static void keys_down(Machine *m, int row1, int bit1, int row2, int bit2)
{
    memset(m->keys, 0xff, sizeof m->keys);
    m->keys[row1] &= (uint8_t)~(1 << bit1);
    if (row2 >= 0) m->keys[row2] &= (uint8_t)~(1 << bit2);
}

int machine_boot_and_load(Machine *m, Tape *t)
{
    if (m->rom128) {
        machine_run_frames(m, 300);                    /* 128K start-up: RAM test, then the menu with Tape Loader selected */
        m->pg_writes = 0; m->pg_seen = 1u << m->pg_cur;   /* the ROM's own RAM test must not look like a 128K game */
        memcpy(m->boot_mem, m->mem, sizeof m->mem);
        machine_tape_play(m, t);
        keys_down(m, 6, 0, -1, 0); machine_run_frames(m, 10);          /* ENTER: Tape Loader (LOAD "") */
        memset(m->keys, 0xff, 8);
        return 0;
    }
    machine_run_frames(m, 150);                        /* ROM start-up */
    m->mem[0x5C3B] |= 0x10;      /* FLAGS bit 4: what a 128K machine reports in 128 BASIC; "128K only" BASIC loaders PEEK it (bit unused on 48K) */
    memcpy(m->boot_mem, m->mem, sizeof m->mem);
    keys_down(m, 6, 3, -1, 0); machine_run_frames(m, 10);              /* J      -> LOAD */
    memset(m->keys, 0xff, 8);  machine_run_frames(m, 10);
    for (int i = 0; i < 2; i++) {
        keys_down(m, 7, 1, 5, 0); machine_run_frames(m, 10);           /* SS + P -> "    */
        memset(m->keys, 0xff, 8); machine_run_frames(m, 10);
    }
    machine_tape_play(m, t);
    keys_down(m, 6, 0, -1, 0); machine_run_frames(m, 10);              /* ENTER          */
    memset(m->keys, 0xff, 8);
    return 0;
}
