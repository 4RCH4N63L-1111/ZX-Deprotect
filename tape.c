/* TAP / TZX reader: converts tape files into a list of constant-level segments */
#include "tape.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define PILOT 2168
#define SYNC1 667
#define SYNC2 735
#define ZERO  855
#define ONE   1710
#define MS    3500u

typedef struct { Tape *t; int level; int last_pulse; char err[96]; unsigned pad_zero; } Build;

int tape_pilot_parity;    /* --pilot-parity (see tape.h) */
static int want_parity = -1; /* while reloading: the pilot-count parity every custom-speed ID11 block gets */
int tape_pad_tail;
int tape_speed_permille;   /* --slow-tape (see tape.h) */
int tape_di_markers, tape_di_fixed;
int tape_min_gap_ms;   /* --long-gaps (see tape.h) */   /* Digital Integration marker tones (see tape.h) */    /* --pad-tail: zero bytes played after every data block of 16K or more (see tape.h) */

static int near(unsigned a, unsigned b) { return a + a / 10 >= b && b + b / 10 >= a; }

/* A ROM-timed block whose last byte is only partly recorded (TZX "used bits" < 8) still loads with LD-BYTES when
   that byte is a stray tail after the checksum: the bytes before it XOR to 0 (Busy soft tapes, Ultrasoft: every
   block ends with 5 extra bits). */
static int rom_tail_ok(const uint8_t *d, size_t n)
{
    if (n < 3) return 0;
    uint8_t x = 0;
    for (size_t i = 0; i + 1 < n; i++) x ^= d[i];
    return x == 0;
}

static int add_seg(Build *b, uint32_t len, int level)
{
    Tape *t = b->t;
    if (t->nseg == t->cap) {
        t->cap = t->cap ? t->cap * 2 : 1 << 16;
        t->seg = realloc(t->seg, t->cap * sizeof(Seg));
        if (!t->seg) return -1;
    }
    if (tape_speed_permille) len = (uint32_t)(((uint64_t)len * (unsigned)tape_speed_permille + 500) / 1000);
    t->seg[t->nseg].len = len;
    t->seg[t->nseg].level = (uint8_t)level;
    t->seg[t->nseg].stop = 0;
    t->nseg++;
    b->level = level;
    return 0;
}
static int pulse(Build *b, uint32_t len) { int r = add_seg(b, len, !b->level); b->last_pulse = 1; return r; }
static int pause_ms(Build *b, unsigned ms)
{
    if (!ms) return 0;
    int after_pulse = b->last_pulse;
    b->last_pulse = 0;
    if (b->level == 0 && after_pulse) {   /* guarantee an edge ends the preceding pulse */
        if (add_seg(b, MS, 1)) return -1;
        return ms > 1 ? add_seg(b, (ms - 1) * MS, 0) : 0;
    }
    return add_seg(b, ms * MS, 0);
}

static void pad_pulses(Build *b, unsigned zero) { for (int i = 0; i < tape_pad_tail * 8; i++) { pulse(b, zero); pulse(b, zero); } }

static TBlock *new_block(Build *b, int id, const char *desc)
{
    b->pad_zero = 0;
    Tape *t = b->t;
    if (t->nblk == t->bcap) {
        t->bcap = t->bcap ? t->bcap * 2 : 256;
        t->blk = realloc(t->blk, t->bcap * sizeof(TBlock));
        if (!t->blk) return NULL;
    }
    TBlock *k = &t->blk[t->nblk++];
    memset(k, 0, sizeof *k);
    k->first = t->nseg;
    k->id = id;
    snprintf(k->desc, sizeof k->desc, "%s", desc);
    return k;
}
static void end_block(Build *b, TBlock *k)
{
    k->nseg = b->t->nseg - k->first;
    double ts = 0;
    for (size_t i = k->first; i < b->t->nseg; i++) ts += b->t->seg[i].len;
    k->secs = ts / 3500000.0;
}

static void emit_data(Build *b, const uint8_t *d, size_t n, unsigned zero, unsigned one, int used)
{
    for (size_t i = 0; i < n; i++) {
        int bits = (i == n - 1) ? used : 8;
        for (int bit = 7; bit > 8 - bits - 1 && bit >= 0; bit--) {
            uint32_t l = (d[i] >> bit) & 1 ? one : zero;
            pulse(b, l); pulse(b, l);
        }
    }
}

static int add_data_block(Build *b, int id, const char *desc, const uint8_t *d, size_t n,
                          unsigned pilot, unsigned s1, unsigned s2, unsigned zero, unsigned one,
                          unsigned pcount, int used, unsigned pause)
{
    TBlock *k = new_block(b, id, desc);
    if (!k) return -1;
    if (want_parity >= 0 && id == 0x11 && pcount && (int)(pcount & 1) != want_parity && !near(pilot, PILOT)) pcount++;
    for (unsigned i = 0; i < pcount; i++) pulse(b, pilot);
    if (s1) pulse(b, s1);
    if (s2) pulse(b, s2);
    k->dstart = b->t->nseg;
    emit_data(b, d, n, zero, one, used);
    b->pad_zero = 0;
    if (tape_pad_tail > 0 && n >= 16384) {  /* pulses only: the block's data and length stay as recorded */
        if (pause) pad_pulses(b, zero);
        else b->pad_zero = zero;     /* no pause: padded only if nothing follows (a continuous stream must stay whole) */
    }
    k->pstart = b->t->nseg;
    pause_ms(b, pause);
    k->data = malloc(n ? n : 1);
    if (!k->data) return -1;
    memcpy(k->data, d, n);
    k->len = n;
    k->pilot = pilot; k->s1 = s1; k->s2 = s2; k->zero = zero; k->one = one;
    k->pcount = pcount; k->pause_ms = pause; k->used_bits = used;
    k->standard = n >= 2 && near(pilot, PILOT) && near(s1, SYNC1) && near(s2, SYNC2) &&
                  near(zero, ZERO) && near(one, ONE) && pcount > 1000 && (used == 8 || rom_tail_ok(d, n));
    end_block(b, k);
    return 0;
}

static int load_tap(Build *b, const uint8_t *f, size_t n)
{
    size_t p = 0;
    while (p + 2 <= n) {
        size_t len = f[p] | (f[p + 1] << 8);
        p += 2;
        if (p + len > n) { snprintf(b->err, sizeof b->err, "TAP truncated"); return -1; }
        char d[48];
        snprintf(d, sizeof d, "TAP block %s %zu bytes", len && f[p] < 128 ? "header" : "data", len);
        if (add_data_block(b, 0x10, d, f + p, len, PILOT, SYNC1, SYNC2, ZERO, ONE,
                           len && f[p] < 128 ? 8063 : 3223, 8, 1000)) return -1;
        p += len;
    }
    return 0;
}

#define U8(o)  (f[(o)])
#define U16(o) (f[(o)] | (f[(o) + 1] << 8))
#define U24(o) (f[(o)] | (f[(o) + 1] << 8) | (f[(o) + 2] << 16))
#define U32(o) ((uint32_t)U24(o) | ((uint32_t)f[(o) + 3] << 24))
#define NEED(c) do { if ((size_t)(p + (c)) > n) { snprintf(b->err, sizeof b->err, "TZX truncated at block id %02X", id); return -1; } } while (0)

/* total size in bytes (including the id byte) of the TZX block starting at f[p]; 0 if malformed */
static size_t tzx_size(const uint8_t *f, size_t n, size_t p)
{
    int id = f[p];
    size_t q = p + 1, s;
#define HAVE(c) do { if (q + (c) > n) return 0; } while (0)
    switch (id) {
    case 0x10: HAVE(4); s = 5 + U16(q + 2); break;
    case 0x11: HAVE(18); s = 19 + U24(q + 15); break;
    case 0x12: s = 5; break;
    case 0x13: HAVE(1); s = 2 + 2 * U8(q); break;
    case 0x14: HAVE(10); s = 11 + U24(q + 7); break;
    case 0x15: HAVE(8); s = 9 + U24(q + 5); break;
    case 0x18: case 0x19: HAVE(4); s = 5 + U32(q); break;
    case 0x20: s = 3; break;
    case 0x21: case 0x30: HAVE(1); s = 2 + U8(q); break;
    case 0x22: case 0x25: case 0x27: s = 1; break;
    case 0x23: case 0x24: s = 3; break;
    case 0x26: HAVE(2); s = 3 + 2 * U16(q); break;
    case 0x28: case 0x32: HAVE(2); s = 3 + U16(q); break;
    case 0x2A: s = 5; break;
    case 0x2B: s = 6; break;
    case 0x31: HAVE(2); s = 3 + U8(q + 1); break;
    case 0x33: HAVE(1); s = 2 + 3 * U8(q); break;
    case 0x35: HAVE(20); s = 21 + U32(q + 16); break;
    case 0x40: HAVE(4); s = 5 + U24(q + 1); break;
    case 0x5A: s = 10; break;
    default: return 0;
    }
    return p + s > n ? 0 : s;
}

/* ID 0x19 generalized data block */
static int gen_block(Build *b, const uint8_t *f, size_t p, size_t end, unsigned pause)
{
    uint32_t totp = U32(p + 6); unsigned npp = U8(p + 10), asp = U8(p + 11);
    uint32_t totd = U32(p + 12); unsigned npd = U8(p + 16), asd = U8(p + 17);
    if (!asp && totp) asp = 256;
    if (!asd && totd) asd = 256;
    size_t q = p + 18;
    TBlock *k = new_block(b, 0x19, "ID19 generalized data");
    if (!k) return -1;
    #define SYMPULSES(base, idx, npx) ((base) + (size_t)(idx) * (1 + 2 * (size_t)(npx)))
    size_t pdef = q, ddef = 0;
    if (totp) {
        q += (size_t)asp * (1 + 2 * npp);
        if (q + (size_t)totp * 3 > end) return -1;
        size_t prle = q;
        for (uint32_t i = 0; i < totp; i++) {
            unsigned sym = U8(prle + i * 3), rep = U16(prle + i * 3 + 1);
            if (sym >= asp) return -1;
            size_t s = SYMPULSES(pdef, sym, npp);
            for (unsigned r = 0; r < rep; r++) {
                int fl = U8(s);
                for (unsigned j = 0; j < npp; j++) {
                    unsigned len = U16(s + 1 + j * 2);
                    if (!len) break;
                    int lvl = j == 0 ? (fl == 0 ? !b->level : fl == 1 ? b->level : fl == 2 ? 0 : 1) : !b->level;
                    if (add_seg(b, len, lvl)) return -1;
                    b->last_pulse = 1;
                }
            }
        }
        q = prle + (size_t)totp * 3;
    }
    if (totd) {
        ddef = q;
        q += (size_t)asd * (1 + 2 * npd);
        unsigned nb = 0; while ((1u << nb) < asd) nb++;
        if (!nb) nb = 1;
        size_t bits = (size_t)totd * nb;
        if (q + (bits + 7) / 8 > end) return -1;
        for (uint32_t i = 0; i < totd; i++) {
            unsigned sym = 0;
            for (unsigned j = 0; j < nb; j++) {
                size_t bit = (size_t)i * nb + j;
                sym = (sym << 1) | ((f[q + bit / 8] >> (7 - bit % 8)) & 1);
            }
            if (sym >= asd) return -1;
            size_t s = SYMPULSES(ddef, sym, npd);
            int fl = U8(s);
            for (unsigned j = 0; j < npd; j++) {
                unsigned len = U16(s + 1 + j * 2);
                if (!len) break;
                int lvl = j == 0 ? (fl == 0 ? !b->level : fl == 1 ? b->level : fl == 2 ? 0 : 1) : !b->level;
                if (add_seg(b, len, lvl)) return -1;
                b->last_pulse = 1;
            }
        }
    }
    pause_ms(b, pause);
    end_block(b, k);
    return 0;
}

#define MAXSEG 120000000u

static int load_tzx(Build *b, const uint8_t *f, size_t n)
{
    if (n < 10) { snprintf(b->err, sizeof b->err, "TZX too short"); return -1; }
    /* index every block so jumps, calls and loops can address them */
    size_t cap = 1024, nb = 0;
    size_t *off = malloc(cap * sizeof *off);
    if (!off) return -1;
    for (size_t p = 10; p < n; ) {
        size_t s = tzx_size(f, n, p);
        if (!s) {
            snprintf(b->err, sizeof b->err, "unsupported or truncated TZX block id 0x%02X at offset %zu", f[p], p);
            free(off); return -1;
        }
        if (nb + 2 > cap) { cap *= 2; off = realloc(off, cap * sizeof *off); if (!off) return -1; }
        off[nb++] = p; p += s;
    }
    off[nb] = n;

    long loop_start = -1; unsigned loop_cnt = 0;
    long calls[64]; int ncall = 0;       /* call stack: block to resume at */
    long ret_after = 0; unsigned call_rem = 0; long call_base = 0; (void)ret_after; (void)call_rem; (void)call_base;
    long bi = 0;
    unsigned long guard = 0; unsigned back_jumps = 0;
    int rc = 0;
    while (bi < (long)nb) {
        if (b->t->nseg > MAXSEG || ++guard > 50000000ul) { snprintf(b->err, sizeof b->err, "TZX loops/jumps never end"); rc = -1; break; }
        size_t p = off[bi];
        int id = f[p++];
        size_t next_end = off[bi + 1];
        char d[48];
        long jump = 1;
        switch (id) {
        case 0x10: {
            unsigned pause = U16(p); size_t len = U16(p + 2); p += 4;
            snprintf(d, sizeof d, "ID10 standard %zu bytes", len);
            if (add_data_block(b, id, d, f + p, len, PILOT, SYNC1, SYNC2, ZERO, ONE,
                               len && f[p] < 128 ? 8063 : 3223, 8, pause)) rc = -1;
            break;
        }
        case 0x11: {
            unsigned pil = U16(p), s1 = U16(p + 2), s2 = U16(p + 4), z = U16(p + 6), o = U16(p + 8);
            unsigned pc = U16(p + 10); int used = U8(p + 12); unsigned pause = U16(p + 13);
            size_t len = U24(p + 15); p += 18;
            snprintf(d, sizeof d, "ID11 turbo %zu bytes", len);
            if (add_data_block(b, id, d, f + p, len, pil, s1, s2, z, o, pc, used ? used : 8, pause)) rc = -1;
            break;
        }
        case 0x12: {
            unsigned l = U16(p), c = U16(p + 2);
            TBlock *k = new_block(b, id, "ID12 pure tone"); if (!k) { rc = -1; break; }
            for (unsigned i = 0; i < c; i++) pulse(b, l);
            end_block(b, k); break;
        }
        case 0x13: {
            unsigned c = U8(p); p++;
            TBlock *k = new_block(b, id, "ID13 pulse sequence"); if (!k) { rc = -1; break; }
            for (unsigned i = 0; i < c; i++) pulse(b, U16(p + i * 2));
            end_block(b, k); break;
        }
        case 0x14: {
            unsigned z = U16(p), o = U16(p + 2); int used = U8(p + 4);
            unsigned pause = U16(p + 5); size_t len = U24(p + 7); p += 10;
            snprintf(d, sizeof d, "ID14 pure data %zu bytes", len);
            if (add_data_block(b, id, d, f + p, len, 0, 0, 0, z, o, 0, used ? used : 8, pause)) rc = -1;
            break;
        }
        case 0x15: {
            unsigned tp = U16(p), pause = U16(p + 2); int used = U8(p + 4);
            size_t len = U24(p + 5); p += 8;
            TBlock *k = new_block(b, id, "ID15 direct recording"); if (!k) { rc = -1; break; }
            int cur = -1; uint32_t run = 0;
            for (size_t i = 0; i < len; i++) {
                int bits = (i == len - 1) ? (used ? used : 8) : 8;
                for (int bit = 7; bit > 7 - bits; bit--) {
                    int v = (f[p + i] >> bit) & 1;
                    if (v == cur) run += tp;
                    else { if (cur >= 0) add_seg(b, run, cur); cur = v; run = tp; }
                }
            }
            if (cur >= 0) add_seg(b, run, cur);
            pause_ms(b, pause);
            end_block(b, k); break;
        }
        case 0x18:
            snprintf(b->err, sizeof b->err, "TZX CSW recording (0x18) not supported");
            rc = -1; break;
        case 0x19: {
            unsigned pause = U16(p + 4);
            if (gen_block(b, f, p, next_end, pause)) {
                snprintf(b->err, sizeof b->err, "malformed TZX generalized data block"); rc = -1;
            }
            break;
        }
        case 0x20: {
            unsigned ms = U16(p);
            TBlock *k = new_block(b, id, ms ? "ID20 pause" : "ID20 stop the tape"); if (!k) { rc = -1; break; }
            pause_ms(b, ms ? ms : 1);
            end_block(b, k);
            if (!ms && k->nseg) b->t->seg[k->first].stop = 1;     /* a real deck stops here until Play is pressed */
            break;
        }
        case 0x2A: {            /* stop the tape if in 48K mode: this machine is a 48K */
            TBlock *k = new_block(b, id, "ID2A stop the tape (48K)"); if (!k) { rc = -1; break; }
            pause_ms(b, 1); end_block(b, k);
            if (k->nseg) b->t->seg[k->first].stop = 2;          /* 2: what follows is for 128K machines only */
            break;
        }
        case 0x23:
            /* a jump back that never ends (Magic Johnson's Basketball: the MENU group recorded again and again, so the game can
               load it once more; the tape jumps back to it for ever): repeat it 4 times, then go on past the jump */
            jump = (int16_t)U16(p);
            if (jump < 0 && ++back_jumps > 4) jump = 1;
            break;
        case 0x24: loop_cnt = U16(p); loop_start = bi; break;
        case 0x25:
            if (loop_start >= 0 && loop_cnt > 1) {
                if (loop_start + 1 == bi) loop_cnt = 1;     /* empty loop: nothing between start and end to repeat */
                else { loop_cnt--; jump = loop_start + 1 - bi; }
            }
            break;
        case 0x26: {
            unsigned c = U16(p);
            if (c && ncall < 64) { calls[ncall++] = bi; jump = (int16_t)U16(p + 2); }
            break;
        }
        case 0x27: break;                         /* call/return handled below */
        case 0x2B: b->level = U8(p + 4) ? 1 : 0; break;
        default: break;                           /* text, group, archive, hardware info, snapshot, ... */
        }
        if (rc) break;
        if (id == 0x27 && ncall > 0) {
            /* return to the block after the call, advancing the call's own sequence is not tracked:
               a CALL SEQUENCE with several targets is run for its first target only */
            jump = calls[--ncall] + 1 - bi;
        }
        long nbi = bi + jump;
        if (jump == 0 || nbi < 0 || nbi > (long)nb) { snprintf(b->err, sizeof b->err, "TZX jump out of range"); rc = -1; break; }
        bi = nbi;
    }
    free(off);
    return rc;
}

void tape_free(Tape *t)
{
    for (size_t i = 0; i < t->nblk; i++) free(t->blk[i].data);
    free(t->blk); free(t->seg);
    memset(t, 0, sizeof *t);
}

/* Digital Integration loader: each turbo block is a TZX group  ID12 pilot (~1140-1210 T)  ID12 marker tone (~2100 T x256)
   ID13 one sync pulse  ID14 data.  The loader waits for 256 pilot pulses, then a pulse at least 10 of its counts away
   from the pilot, then 64 marker pulses of 1340-2600 T, then the sync.  A transfer that lost the marker tone (ATF
   (Zafiro): the pilot just goes on, 1156 x8191 then 1156 x6963, then a 1771 T "sync") can never load; the tone is put
   back at the length of the other blocks: 1.83 x pilot, 256 pulses, sync 0.63 x pilot.  Returns the number repaired. */
static int repair_di_markers(uint8_t *f, size_t n)
{
    int fixed = 0;
    size_t p = 10, prev[3] = { 0, 0, 0 };     /* offsets of the three blocks before this one */
    while (p < n) {
        int id = f[p];
        if (id == 0x14 && prev[0] && prev[1] && prev[2] && f[prev[2]] == 0x12 && f[prev[1]] == 0x12 && f[prev[0]] == 0x13 && f[prev[0] + 1] == 1) {
            size_t a = prev[2] + 1, m = prev[1] + 1, sy = prev[0] + 2;
            unsigned pil = U16(a), mk = U16(m), sync = U16(sy);
            if (pil >= 1000 && pil <= 1350 && mk * 10 >= pil * 9 && mk * 10 <= pil * 11) {
                unsigned nm = (pil * 183 + 50) / 100, ns = (pil * 63 + 50) / 100;
                f[m] = nm & 0xFF; f[m + 1] = nm >> 8; f[m + 2] = 0; f[m + 3] = 1;     /* 256 pulses */
                if (sync > pil) { f[sy] = ns & 0xFF; f[sy + 1] = ns >> 8; }
                fixed++;
            }
        }
        size_t s;
        switch (id) {
        case 0x10: if (p + 5 > n) return fixed; s = 5 + U16(p + 3); break;
        case 0x11: if (p + 19 > n) return fixed; s = 19 + U24(p + 16); break;
        case 0x12: s = 5; break;
        case 0x13: if (p + 2 > n) return fixed; s = 2 + 2 * (size_t)U8(p + 1); break;
        case 0x14: if (p + 11 > n) return fixed; s = 11 + U24(p + 8); break;
        case 0x20: case 0x23: case 0x24: s = 3; break;
        case 0x21: case 0x30: if (p + 2 > n) return fixed; s = 2 + U8(p + 1); break;
        case 0x22: case 0x25: case 0x27: s = 1; break;
        case 0x31: if (p + 3 > n) return fixed; s = 3 + U8(p + 2); break;
        case 0x32: if (p + 3 > n) return fixed; s = 3 + U16(p + 1); break;
        default: return fixed;          /* anything else: leave the rest alone */
        }
        if (id != 0x21 && id != 0x22 && id != 0x30 && id != 0x31 && id != 0x32) { prev[2] = prev[1]; prev[1] = prev[0]; prev[0] = p; }
        p += s;
    }
    return fixed;
}

/* --long-gaps: a gap of 1..3999 ms before a custom-speed block is played as tape_min_gap_ms.  Returns how many. */
static int stretch_gaps(uint8_t *f, size_t n)
{
    int fixed = 0, rom = 0; size_t p = 10, prev_pause = 0;     /* offset of the previous data block's pause field (0 = none) */
    while (p < n) {
        int id = f[p]; size_t s;
        if ((id == 0x11 || id == 0x14) && prev_pause) {
            unsigned ms = U16(prev_pause);
            if (ms && ms < 4000 && ms < (unsigned)tape_min_gap_ms) { f[prev_pause] = tape_min_gap_ms & 0xFF; f[prev_pause + 1] = (uint8_t)(tape_min_gap_ms >> 8); fixed++; }
        }
        /* Tai-Pan 128k (Erbe): 7 ms between the ROM-speed stub and the turbo pilot tone.  The other releases have 14 s of pulses and
           7 s of silence there, while the stub computes */
        if (id == 0x12 && prev_pause && rom && U16(prev_pause) < 100) { f[prev_pause] = 22000 & 0xFF; f[prev_pause + 1] = 22000 >> 8; fixed++; }
        if (id == 0x10 || id == 0x11 || id == 0x14) rom = id == 0x10;
        switch (id) {
        case 0x10: if (p + 5 > n) return fixed; s = 5 + U16(p + 3); prev_pause = p + 1; break;
        case 0x11: if (p + 19 > n) return fixed; s = 19 + U24(p + 16); prev_pause = p + 14; break;
        case 0x14: if (p + 11 > n) return fixed; s = 11 + U24(p + 8); prev_pause = p + 6; break;
        case 0x12: s = 5; prev_pause = 0; break;
        case 0x13: if (p + 2 > n) return fixed; s = 2 + 2 * (size_t)U8(p + 1); prev_pause = 0; break;
        case 0x20: s = 3; prev_pause = 0; break;
        case 0x21: case 0x30: if (p + 2 > n) return fixed; s = 2 + U8(p + 1); break;
        case 0x22: s = 1; break;
        case 0x31: if (p + 3 > n) return fixed; s = 3 + U8(p + 2); break;
        case 0x32: if (p + 3 > n) return fixed; s = 3 + U16(p + 1); break;
        default: return fixed;          /* anything else: leave the rest alone */
        }
        p += s;
    }
    return fixed;
}

/* Tape images with known damage, found by length and CRC-32 of the block.  Techno Cop (Kixx) side A lost one bit (a 1) 506 bytes before
   the end of its 47373-byte block: from there on it equals the Gremlin release shifted by one bit.  With the bit back its
   own checksum is right (with a 0 there it is not).  Returns the number of blocks repaired. */
static int repair_known_damage(uint8_t *f, size_t n)
{
    static const struct { size_t len; uint32_t crc; size_t bit; int val; } K[] = { { 47373, 0x6e2daa90u, 374941, 1 } };
    int fixed = 0;
    for (size_t p = 10; p + 19 <= n; p++) {        /* an ID11 block of that length, wherever it starts */
        if (f[p] != 0x11) continue;
        for (size_t k = 0; k < sizeof K / sizeof *K; k++) {
            if ((size_t)U24(p + 16) != K[k].len || p + 19 + K[k].len > n) continue;
            uint8_t *d = f + p + 19; uint32_t c = 0xFFFFFFFFu;
            for (size_t i = 0; i < K[k].len; i++) { c ^= d[i]; for (int b = 0; b < 8; b++) c = c >> 1 ^ (c & 1 ? 0xEDB88320u : 0); }
            if (~c != K[k].crc) continue;
            size_t at = K[k].bit / 8; unsigned s = K[k].bit % 8, carry = d[at] & 1, hi = 0xFFu << (8 - s) & 0xFF;
            d[at] = (uint8_t)((d[at] & hi) | (K[k].val ? 0x80u >> s : 0) | ((d[at] & ~hi & 0xFF) >> 1));
            for (size_t i = at + 1; i < K[k].len; i++) { unsigned o = d[i] & 1; d[i] = (uint8_t)(carry << 7 | d[i] >> 1); carry = o; }
            fixed++;
        }
    }
    return fixed;
}

/* --long-gaps: Speedlock types 4/5 play ~24 s of a tone broken by pulse pairs between the ROM-speed stub and the first turbo block and
   the loader listens to it.  Road Blasters - Side 1 (Erbe) has plain silence there; the tone of the other releases goes back in.
   Returns the new file (malloc) or NULL when there is nothing to do. */
static uint8_t *restore_tone(const uint8_t *f, size_t n, size_t *nn)
{
    static const uint8_t tone[] = { 0x24, 193, 0, 0x12, 0xB0, 0x06, 254, 0, 0x13, 2, 0xDD, 0x04, 0xDD, 0x04, 0x25,
                                    0x12, 0xB0, 0x06, 254, 0, 0x20, 0x23, 0x09 };      /* 193 x (254 x 1712, 2 x 1245), 254 x 1712, 2339 ms */
    size_t p = 10; int stub = 0;
    while (p + 5 <= n) {
        int id = f[p];
        if (id == 0x10) { stub = U16(p + 1) < 100; p += 5 + (size_t)U16(p + 3); }
        else if (id == 0x21 || id == 0x30) p += 2 + (size_t)U8(p + 1);
        else if (id == 0x22) p++;
        else if (id == 0x32) p += 3 + (size_t)U16(p + 1);
        else if (id == 0x20 && stub && U16(p + 1) >= 20000) {
            uint8_t *g = malloc(n + sizeof tone); if (!g) return NULL;
            memcpy(g, f, p); memcpy(g + p, tone, sizeof tone); memcpy(g + p + sizeof tone, f + p + 3, n - p - 3);
            *nn = n + sizeof tone - 3; return g;
        } else return NULL;
    }
    return NULL;
}

int tape_load_mem(Tape *t, const uint8_t *f, size_t sz, char *err, size_t errsz)
{
    memset(t, 0, sizeof *t);
    static int in_repair;
    if (!in_repair && sz >= 10 && !memcmp(f, "ZXTape!\x1a", 8)) {
        uint8_t *c = malloc(sz); if (!c) { snprintf(err, errsz, "out of memory"); return -1; }
        memcpy(c, f, sz);
        if (repair_known_damage(c, sz)) printf("note: this tape image has known damage (a lost bit), which is repaired\n");
        { size_t n2; uint8_t *g = restore_tone(c, sz, &n2); if (g) { tape_tone_lost = 1; free(g); } }
        in_repair = 1; int r = tape_load_mem(t, c, sz, err, errsz); in_repair = 0;
        free(c); return r;
    }
    if (tape_min_gap_ms && sz >= 10 && !memcmp(f, "ZXTape!\x1a", 8)) {
        uint8_t *c = malloc(sz); if (!c) { snprintf(err, errsz, "out of memory"); return -1; }
        memcpy(c, f, sz); int keep = tape_min_gap_ms;
        size_t n2 = sz; uint8_t *g = restore_tone(c, sz, &n2); if (g) { free(c); c = g; sz = n2; }
        stretch_gaps(c, sz); tape_min_gap_ms = 0;
        int r = tape_load_mem(t, c, sz, err, errsz);
        tape_min_gap_ms = keep; free(c); return r;
    }
    if (tape_di_markers && sz >= 10 && !memcmp(f, "ZXTape!\x1a", 8)) {
        uint8_t *c = malloc(sz); if (!c) { snprintf(err, errsz, "out of memory"); return -1; }
        memcpy(c, f, sz); tape_di_markers = 0;
        tape_di_fixed = repair_di_markers(c, sz);
        int r = tape_load_mem(t, c, sz, err, errsz);
        tape_di_markers = 1; free(c); return r;
    }
    Build b = { t, 0, 0, "", 0 };
    int rc;
    if (sz >= 10 && !memcmp(f, "ZXTape!\x1a", 8)) rc = load_tzx(&b, f, sz);
    else rc = load_tap(&b, f, sz);
    if (rc) { snprintf(err, errsz, "%s", b.err[0] ? b.err : "out of memory"); tape_free(t); return -1; }
    if (!t->nblk) { snprintf(err, errsz, "no tape blocks found"); tape_free(t); return -1; }
    if (tape_pilot_parity && want_parity < 0) {
        int n[2] = { 0, 0 };
        for (size_t i = 0; i < t->nblk; i++)
            if (t->blk[i].id == 0x11 && t->blk[i].pcount && !near(t->blk[i].pilot, PILOT)) n[t->blk[i].pcount & 1]++;
        if (n[0] && n[1]) {      /* mixed: build the tape again with the majority parity everywhere */
            tape_free(t);
            want_parity = n[1] > n[0];
            rc = tape_load_mem(t, f, sz, err, errsz);
            want_parity = -1;
            return rc;
        }
    }
    /* A real cassette always has a transition after the last pulse, but a TZX whose last block has no pause
       ends on the pulse itself.  Loaders that wait for the edge closing the final bit (Speedlock does)
       would time out and report a load error, so give the tape one. */
    if (b.pad_zero) { TBlock *k = &t->blk[t->nblk - 1]; pad_pulses(&b, b.pad_zero); k->pstart = t->nseg; }
    if (b.last_pulse) { pause_ms(&b, 5); end_block(&b, &t->blk[t->nblk - 1]); }
    return 0;
}

int tape_tone_lost;         /* (see tape.h) */
const char *tape_side2;     /* --side2 (see tape.h) */

int tape_load(Tape *t, const char *path, char *err, size_t errsz)
{
    memset(t, 0, sizeof *t);
    FILE *fp = fopen(path, "rb");
    if (!fp) { snprintf(err, errsz, "cannot open %s", path); return -1; }
    fseek(fp, 0, SEEK_END); long sz = ftell(fp); fseek(fp, 0, SEEK_SET);
    uint8_t *f = malloc(sz > 0 ? (size_t)sz : 1);
    if (!f || fread(f, 1, (size_t)sz, fp) != (size_t)sz) { fclose(fp); free(f); snprintf(err, errsz, "read error"); return -1; }
    fclose(fp);
    if (tape_side2 && (fp = fopen(tape_side2, "rb"))) {       /* the other side's blocks follow this one's */
        uint8_t h[10]; size_t n = fread(h, 1, 10, fp), got = 0;
        int tzx = sz >= 10 && !memcmp(f, "ZXTape!\x1a", 8), tzx2 = n == 10 && !memcmp(h, "ZXTape!\x1a", 8);
        fseek(fp, 0, SEEK_END); long s2 = ftell(fp); long skip = tzx2 ? 10 : 0; fseek(fp, skip, SEEK_SET);
        uint8_t *g = tzx == tzx2 && s2 > skip ? realloc(f, (size_t)(sz + s2 - skip)) : NULL;
        if (g) { f = g; got = fread(f + sz, 1, (size_t)(s2 - skip), fp); sz += (long)got; }
        fclose(fp);
        if (!got) { free(f); snprintf(err, errsz, "cannot add %s (not the same kind of tape file)", tape_side2); return -1; }
    }
    int rc = tape_load_mem(t, f, (size_t)sz, err, errsz);
    free(f);
    return rc;
}


/* remove `drop` segments at index `at`, keeping every block's indices consistent */
static void drop_segs(Tape *t, size_t blk, size_t at, size_t drop)
{
    memmove(&t->seg[at], &t->seg[at + drop], (t->nseg - at - drop) * sizeof(Seg));
    t->nseg -= drop;
    t->blk[blk].nseg -= drop;
    for (size_t i = 0; i < t->nblk; i++) {
        if (i == blk) { if (t->blk[i].pstart > at) t->blk[i].pstart -= drop; continue; }
        if (t->blk[i].first > at) t->blk[i].first -= drop;
        if (t->blk[i].dstart > at) t->blk[i].dstart -= drop;
        if (t->blk[i].pstart > at) t->blk[i].pstart -= drop;
    }
}

static int insert_segs(Tape *t, size_t blk, size_t at, size_t n)
{
    if (t->nseg + n > t->cap) {
        size_t nc = (t->nseg + n) * 2;
        Seg *p = realloc(t->seg, nc * sizeof(Seg));
        if (!p) return -1;
        t->seg = p; t->cap = nc;
    }
    memmove(&t->seg[at + n], &t->seg[at], (t->nseg - at) * sizeof(Seg));
    for (size_t k = 0; k < n; k++) t->seg[at + k] = t->seg[at - n + k];       /* keep the pulse polarity alternating */
    t->nseg += n;
    t->blk[blk].nseg += n;
    for (size_t i = 0; i < t->nblk; i++) {
        if (i == blk) { if (t->blk[i].pstart >= at) t->blk[i].pstart += n; continue; }
        if (t->blk[i].first >= at) t->blk[i].first += n;
        if (t->blk[i].dstart >= at) t->blk[i].dstart += n;
        if (t->blk[i].pstart >= at) t->blk[i].pstart += n;
    }
    return 0;
}

#define MAXRUN 4096
int tape_align_lead_ins(Tape *t, const uint8_t *mem, size_t tidx)
{
    /* lead-ins: runs of (pure tone 0x12, pulse pair 0x13) blocks */
    static size_t run_blk[64][2];          /* [run] = first tone block, number of groups */
    size_t nrun = 0;
    for (size_t i = 0; i + 1 < t->nblk && nrun < 64; ) {
        if (t->blk[i].id == 0x12 && t->blk[i + 1].id == 0x13) {
            size_t j = i;
            while (j + 1 < t->nblk && t->blk[j].id == 0x12 && t->blk[j + 1].id == 0x13) j += 2;
            run_blk[nrun][0] = i; run_blk[nrun][1] = (j - i) / 2; nrun++;
            i = j;
        } else i++;
    }
    if (nrun < 2) return 0;
    for (size_t r = 0; r < nrun; r++) if (run_blk[r][1] < 8) return 0;
    if (t->blk[run_blk[0][0]].first <= tidx) return 0;          /* the first lead-in has already started */
    /* find the loader's own table of 256-count presets (four bytes) matching one whole lead-in cycle exactly */
    int found = 0; uint8_t tab[4] = {0};
    for (size_t r = 0; r < nrun && !found; r++) {
        unsigned c[4];
        for (int k = 0; k < 4; k++) c[k] = (unsigned)t->blk[run_blk[r][0] + 2 * k].nseg;
        for (int k = 0; k < 4; k++) if (c[k] < 150 || c[k] > 255) goto next_run;
        for (unsigned a = 0x5B00; a + 4 <= 0x10000 && !found; a++) {
            int ok = 1;
            for (int k = 0; k < 4; k++) if ((unsigned)(256 - mem[a + k]) != c[k]) { ok = 0; break; }
            if (ok) { for (int k = 0; k < 4; k++) tab[k] = (uint8_t)(256 - c[k]); found = 1; }
        }
    next_run: ;
    }
    if (!found) return -1;
    int changed = 0;
    for (size_t r = 0; r < nrun; r++) {
        if (t->blk[run_blk[r][0]].first <= tidx) continue;
        /* a lead-in can begin inside the cycle (Leader Board (Erbe): 222, 230, then 238, 226, 222, 230 ...): the phase with
           most exact groups is the right one */
        unsigned ph = 0; int best = -1;
        for (unsigned p = 0; p < 4; p++) {
            int n = 0;
            for (size_t g = 0; g < run_blk[r][1]; g++) n += (int)t->blk[run_blk[r][0] + 2 * g].nseg == 256 - tab[(g + p) & 3];
            if (n > best) { best = n; ph = p; }
        }
        for (size_t g = 0; g < run_blk[r][1]; g++) {
            size_t bi = run_blk[r][0] + 2 * g;
            int want = 256 - tab[(g + ph) & 3], have = (int)t->blk[bi].nseg, d = want - have;
            if (d == 0 || (d & 1) || d > 6 || d < -6) continue;
            size_t at = t->blk[bi].first + t->blk[bi].nseg;
            if (d < 0) drop_segs(t, bi, at + d, (size_t)(-d));
            else if (insert_segs(t, bi, at, (size_t)d) < 0) return changed;
            changed++;
        }
    }
    return changed;
}

int tape_repair_speedlock_markers(Tape *t)
{
    int fixed = 0, seq = 0;
    for (size_t i = 0; i < t->nblk; i++) if (t->blk[i].id == 0x12 && i + 1 < t->nblk && t->blk[i + 1].id == 0x13) seq++;
    if (seq < 2) return 0;                      /* only tapes with the Speedlock pulse-pair lead-in */
    for (size_t i = 0; i < t->nblk; i++) {
        TBlock *b = &t->blk[i];
        if (b->id != 0x14 || b->len != 1 || !b->data || (b->used_bits != 5 && b->used_bits != 6)) continue;
        if ((b->data[0] >> 3) == 0x1D) continue;                         /* top five bits already 11101 */
        /* a 6-bit marker whose LAST five bits are 11101 carries one spurious leading 1 bit (e.g. F4 = 1 11101):
           drop that bit so the marker is 11101 and the data after it stays aligned */
        if (b->used_bits == 6 && ((b->data[0] >> 2) & 0x1F) == 0x1D && b->nseg >= 12) {
            drop_segs(t, i, b->dstart, 2);
            b->data[0] = 0xE8; b->used_bits = 5; fixed++;
        }
    }
    return fixed;
}

/* A short Speedlock stage block (the loader's own parameter block) can carry a tail of bits the loader never reads
   (6 bytes + 2 bits).  The next thing the loader does is count EAR edges over a long silent pause and insist that the
   edge count of the first and last parts of that window agree to within ~50; leftover data edges at the start of
   the window break that and the loader wipes memory.  Make the unread tail edge-free (timing is kept). */
int tape_trim_stage_tails(Tape *t)
{
    int n = 0;
    for (size_t i = 1; i < t->nblk; i++) {
        TBlock *b = &t->blk[i];
        if (b->id != 0x14 || t->blk[i - 1].id != 0x13 || b->len < 24 || b->len > 40 || b->used_bits >= 8 || b->pause_ms < 1000) continue;
        size_t keep = b->dstart + (b->len - 6) * 16 + 4;
        if (keep >= b->pstart || b->pstart - keep < 8) continue;
        uint8_t lv = t->seg[keep - 1].level;
        for (size_t k = keep; k < b->pstart; k++) t->seg[k].level = lv;
        n++;
    }
    return n;
}

size_t tape_drop_backup_copy(Tape *t)
{
    size_t idx[4096], nd = 0;                       /* indexes of the data blocks */
    for (size_t i = 0; i < t->nblk && nd < 4096; i++) if (t->blk[i].data && t->blk[i].len) idx[nd++] = i;
    if (nd < 4) return 0;
    for (size_t k = 2; k < nd; k++)                 /* data block k starts a second copy ... */
        for (size_t s0 = 0; s0 + 2 < k; s0++) {     /* ... of the program that starts at data block s0 */
            size_t m = 0, bytes = 0, before = 0;
            for (size_t j = s0; j < k; j++) before += t->blk[idx[j]].len;
            while (k + m < nd && s0 + m < k) {
                const TBlock *a = &t->blk[idx[s0 + m]], *b = &t->blk[idx[k + m]];
                if (a->len != b->len || memcmp(a->data, b->data, a->len)) break;
                bytes += a->len; m++;
            }
            /* from the first block: at least 3 blocks and half the data; from a later block (a loading screen or an
               extra part in front, Evil Crown (Premium)): the copy must also run to the end of the tape */
            if (m >= 3 && bytes * 2 >= before && (s0 == 0 || k + m == nd)) {
                size_t cut = idx[k];                /* the stop/pause blocks in front of the copy stay */
                t->nblk = cut;
                t->nseg = t->blk[cut].first;
                return cut;
            }
        }
    return 0;
}

static int part_start(const Tape *t, size_t i, int *seen_turbo)
{
    const TBlock *b = &t->blk[i];
    if (!b->data || !b->len) return 0;
    int hdr = b->len == 19 && b->data[0] == 0x00 && b->data[1] == 0x00;
    int r = hdr && *seen_turbo;
    if (hdr) *seen_turbo = 0;
    else if (!b->standard && b->len > 2) *seen_turbo = 1;
    return r;
}

int tape_count_parts(const Tape *t)
{
    int n = 1, st = 0;
    for (size_t i = 0; i < t->nblk; i++) if (part_start(t, i, &st)) n++;
    return n;
}

int tape_keep_part(Tape *t, int n)
{
    if (n <= 1) return 0;
    int k = 1, st = 0; size_t at = 0;
    for (size_t i = 0; i < t->nblk; i++) if (part_start(t, i, &st) && ++k == n) { at = i; break; }
    if (k != n) return -1;
    size_t off = t->blk[at].first;
    for (size_t i = 0; i < at; i++) free(t->blk[i].data);
    memmove(t->seg, t->seg + off, (t->nseg - off) * sizeof *t->seg);
    t->nseg -= off;
    memmove(t->blk, t->blk + at, (t->nblk - at) * sizeof *t->blk);
    t->nblk -= at;
    for (size_t i = 0; i < t->nblk; i++) {
        TBlock *b = &t->blk[i];
        b->first -= off; b->dstart = b->dstart >= off ? b->dstart - off : 0; b->pstart = b->pstart >= off ? b->pstart - off : 0;
    }
    return 0;
}
