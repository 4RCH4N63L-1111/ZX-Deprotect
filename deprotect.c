/*
 * zxdeprotect - run a ZX Spectrum tape through an emulated 48K Spectrum, let its own
 * loader (standard, Speedlock, Alcatraz, Bleepload, any custom edge-timed loader) load and
 * decrypt the game, find where the game starts, and write an unprotected TAP.
 *
 * usage: zxdeprotect -r 48.rom [-o out.tap] [-n NAME] [-v] [--raw] input.{tap,tzx} [more tapes...]
 */
#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "machine.h"
#include "tapwrite.h"
#include "ident.h"
#include <unistd.h>
#include <sys/wait.h>
#include <sys/prctl.h>
#include <signal.h>

static Machine M;      /* large; keep static */
static Tape T;

typedef struct {
    int valid;
    uint64_t t;
    Z80 cpu;
    uint8_t *mem;
    uint8_t *bk;                  /* the RAM banks that are not paged in (128K): 8 x 16K, indexed by bank number */
    uint8_t pg_reg, pg_cur;       /* 128K paging register and the bank at C000 */
    unsigned pg_seen, pg_writes;
    size_t tidx;                  /* tape position (segment) when it was taken */
    unsigned long long trapped;   /* ROM-loader blocks fast-loaded by then */
} Cand;

static int verbose;

/* Retries: run this program again on the same tape with one option added, into temporary files.
   --invert-ear: a loader that times a low+high pulse pair (Gremlin's Basil the Great Mouse Detective) pairs the
   pulses wrongly when the recording is the other way up from what it expects, and never loads.
   --pad-tail: a tape image cut short at the end of a long block (Blood Brothers (Erbe), The Final Matrix (Erbe)).
   --pilot-parity: custom-speed pilot tones of mixed odd/even length (Basil (Erbe - Serie Leyenda)); this child may
   still try --invert-ear itself.
   run_retry returns 0 when the child found a clean start and verified (its output then replaces ours), else -1; a
   verified fallback result is kept aside (pending) and used only if this run then fails (the first one kept wins). */
typedef struct { char tap[340], sna[340], log[340], out[340], osna[340]; int pending; const char *how; } Retry;
#define NRETRY 12
static Retry RT[NRETRY];     /* 0: --invert-ear, 1: --pad-tail, 2: --pilot-parity, 3: --slow-tape, 4: --long-gaps, 5-7: --int-phase1..3, 8: --menu-keys, 9: --basic-keys, 10: --side2, 11: --tape-rom */

static void print_retry_log(const Retry *r)
{
    FILE *f = fopen(r->log, "r"); char line[512];
    if (!f) return;
    while (fgets(line, sizeof line, f)) {
        if (!strncmp(line, "Loader:", 7) || !strncmp(line, "  - ", 4) || !strncmp(line, "  layout:", 9) || !strncmp(line, "Tape:", 5)) continue;
        char *p;     /* name the final files, not the temporary ones */
        if ((p = strstr(line, r->tap))) { fwrite(line, 1, (size_t)(p - line), stdout); fputs(r->out, stdout); fputs(p + strlen(r->tap), stdout); }
        else if ((p = strstr(line, r->sna))) { fwrite(line, 1, (size_t)(p - line), stdout); fputs(r->osna, stdout); fputs(p + strlen(r->sna), stdout); }
        else fputs(line, stdout);
    }
    fclose(f);
}
static void drop_retry(Retry *r) { if (r->pending) { remove(r->tap); remove(r->sna); remove(r->log); r->pending = 0; } }

/* this run failed: use a retry's verified fallback result instead */
static int use_retry_fallback(void)
{
    for (int i = 0; i < NRETRY; i++) {
        Retry *r = &RT[i];
        if (!r->pending) continue;
        r->pending = 0;
        if (rename(r->tap, r->out)) continue;
        rename(r->sna, r->osna);
        printf("using the run with %s instead (it loaded the game):\n", r->how);
        print_retry_log(r); remove(r->log);
        for (int j = 0; j < NRETRY; j++) drop_retry(&RT[j]);
        return 1;
    }
    return 0;
}

/* need: tape bytes the child must have read before its start point (0: any) */
static int run_retry(int which, int argc, char **argv, const char *out, size_t need)
{
    static const char *opt[NRETRY] = { "--invert-ear", "--pad-tail", "--pilot-parity", "--slow-tape", "--long-gaps", "--int-phase1", "--int-phase2", "--int-phase3", "--menu-keys", "--basic-keys", "--side2", "--tape-rom" },
                      *sfx[NRETRY] = { "inv", "pad", "par", "slow", "gap", "ph1", "ph2", "ph3", "menu", "bas", "s2", "trom" };
    static const char *how[NRETRY] = { "the tape signal inverted", "the long blocks padded", "the pilot tones evened up", "the tape played 1% slower", "the gaps before turbo blocks lengthened",
                                       "the interrupt 1/4 frame later", "the interrupt 1/2 frame later", "the interrupt 3/4 frame later", "key 0 pressed at a menu, then ENTER after the load", "the tape stopped while BASIC waits for a key", "the blocks of side 2 added", "the copy of the ROM the tape loads over the ROM kept" };
    static const char *why[NRETRY] = { "a loader that times pulse pairs", "a tape image cut short at the end of a block",
                                       "pilot tones of mixed odd and even length, read out of phase by a pulse-pair loader",
                                       "a loader that times a pulse after a fixed delay can hit the same bad phase of an exactly even tape every time",
                                       "a loader that decrypts between blocks for longer than the recorded gap misses the next pilot",
                                       "an interrupt inside a decrypter keyed on the R register spoils it; when it comes depends on when the tape block ended",
                                       "the same, at another point of the frame", "the same, at another point of the frame",
                                       "a loader can show a menu (0 START GAME) before it loads the game",
                                       "PAUSE 0 after a message such as STOP THE TAPE AND PRESS A KEY",
                                       "side 1 alone does not start, and the end of the game may be on the other side",
                                       "the loader loads a copy of the ROM over the ROM and checks the sum of what it reads back: another model's ROM fails it" };
    Retry *r = &RT[which];
    int rc = -1, other = 0;
    for (int j = 0; j < NRETRY; j++) other |= RT[j].pending;
    r->how = how[which];
    snprintf(r->out, sizeof r->out, "%s", out);
    snprintf(r->tap, 340, "%s.%s.tap", out, sfx[which]); snprintf(r->log, 340, "%s.%s.log", out, sfx[which]);
    snprintf(r->sna, 340, "%s.%s.sna", out, sfx[which]);
    snprintf(r->osna, 340, "%s", out); { char *d = strrchr(r->osna, '.'); if (d) *d = 0; size_t l = strlen(r->osna); snprintf(r->osna + l, 340 - l, ".sna"); }
    char **av = calloc((size_t)argc + 6, sizeof *av); if (!av) return -1;
    int n = 0; av[n++] = argv[0]; av[n++] = (char *)opt[which];
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "-o") && i + 1 < argc) { i++; continue; }
        av[n++] = argv[i];
    }
    av[n++] = "-o"; av[n++] = r->tap; av[n] = NULL;
    printf("%s: trying again with %s (%s)\n", need ? "most of the tape is unread at the start point" : "no clean start found", how[which], why[which]);
    fflush(stdout); fflush(stderr);
    pid_t pid = fork();
    if (pid == 0) {
        FILE *lf = freopen(r->log, "w", stdout); (void)lf; dup2(fileno(stdout), 2); setenv("ZXD_RETRY_CHILD", "1", 1);
        execv("/proc/self/exe", av); execv(argv[0], av); _exit(127);
    }
    free(av);
    int st = 0;
    if (pid > 0 && waitpid(pid, &st, 0) == pid && WIFEXITED(st) && WEXITSTATUS(st) == 0) {
        FILE *f = fopen(r->log, "r"); char line[512]; int ok = 0, fbk = 0; unsigned long got = 0;
        if (f) { while (fgets(line, sizeof line, f)) { if (!strncmp(line, "Verify: OK", 10)) ok = 1; sscanf(line, "Tape data read before the start: %lu", &got); if (strstr(line, "no clean game-start")) fbk = 1; } fclose(f); }
        if (got < need) ok = 0;
        if (ok && !fbk && !rename(r->tap, out)) {
            rename(r->sna, r->osna);
            printf("with %s the game loads:\n", how[which]);
            print_retry_log(r);
            for (int j = 0; j < NRETRY; j++) drop_retry(&RT[j]);
            rc = 0;
        } else if (ok && fbk && !other) {
            r->pending = 1;
            printf("with %s the game loads only to a fallback snapshot; kept in case the normal run fails\n", how[which]);
            return -1;
        }
    }
    if (rc) { remove(r->tap); remove(r->sna); printf("%s did not help; going on with the normal result\n", how[which]); }
    remove(r->log);
    return rc;
}
/* Poliload part 2 (Astro Marine Corps): its loader says "stop the tape and press a key", asks for the password
   that part 1 gave ("INTRODUCE LA CLAVE"), then "start the tape and press a key".  The converter does what the player
   does: a stop is put before the first Poliload block, and at it these keys are typed one by one before Play. */
static char pw_script[48]; static size_t pw_seg = (size_t)-1;
/* Poliload's mini-game ends with "PARA LA CINTA" (stop the tape) and waits for a key (Rescate Atlantida); Busy soft's
   loader can show "Stlacte klavesu." (press a key) over the title picture before it moves the game down and starts it
   (Komando 2; key C there sets a flag in R, so not C).  Key 1 is pressed 2 s after the tape ends */
static int poli_endkey;
static int g_pg = -1;       /* 128K: value the loader writes to port 7FFD before it starts the game (-1 = not a 128K game) */
/* 128K game with data in bank 7: the game's byte at E600 there.  On a +3, 128 BASIC's interrupt routine (ROM 1, 0074) pages in
   bank 7 and counts E600 down as the disk motor timer whenever it is not 0, so between the LOADs the game's byte is changed
   (Gary Lineker's Superskills 80 -> 7F, Cabal 128k).  The code that starts the game writes it back (-1: not needed). */
static int g_e600 = -1;
/* A 128K game that runs with ROM 0 paged (7FFD bit 4 clear; The Vindicator 128k (Erbe): 7FFD=00, the JR at FFFF takes its offset
   from 0000).  On a +3 that bit is only the low bit of the ROM number: 128 BASIC calls USR with 1FFD bit 2 set, so 7FFD=00
   pages in ROM 2 (+3DOS, 00 at 0000) and the game crashes.  The code that starts it writes 1FFD with bit 2 clear first, so
   ROM 0 is paged as on a 128.  A 128/+2 takes a write to 1FFD as one to 7FFD, so it is done only when the value is the
   game's own 7FFD value (bank 0 or 2, normal screen, ROM 0: bits 0, 2, 3 and 4 clear), and 7FFD is written right after. */
static int g_1ffd = 0;
static int g_e600_basic = 0;   /* the relocator found no low memory for the E600 fix: the BASIC line does it */
/* bytes the TAP changes only on a +3 (the BASIC's machine code tests the +3's 48 BASIC ROM: 15 at 0014, FF in the 48K and +2 ROMs) */
static struct { uint16_t addr; uint8_t val, used; } g_p3fix[32];
static int g_np3fix;
static void emit_1ffd(uint8_t *b, size_t *n)
{
    if (!g_1ffd) return;
    b[(*n)++] = 0x01; b[(*n)++] = 0xFD; b[(*n)++] = 0x1F; b[(*n)++] = 0x3E; b[(*n)++] = (uint8_t)g_pg; b[(*n)++] = 0xED; b[(*n)++] = 0x79;
}
/* LD BC,7FFD; LD A,bank 7; OUT (C),A; LD A,byte; LD (E600),A  (the code that follows pages in the game's bank).  Only in code
   below C000: code in the bank at C000 (a relocator or dead-stack loader there, Platoon: FF50) would page itself out. */
static void emit_e600(uint8_t *b, size_t *n)
{
    if (g_e600 < 0) return;
    b[(*n)++] = 0x01; b[(*n)++] = 0xFD; b[(*n)++] = 0x7F; b[(*n)++] = 0x3E; b[(*n)++] = (uint8_t)((g_pg & 0x18) | 7);
    b[(*n)++] = 0xED; b[(*n)++] = 0x79; b[(*n)++] = 0x3E; b[(*n)++] = (uint8_t)g_e600; b[(*n)++] = 0x32; b[(*n)++] = 0x00; b[(*n)++] = 0xE6;
}

/* ---- run check: let the reloaded game run on, on the 48K ROM and again in 128 mode (--xr) ----
   Reaching the start address with the right code does not prove that the game works in 128 mode, so the game plays for
   RUN_SECS with the same key presses on both machines, and each run is compared with the captured original running on
   from the same point: a crash (reset, return to BASIC, HALT with the interrupts off) that the original does not have,
   or much less of the game's code executed. */
#define RUN_SECS 20
typedef struct { int done, crash, tape; double at; unsigned pc, ran; } RunRes;

/* Bytes the original game reads (or executes) before it writes them, in the reference run: what a TAP must bring along. */
static uint8_t live[65536], wrote[65536];
static uint8_t (*live_rd0)(void *, uint16_t);
static void (*live_wr0)(void *, uint16_t, uint8_t);
static uint8_t live_rd(void *c, uint16_t a) { if (!wrote[a]) live[a] = 1; return live_rd0(c, a); }
static void live_wr(void *c, uint16_t a, uint8_t v) { wrote[a] = 1; live_wr0(c, a, v); }
static int live_in(unsigned lo, unsigned hi) { for (unsigned a = lo; a <= hi && a < 0x10000; a++) if (live[a]) return 1; return 0; }

static unsigned run_shift;      /* the key presses come this many T-states earlier */
static void run_on(Machine *m, RunRes *r)
{
    static const char keys[] = " \n10S5Q2";
    static uint8_t seen[65536];
    Z80 *z = &m->cpu;
    uint64_t t0 = z->t - run_shift, end = t0 + RUN_SECS * 3500000ull;
    unsigned rst8 = m->rst8_n, slot = 0; int down = 0;
    memset(seen, 0, sizeof seen); memset(r, 0, sizeof *r); r->done = 1;
    machine_press_key(m, 0); m->tape_on = 0;      /* the same for all three runs: no tape in the recorder */
    while (z->t < end) {
        uint64_t e = z->t - t0;                      /* a key every 2 s, held for 0.2 s */
        unsigned s = (unsigned)(e / 7000000u);
        int on = s > 0 && e % 7000000u < 700000u;
        if (on != down || s != slot) { machine_press_key(m, on ? keys[(s - 1) % (sizeof keys - 1)] : 0); down = on; slot = s; }
        if (z->pc >= 0x4000 && !seen[z->pc]) { seen[z->pc] = 1; r->ran++; }
        unsigned pc = z->pc;
        machine_step(m);
        if (m->rst8_n != rst8 && pc == 0x0552) { r->tape = 1; break; }      /* BREAK in the ROM tape loader: the game was waiting for more tape */
        r->crash = z->pc == 0 ? 1 : m->rst8_n != rst8 ? 2 : z->halted && !z->iff1 ? 3 : 0;
        if (r->crash && getenv("ZXD_DBG")) {
            printf("  run stops: I=%02X IM%d IFF=%d SP=%04X AF=%02X%02X BC=%02X%02X DE=%02X%02X HL=%02X%02X 7FFD=%02X ROM%d; last PCs:", z->i, z->im, z->iff1, z->sp, z->a, z->f,
                   z->b, z->c, z->d, z->e, z->h, z->l, m->pg_reg, m->rom_sel);
            for (int k = 40; k < 64; k++) printf(" %04X", m->ring[(m->ringi + k) & 63]);
            printf("\n");
        }
        if (r->crash) { r->at = (double)(z->t - t0) / 3.5e6; r->pc = pc; break; }
    }
    machine_press_key(m, 0);
}

/* 16K part n of a +3 ROM set given as PREFIX (PREFIXn.rom, or one 64K file); n < 0: the file itself is a 16K ROM */
static int rom_part(const char *prefix, int n, uint8_t *out)
{
    char path[512]; FILE *fp; long off = 0;
    if (n < 0 || (fp = fopen(prefix, "rb"))) { if (n < 0) fp = fopen(prefix, "rb"); else off = (long)n * 16384; snprintf(path, sizeof path, "%s", prefix); }
    else { snprintf(path, sizeof path, "%s%d.rom", prefix, n); fp = fopen(path, "rb"); }
    if (!fp) return -1;
    int ok = fseek(fp, off, SEEK_SET) == 0 && fread(out, 1, 16384, fp) == 16384;
    fclose(fp);
    return ok ? 0 : -1;
}

static int ref_joyff;   /* ref_run: the joystick ports read FF */
static void ref_run(const Cand *c0, int k128, const char *r1, const char *r0, const char *p3, unsigned shift, RunRes *res)
{
    static Machine R; char err[256];
    if (machine_init(&R, r1, err, sizeof err) || (r0 && machine_use_rom0(&R, r0, err, sizeof err))
        || (p3 && machine_use_plus3(&R, p3, err, sizeof err))) return;
    R.joy_ff = ref_joyff;
    Z80 c = c0->cpu;
    c.ctx = R.cpu.ctx; c.rd = R.cpu.rd; c.wr = R.cpu.wr; c.in = R.cpu.in; c.out = R.cpu.out;
    if (!shift) { live_rd0 = c.rd; live_wr0 = c.wr; c.rd = live_rd; c.wr = live_wr; }
    R.cpu = c; R.frame_start = c.t;
    if (r0) { R.rom_sel = k128 ? c0->pg_reg >> 4 & 1 : 1; memcpy(R.mem, R.rom_sel ? R.rom : R.rom0, 16384); }
    if (p3) { R.p3_reg = 4; R.pg_reg = k128 ? c0->pg_reg : 0x30; machine_repage_rom(&R); }   /* the original on a +3: 1FFD as 48 BASIC leaves it */
    memcpy(R.mem + 0x4000, c0->mem + 0x4000, 0xC000);
    if (!k128) R.pg_lock = 1;
    else {
        memcpy(R.banks, c0->bk, sizeof R.banks); R.pg_cur = c0->pg_cur; R.pg_reg = c0->pg_reg;
        R.pg_lock = c0->pg_reg >> 5 & 1; R.pg_mir = c0->pg_cur == 5 || c0->pg_cur == 2;
    }
    run_shift = shift; run_on(&R, res); run_shift = 0;
    machine_free(&R);
}

/* A game whose code decrypts itself with bytes read from the ROM (BC's Quest for Tires, Learning with Leeper: a pointer walks through
   memory incl. 0000-3FFF and adds the words into the code) works only on the 48K ROM; on the +2/+3's ROM it decrypts into garbage
   and ends in the ROM, so even the original fails in 128 mode.  Then the start moves past the decryption: the game runs on (48K ROM)
   to the first state from which the 48K ROM and the --xr ROM run it the same for 20 s.  Only when the two ROMs make the game's own
   RAM code diverge and the --xr run ends in the ROM or resets. */
static void rk_set(Machine *M, const Z80 *z, const uint8_t *mem)
{
    Z80 c = *z; c.ctx = M->cpu.ctx; c.rd = M->cpu.rd; c.wr = M->cpu.wr; c.in = M->cpu.in; c.out = M->cpu.out;
    M->cpu = c; M->frame_start = c.t; M->pg_lock = 1; memcpy(M->mem + 0x4000, mem + 0x4000, 0xC000);
}
static int rk_same(Machine *A, Machine *B, double secs, unsigned *pa, unsigned *pb)
{
    uint64_t t0 = A->cpu.t;
    while (A->cpu.t - t0 < (uint64_t)(secs * 3500000)) {
        if (A->cpu.pc != B->cpu.pc) { *pa = A->cpu.pc; *pb = B->cpu.pc; return 0; }
        machine_step(A); machine_step(B);
    }
    return 1;
}
static int g_romkey;   /* romkey_pass moved the start: the screen the game shows then is saved too */
/* after 20 s from the same state on both ROMs: the --xr run did not reset or stop in the ROM, and RAM 5B00-FFFF differs by only a few
   bytes (a game that takes random numbers from the ROM, as Lode Runner's title stars do, never runs the same PCs on both) */
static int rk_close(Machine *P, Machine *Q, unsigned *ndiff)
{
    uint64_t t0 = P->cpu.t; unsigned rom = 0, tot = 0; int reset = 0;
    while (P->cpu.t - t0 < 20ull * 3500000) {
        machine_step(P); machine_step(Q); if (Q->cpu.pc == 0) reset = 1;
        if (P->cpu.t - t0 > 18ull * 3500000) { tot++; if (Q->cpu.pc < 0x4000) rom++; }
    }
    unsigned n = 0;
    for (unsigned a = 0x5B00; a < 0x10000; a++) n += P->mem[a] != Q->mem[a];
    *ndiff = n;
    return !reset && !(tot && rom * 10 > tot * 9) && n < 64;
}
static unsigned romkey_pass(Cand *c0, const char *rom_path, const char *xrom_path)
{
    static Machine A, B; char err[256]; unsigned pa = 0, pb = 0, start = 0;
    if (!xrom_path || machine_init(&A, rom_path, err, sizeof err)) return 0;
    if (machine_init(&B, xrom_path, err, sizeof err)) { machine_free(&A); return 0; }
    rk_set(&A, &c0->cpu, c0->mem); rk_set(&B, &c0->cpu, c0->mem);
    if (rk_same(&A, &B, 30, &pa, &pb) || pa < 0x4000 || pb < 0x4000) goto done;
    {   /* the --xr run must go wrong: a reset, or nearly always in the ROM at the end */
        uint64_t t1 = B.cpu.t; unsigned rom = 0, tot = 0; int reset = 0;
        while (B.cpu.t - t1 < 20ull * 3500000) {
            machine_step(&B); if (B.cpu.pc == 0) reset = 1;
            if (B.cpu.t - t1 > 18ull * 3500000) { tot++; if (B.cpu.pc < 0x4000) rom++; }
        }
        if (!reset && !(tot && rom * 10 > tot * 9)) goto done;
    }
    rk_set(&A, &c0->cpu, c0->mem);
    for (int sec = 1; sec <= 60 && !start; sec++) {
        uint64_t t0 = A.cpu.t;
        while (A.cpu.t - t0 < 3500000ull) machine_step(&A);
        if (A.cpu.pc < 0x4000) continue;                     /* start in the game's own code */
        static Machine P, Q; static uint8_t snap[0x10000]; Z80 zs = A.cpu;
        memcpy(snap, A.mem, sizeof snap);
        if (machine_init(&P, rom_path, err, sizeof err)) break;
        if (machine_init(&Q, xrom_path, err, sizeof err)) { machine_free(&P); break; }
        rk_set(&P, &zs, snap); rk_set(&Q, &zs, snap);
        unsigned x, y;
        if (rk_same(&P, &Q, 20, &x, &y)) start = zs.pc;
        machine_free(&P); machine_free(&Q);
    }
    if (start) {
        /* the code-book question (Software Projects: "Enter the code from square E3 on page 9 of your code book", four keys of
           1/2/4/6 + ENTER, compared with LD A,E; CP B; JP Z).  After the right answer a second ROM-keyed decryption makes the game
           itself, so on the --xr ROM the game dies after the question.  Answer it: type 1111 + ENTER and make the compare see the
           right code (E = B), then start at the first state after it that both ROMs run alike (rk_close) */
        unsigned cmp = 0;
        for (unsigned a = 0x4000; a + 3 < 0x10000 && !cmp; a++)
            if (A.mem[a] == 0x7B && A.mem[a + 1] == 0xB8 && A.mem[a + 2] == 0xCA) cmp = a;
        if (cmp) {
            static uint8_t keep[0x10000]; Z80 zk = A.cpu; memcpy(keep, A.mem, sizeof keep);
            const char *keys = "1111\n"; int hit = 0;
            {   /* wait until the question is up: the game polls the keys just before the compare */
                uint64_t t0 = A.cpu.t;
                while (A.cpu.t - t0 < 30ull * 3500000 && !(A.cpu.pc >= cmp - 0x60 && A.cpu.pc < cmp)) machine_step(&A);
                t0 = A.cpu.t; while (A.cpu.t - t0 < 3ull * 3500000) machine_step(&A);       /* and the text drawn */
            }
            for (const char *k = keys; *k && !hit; k++)
                for (int ph = 0; ph < 2; ph++) {
                    machine_press_key(&A, ph ? 0 : *k);
                    uint64_t t0 = A.cpu.t;
                    while (A.cpu.t - t0 < 8ull * 69888) {
                        if (A.cpu.pc == cmp) { A.cpu.e = A.cpu.b; hit = 1; }
                        machine_step(&A);
                    }
                }
            machine_press_key(&A, 0);
            unsigned start2 = 0;
            if (hit) for (int sec = 1; sec <= 60 && !start2; sec++) {
                uint64_t t0 = A.cpu.t;
                while (A.cpu.t - t0 < 3500000ull) machine_step(&A);
                if (A.cpu.pc < 0x4000) continue;
                static Machine P, Q; static uint8_t snap[0x10000]; Z80 zs = A.cpu;
                memcpy(snap, A.mem, sizeof snap);
                if (machine_init(&P, rom_path, err, sizeof err)) break;
                if (machine_init(&Q, xrom_path, err, sizeof err)) { machine_free(&P); break; }
                rk_set(&P, &zs, snap); rk_set(&Q, &zs, snap);
                unsigned nd;
                if (rk_close(&P, &Q, &nd)) start2 = zs.pc;
                machine_free(&P); machine_free(&Q);
            }
            if (start2) {
                printf("Code-book question (checked at %04X) answered: the game decrypts itself again with the ROM after it, so it starts after that at %04X\n",
                       cmp, start2);
                start = start2;
            } else {     /* keep the start before the question */
                Z80 c = zk; c.ctx = A.cpu.ctx; c.rd = A.cpu.rd; c.wr = A.cpu.wr; c.in = A.cpu.in; c.out = A.cpu.out;
                A.cpu = c; memcpy(A.mem, keep, sizeof keep);
                printf("warning: a code-book check at %04X was found but answering it led to no start that runs the same on both ROMs\n", cmp);
            }
        }
        Z80 o = c0->cpu; c0->cpu = A.cpu;
        c0->cpu.ctx = o.ctx; c0->cpu.rd = o.rd; c0->cpu.wr = o.wr; c0->cpu.in = o.in; c0->cpu.out = o.out;
        memcpy(c0->mem + 0x4000, A.mem + 0x4000, 0xC000); g_romkey = 1;
        printf("ROM-keyed decryption (the code reads the ROM: %04X/%04X differ on the two ROMs): the game now starts after it at %04X\n",
               pa, pb, start);
    } else printf("warning: the game decrypts itself with bytes of the ROM (%04X/%04X differ) and no later start runs the same on both ROMs\n", pa, pb);
done:
    machine_free(&A); machine_free(&B);
    return start;
}

/* Digital Integration's security code (ATF, Bobsleigh): the title shows "SECURITY CODE = nn" and waits for the code from the card.
   The typing loop (CALL keys; JR NC,loop; PUSH BC; LD BC,1 ...) keeps the digits as BCD in DE; after ENTER they are made a number
   (LD A,E; AND 0F; LD L,A; LD A,E; AND F0; LD B,D; LD DE,10), the right code is worked out into DE, and POP HL; AND A; SBC HL,DE;
   ...; JR Z,right compares them.  The original runs on from the captured start: at the typing loop it goes on as if a code had been
   typed, at the comparison it gets the right code, and the state at "right" is the start (that code then starts the game). */
static unsigned seccode_pass(Cand *c0, const char *rom_path)
{
    static Machine R; char err[256]; unsigned loop = 0, conv = 0, cmp = 0;
    static const uint8_t sc[] = { 0x7B, 0xE6, 0x0F, 0x6F, 0x7B, 0xE6, 0xF0, 0x42, 0x11, 0x0A, 0x00 },
                         sp[] = { 0xE1, 0xA7, 0xED, 0x52, 0x79, 0x1F, 0x4F, 0x33, 0xE1, 0xE5, 0x3B, 0x28, 0x04 };
    int txt = 0;
    for (unsigned a = 0x5B00; a + 13 < 0x10000 && !txt; a++) txt = !memcmp(c0->mem + a, "SECURITY CODE", 13);
    for (unsigned a = 0x5B00; txt && a < 0xFF00; a++) {
        const uint8_t *p = c0->mem + a;
        if (!loop && p[0] == 0xCD && p[3] == 0x30 && p[4] == 0xFB && p[5] == 0xC5 && p[6] == 0x01 && p[7] == 0x01 && p[8] == 0x00) loop = a;
        if (!conv && !memcmp(p, sc, sizeof sc)) conv = a;
        if (!cmp && !memcmp(p, sp, sizeof sp)) cmp = a;
    }
    if (!loop || !conv || !cmp || cmp < conv || cmp - conv > 0x80 || machine_init(&R, rom_path, err, sizeof err)) return 0;
    unsigned right = cmp + 17;
    Z80 c = c0->cpu;
    c.ctx = R.cpu.ctx; c.rd = R.cpu.rd; c.wr = R.cpu.wr; c.in = R.cpu.in; c.out = R.cpu.out;
    R.cpu = c; R.frame_start = c.t; R.pg_lock = 1;
    memcpy(R.mem + 0x4000, c0->mem + 0x4000, 0xC000);
    uint64_t t0 = c.t; unsigned pc = 0; int typed = 0;
    while (R.cpu.t - t0 < 60ull * 3500000) {
        machine_step(&R);
        if (!typed && R.cpu.pc == loop) { typed = 1; R.cpu.d = R.cpu.e = 0; R.cpu.pc = conv; }       /* "typed", ENTER */
        if (typed && R.cpu.pc == cmp + 2) { R.cpu.h = R.cpu.d; R.cpu.l = R.cpu.e; }                  /* the right code */
        if (typed && R.cpu.pc == right) { pc = right; break; }
    }
    if (pc) {
        Z80 o = c0->cpu; c0->cpu = R.cpu;
        c0->cpu.ctx = o.ctx; c0->cpu.rd = o.rd; c0->cpu.wr = o.wr; c0->cpu.in = o.in; c0->cpu.out = o.out;
        memcpy(c0->mem + 0x4000, R.mem + 0x4000, 0xC000);
        printf("Security code (compared at %04X): passed, the game now starts after it at %04X\n", cmp + 1, pc);
    } else printf("warning: the game asks for a security code (compared at %04X) and it could not be passed (PC=%04X)\n", cmp + 1, R.cpu.pc);
    machine_free(&R);
    return pc;
}

/* Lenslok, Digital Integration's version (Tomahawk, TT Racer): LD IX,table; CALL check (in a 4K page of its own, E000-EFFF).  Inside
   the check, the call at check+15 reads the two letters and compares them (LD IY,text; LD BC,2; CPI); a right code returns Z with IY
   pointing at that text.  Printing "OK" then decrypts the game and changes the return address, so the game goes on somewhere else
   (Tomahawk 5DC0, not the JP 8000 after the call).  The loader checksums all of memory first, so nothing may be patched.  The original
   runs on from the captured start (keys pressed to get past its title); its code entry returns as for a right code, and the first
   instruction outside the Lenslok page is the start. */
static unsigned lenslok_di(Cand *c0, const char *rom_path)
{
    static Machine R; char err[256]; unsigned site = 0, rd = 0, iy = 0;
    for (unsigned a = 0x6000; a < 0xFF00 && !site; a++) {
        const uint8_t *p = c0->mem + a;
        if (p[0] == 0xDD && p[1] == 0x21 && p[4] == 0xCD && p[7] == 0x3A && p[10] == 0x1F && p[11] == 0x30 && p[12] < 0x80) {
            unsigned d = a + 13 + p[12], k = p[5] | p[6] << 8;
            if (d < 0xFFF8 && c0->mem[d] == 0xC4 && c0->mem[d + 3] == 0xC3 && k >= 0x5B00 && k < 0xFF00 && c0->mem[k + 0x15] == 0xCD && c0->mem[k + 0x18] == 0xC1) {
                rd = c0->mem[k + 0x16] | c0->mem[k + 0x17] << 8;
                for (unsigned q = rd; rd < 0xFF00 && q < rd + 0x100 && !iy; q++)
                    if (c0->mem[q] == 0xFD && c0->mem[q + 1] == 0x21 && !memcmp(c0->mem + q + 4, "\x01\x02\x00\xED\xA1", 5)) iy = c0->mem[q + 2] | c0->mem[q + 3] << 8;
                if (iy) site = a + 4;
            }
        }
    }
    int txt = 0;
    for (unsigned a = 0x5B00; site && a + 7 < 0x10000 && !txt; a++) txt = !memcmp(c0->mem + a, "LENSLOK", 7);
    if (!txt || machine_init(&R, rom_path, err, sizeof err)) return 0;
    unsigned lo = site & 0xF000, hi = lo + 0x1000;
    Z80 c = c0->cpu;
    c.ctx = R.cpu.ctx; c.rd = R.cpu.rd; c.wr = R.cpu.wr; c.in = R.cpu.in; c.out = R.cpu.out;
    R.cpu = c; R.frame_start = c.t; R.pg_lock = 1;
    memcpy(R.mem + 0x4000, c0->mem + 0x4000, 0xC000);
    uint64_t t0 = c.t; char down = 0; unsigned pc = 0; int passed = 0;
    static const char keys[] = "\n 0";
    while (R.cpu.t - t0 < 60ull * 3500000) {
        if (!passed) {                                  /* ENTER, SPACE, 0 in turn, each held 10 frames out of 50 */
            uint64_t f = (R.cpu.t - t0) / FRAME_T; char k = f % 50 >= 40 ? keys[(f / 50) % 3] : 0;
            if (k != down) { machine_press_key(&R, k); down = k; }
        }
        machine_step(&R);
        if (!passed && R.cpu.pc == rd) {                /* the letters are right: Z, IY as the comparison leaves it, RET */
            passed = 1; machine_press_key(&R, 0);
            R.cpu.f |= 0x40; R.cpu.iyh = iy >> 8; R.cpu.iyl = iy & 0xFF;
            R.cpu.pc = R.mem[R.cpu.sp] | R.mem[(uint16_t)(R.cpu.sp + 1)] << 8; R.cpu.sp += 2;
        }
        if (passed && R.cpu.pc >= 0x5B00 && (R.cpu.pc < lo || R.cpu.pc >= hi)) { pc = R.cpu.pc; break; }
    }
    machine_press_key(&R, 0);
    if (pc) {
        Z80 o = c0->cpu; c0->cpu = R.cpu;
        c0->cpu.ctx = o.ctx; c0->cpu.rd = o.rd; c0->cpu.wr = o.wr; c0->cpu.in = o.in; c0->cpu.out = o.out;
        memcpy(c0->mem + 0x4000, R.mem + 0x4000, 0xC000);
        printf("Lenslok (code entry at %04X): passed, the game now starts after it at %04X\n", rd, pc);
    } else printf("warning: the game asks for a Lenslok code (code entry at %04X) and it could not be passed (PC=%04X)\n", rd, R.cpu.pc);
    machine_free(&R);
    return pc;
}

/* Lenslok (Elite): the game's start is a screen of scrambled letters to be read through a plastic lens, and a wrong code resets
   the machine.  The original runs on from the captured start; when it goes to read the two letters it is told that they are
   right, and the state it returns to its caller with becomes the start.  No code of the game is changed.
   Returns the new start address, 0 when there is no Lenslok or it was not passed. */
static unsigned lenslok_pass(Cand *c0, const char *rom_path)
{
    static Machine R; char err[256]; unsigned cmp = 0, rd = 0;
    static const uint8_t sig[] = { 0x06, 0x02, 0x1A, 0x13, 0xBE, 0x28, 0x05, 0xC6, 0x20, 0xBE, 0x20, 0x05, 0x23, 0x10, 0xF3, 0xA7, 0xC9, 0x37, 0xC9 };
    for (unsigned a = 0x6000; a < 0xFF00 && !cmp; a++) if (!memcmp(c0->mem + a, sig, sizeof sig)) cmp = a;
    for (unsigned a = cmp; cmp && a > cmp - 0x80 && !rd; a--)      /* XOR A; LD (n),A; LD HL,nn; LD (nn),HL: clears the letters typed */
        if (c0->mem[a] == 0xAF && c0->mem[a + 1] == 0x32 && c0->mem[a + 4] == 0x21 && c0->mem[a + 7] == 0x22) rd = a;
    if (!rd || c0->cpu.pc + 0x500u < rd || c0->cpu.pc > cmp + 0x180u || machine_init(&R, rom_path, err, sizeof err)) return 0;
    Z80 c = c0->cpu;
    c.ctx = R.cpu.ctx; c.rd = R.cpu.rd; c.wr = R.cpu.wr; c.in = R.cpu.in; c.out = R.cpu.out;
    R.cpu = c; R.frame_start = c.t; R.pg_lock = 1;
    memcpy(R.mem + 0x4000, c0->mem + 0x4000, 0xC000);
    uint64_t t0 = c.t; int passed = 0, down = 0; unsigned pc = 0;
    while (R.cpu.t - t0 < 30ull * 3500000) {
        if (!passed) {                                             /* ENTER: the letters are the right size */
            int on = ((R.cpu.t - t0) / FRAME_T) % 50 >= 40;
            if (on != down) { machine_press_key(&R, on ? '\n' : 0); down = on; }
        }
        machine_step(&R);
        if (!passed && R.cpu.pc == rd) {
            passed = 1; machine_press_key(&R, 0);
            R.cpu.a = 0; R.cpu.f &= ~1;                            /* carry clear: the code was right */
            R.cpu.pc = R.mem[R.cpu.sp] | R.mem[(uint16_t)(R.cpu.sp + 1)] << 8; R.cpu.sp += 2;
        }
        if (passed && R.cpu.pc >= 0x5B00 && (R.cpu.pc + 0x500u < rd || R.cpu.pc > cmp + 0x180u)) { pc = R.cpu.pc; break; }
    }
    if (pc) {
        Z80 o = c0->cpu; c0->cpu = R.cpu;
        c0->cpu.ctx = o.ctx; c0->cpu.rd = o.rd; c0->cpu.wr = o.wr; c0->cpu.in = o.in; c0->cpu.out = o.out;
        memcpy(c0->mem + 0x4000, R.mem + 0x4000, 0xC000);
        printf("Lenslok (entry of the code at %04X): passed, the game now starts after it at %04X\n", rd, pc);
    } else printf("warning: the game asks for a Lenslok code (%04X) and it could not be passed\n", rd);
    machine_free(&R);
    return pc;
}

static void run_text(const RunRes *r, char *s, size_t n)
{
    static const char *what[] = { "", "reset (jump to 0000)", "BASIC error (RST 8)", "HALT with interrupts off" };
    if (r->crash) snprintf(s, n, "%s at %.2fs from PC=%04X, %u addresses executed", what[r->crash], r->at, r->pc, r->ran);
    else { if (r->tape) snprintf(s, n, "waits for more tape, %u addresses executed", r->ran); else snprintf(s, n, "ran %d s, %u addresses executed", RUN_SECS, r->ran); }
}

static void save_cand(Cand *c, Machine *m)
{
    if (!c->mem) c->mem = malloc(65536);
    if (!c->bk) c->bk = malloc(8 * 16384);
    memcpy(c->mem, m->mem, 65536);
    memcpy(c->bk, m->banks, 8 * 16384);
    c->pg_reg = m->pg_reg; c->pg_cur = m->pg_cur; c->pg_seen = m->pg_seen; c->pg_writes = m->pg_writes;
    c->cpu = m->cpu;
    c->t = m->cpu.t;
    c->tidx = m->tidx; c->trapped = m->trapped_blocks;
    c->valid = 1;
}

static void copy_cand(Cand *d, const Cand *s)
{
    uint8_t *m = d->mem, *b = d->bk;
    *d = *s;
    d->mem = m ? m : malloc(65536); d->bk = b ? b : malloc(8 * 16384);
    memcpy(d->mem, s->mem, 65536); memcpy(d->bk, s->bk, 8 * 16384);
}

/* Tape names may contain control codes (Speedlock tapes use AT, colour and comma codes, and embedded NULs).
   The ROM acts on them when it prints "Program: name", e.g. AT 1,32 raises "Integer out of range", so the
   output headers only get plain printable text. */
static void clean_name(const uint8_t *src, size_t n, char *dst /* 11 bytes */)
{
    char tmp[16]; size_t m = 0;
    for (size_t i = 0; i < n && i < 10; i++) tmp[m++] = (src[i] >= 32 && src[i] < 127) ? (char)src[i] : ' ';
    size_t a = 0, b = m;
    while (a < m && tmp[a] == ' ') a++;
    while (b > a && tmp[b - 1] == ' ') b--;
    if (a == b) { strcpy(dst, "GAME"); return; }
    memcpy(dst, tmp + a, b - a); dst[b - a] = 0;
}

static void describe_tape(Tape *t)
{
    int nstd = 0, ncustom = 0;
    for (size_t i = 0; i < t->nblk; i++) {
        TBlock *k = &t->blk[i];
        if (k->data) { if (k->standard) nstd++; else ncustom++; }
        if (verbose)
            printf("  block %2zu: %-28s %s %6.1fs\n", i, k->desc,
                   k->data ? (k->standard ? "[ROM speed]" : "[custom   ]") : "[tone/other]", k->secs);
    }
    printf("Tape: %zu blocks, %d ROM-speed data blocks, %d custom-speed blocks\n", t->nblk, nstd, ncustom);
    if (ncustom)
        printf("Custom-speed blocks present: protected loader (Speedlock/Alcatraz/Bleepload style);\n"
               "it will be run exactly as the real machine would, in real time.\n");
}

/* ---- analysis of the captured game-start state ---- */
typedef struct { int lo, hi; } Range;

static int find_code_range(Machine *m, const Cand *c, Range *out)
{
    /* cluster differing bytes above 0x5B00, tolerate 256-byte gaps, ignore clusters < 64 bytes */
    int in = 0, lo = 0, last = 0, bestlo = -1, besthi = -1;
    for (int a = 0x5B00; a <= 0x10000; a++) {
        int diff = 0;
        if (a < 0x10000) {
            diff = c->mem[a] != m->boot_mem[a];
            if (diff && a >= m->sv_prog && a < m->sv_stkend && c->mem[a] == m->first_ram_mem[a]) diff = 0;
            if (a >= 0x5C00 && a < 0x5CCB) diff = 0;      /* ROM system variables and channel data */
        }
        if (diff) { if (!in) { in = 1; lo = a; } last = a; }
        else if (in && (a == 0x10000 || a - last > 256)) {
            in = 0;
            int keep = 0;
            for (int b = lo; b <= last; b++) keep += c->mem[b] != m->boot_mem[b];
            if (keep >= 64) {
                if (bestlo < 0 || lo < bestlo) bestlo = lo;
                if (last > besthi) besthi = last;
            }
        }
    }
    if (bestlo < 0) return -1;
    if (bestlo < 0x5E00) { bestlo = 0x5E00; if (besthi < bestlo) return -1; }   /* below 5E00: see relocator */
    out->lo = bestlo; out->hi = besthi;
    return 0;
}


/* Bytes of tape data that have not been fully read yet at tape position tidx. */
static size_t tape_remaining(const Tape *t, size_t tidx)
{
    size_t r = 0;
    for (size_t i = 0; i < t->nblk; i++)
        if (t->blk[i].data && t->blk[i].pstart > tidx) r += t->blk[i].len;
    return r;
}

/* Bytes of block i still to come at tidx, a block under the tape head in proportion (Daley Thompson's Supertest (Erbe) starts
   a few edges before the end of its one 48K block: all of it is read, not nothing) */
static size_t block_left(const Tape *t, size_t i, size_t tidx)
{
    const TBlock *k = &t->blk[i];
    if (!k->data || k->pstart <= tidx) return 0;
    if (k->dstart >= tidx || k->pstart <= k->dstart) return k->len;
    return (size_t)((unsigned long long)k->len * (k->pstart - tidx) / (k->pstart - k->dstart));
}
static size_t bytes_left(const Tape *t, size_t tidx) { size_t r = 0; for (size_t i = 0; i < t->nblk; i++) r += block_left(t, i, tidx); return r; }

typedef struct { int lo, hi; } LR;
static void e8(uint8_t *b, size_t *n, unsigned v) { b[(*n)++] = (uint8_t)v; }
static void e16(uint8_t *b, size_t *n, unsigned op, unsigned v) { b[(*n)++] = (uint8_t)op; b[(*n)++] = v & 0xff; b[(*n)++] = (v >> 8) & 0xff; }
/* LD HL,src ; LD DE,dst ; LD BC,len ; LDIR */
static void emit_copy(uint8_t *b, size_t *n, unsigned src, unsigned dst, unsigned len)
{
    e16(b, n, 0x21, src); e16(b, n, 0x11, dst); e16(b, n, 0x01, len); e8(b, n, 0xED); e8(b, n, 0xB0);
}
/* Restore every CPU register exactly as at game start and jump to the entry point.  addr0 is the address
   at which rb[0] will live. */
static void emit_tail(uint8_t *rb, size_t *n, unsigned addr0, const Z80 *z, unsigned entry, int scratch_after)
{
    unsigned f0 = addr0 + (unsigned)*n;
    size_t sp_op = *n + 1;
    e16(rb, n, 0x31, f0);                       /* scratch stack: just below this code, or (scratch_after) in 2 bytes after it */
    if (g_pg >= 0) emit_1ffd(rb, n);
    if (g_pg >= 0) { e16(rb, n, 0x01, 0x7FFD); e8(rb, n, 0x3E); e8(rb, n, (unsigned)g_pg); e8(rb, n, 0xED); e8(rb, n, 0x79); }   /* LD BC,7FFD; LD A,v; OUT (C),A */
    e8(rb, n, 0xD9);                                                    /* EXX: load the shadow set */
    e16(rb, n, 0x01, (unsigned)(z->b2 << 8 | z->c2)); e16(rb, n, 0x11, (unsigned)(z->d2 << 8 | z->e2));
    e16(rb, n, 0x21, (unsigned)(z->h2 << 8 | z->l2)); e8(rb, n, 0xD9);
    e16(rb, n, 0x21, (unsigned)(z->a2 << 8 | z->f2)); e8(rb, n, 0xE5); e8(rb, n, 0xF1); e8(rb, n, 0x08);   /* AF' */
    e16(rb, n, 0x21, (unsigned)(z->a << 8 | z->f)); e8(rb, n, 0xE5); e8(rb, n, 0xF1);                       /* AF  */
    e16(rb, n, 0x01, (unsigned)(z->b << 8 | z->c)); e16(rb, n, 0x11, (unsigned)(z->d << 8 | z->e));
    e16(rb, n, 0x21, (unsigned)(z->h << 8 | z->l));
    e8(rb, n, 0xDD); e16(rb, n, 0x21, (unsigned)(z->ixh << 8 | z->ixl));
    e8(rb, n, 0xFD); e16(rb, n, 0x21, (unsigned)(z->iyh << 8 | z->iyl));
    e8(rb, n, 0xED); e8(rb, n, z->im == 2 ? 0x5E : z->im == 1 ? 0x56 : 0x46);
    e8(rb, n, 0x3E); e8(rb, n, z->i); e8(rb, n, 0xED); e8(rb, n, 0x47);                                     /* I */
    e16(rb, n, 0x31, z->sp);
    unsigned rc = (z->r & 0x80) | ((z->r - 3) & 0x7f);                   /* three more M1 cycles follow LD R,A */
    e8(rb, n, 0x3E); e8(rb, n, rc); e8(rb, n, 0xED); e8(rb, n, 0x4F);                                       /* R */
    e8(rb, n, 0x3E); e8(rb, n, z->a);
    e8(rb, n, z->iff1 ? 0xFB : 0xF3);
    e16(rb, n, 0xC3, entry);
    if (scratch_after) {        /* the two PUSHes above must not land on the game's last bytes: give them their own 2 bytes */
        e8(rb, n, 0); e8(rb, n, 0);
        unsigned top = addr0 + (unsigned)*n;
        rb[sp_op] = top & 0xff; rb[sp_op + 1] = top >> 8;
    }
}

/* Build the relocator: copy staged low memory into place, clear the staging area, then restore every CPU
   register exactly as it was when the game started and jump to the entry point.  Returns 1 if it fits. */
#define E6LEN 21     /* length of the E600 routine the relocator copies to low memory */
static int build_routine(uint8_t *rb, size_t *rn, unsigned *raddr, unsigned hi, LR la, LR lb,
                         const Z80 *z, unsigned entry)
{
    size_t n = 0;
    unsigned lenA = la.lo >= 0 ? (unsigned)(la.hi - la.lo + 1) : 0;
    unsigned lenB = lb.lo >= 0 ? (unsigned)(lb.hi - lb.lo + 1) : 0;
    unsigned base = hi + 1;
    *raddr = base + lenA + lenB;
    e8(rb, &n, 0xF3);                                                    /* DI */
    size_t src_op = 0; unsigned e6dst = 0;
    g_e600_basic = 0;
    if (g_e600 >= 0 && *raddr < 0xC000) emit_e600(rb, &n);                /* below C000: the fix in line (then the tail pages) */
    else if (g_e600 >= 0) {
        /* in the bank at C000 it would page itself out: copy the fix (E6LEN bytes) to low memory that the copies below then overwrite with
           the game's own bytes (Human Killing Machine 128k: relocator at F7F3, code from 5E00, no BASIC room), and call it there.
           BASIC's paging (BANKM) is still in 5B5C at this point. */
        /* at the start of the BASIC program (5CCB): not 5B00-5BFF, where the 128 ROM keeps the stack it calls USR code with,
           and not just below 5DFF, where BASIC's own stack is */
        LR rg[2] = { la, lb };
        for (int k = 0; k < 2 && !e6dst; k++) {
            if (rg[k].lo < 0) continue;
            unsigned d = rg[k].lo > 0x5CCB ? (unsigned)rg[k].lo : 0x5CCB;
            if (d + E6LEN <= (unsigned)rg[k].hi + 1 && d + E6LEN <= 0x5DC0) e6dst = d;
        }
        if (e6dst) {
            e8(rb, &n, 0x21); src_op = n; e8(rb, &n, 0); e8(rb, &n, 0);              /* LD HL,routine (patched below) */
            e16(rb, &n, 0x11, e6dst); e16(rb, &n, 0x01, E6LEN); e8(rb, &n, 0xED); e8(rb, &n, 0xB0);
            e16(rb, &n, 0xCD, e6dst);                                                  /* CALL it */
        } else g_e600_basic = 1;                                                       /* nowhere: BASIC does it */
    }
    if (lenA) emit_copy(rb, &n, base, (unsigned)la.lo, lenA);
    if (lenB) emit_copy(rb, &n, base + lenA, (unsigned)lb.lo, lenB);
    if (lenA + lenB) {                                                   /* clear the staging area again */
        e16(rb, &n, 0x21, base); e8(rb, &n, 0x36); e8(rb, &n, 0x00);
        if (lenA + lenB > 1) { e16(rb, &n, 0x11, base + 1); e16(rb, &n, 0x01, lenA + lenB - 1); e8(rb, &n, 0xED); e8(rb, &n, 0xB0); }
    }
    emit_tail(rb, &n, *raddr, z, entry, 1);
    if (src_op) {        /* the routine, after the code: DI is on; page bank 7, write the byte, page BASIC's bank back, RET */
        unsigned at = *raddr + (unsigned)n; size_t n0 = n;
        rb[src_op] = at & 0xff; rb[src_op + 1] = (at >> 8) & 0xff;
        static const uint8_t pre[] = { 0x01, 0xFD, 0x7F, 0x3A, 0x5C, 0x5B, 0xF6, 0x07, 0xED, 0x79, 0x3E };
        memcpy(rb + n, pre, sizeof pre); n += sizeof pre;
        e8(rb, &n, (unsigned)g_e600); e8(rb, &n, 0x32); e8(rb, &n, 0x00); e8(rb, &n, 0xE6);
        e8(rb, &n, 0x3A); e8(rb, &n, 0x5C); e8(rb, &n, 0x5B); e8(rb, &n, 0xED); e8(rb, &n, 0x79); e8(rb, &n, 0xC9);
        if (n - n0 != E6LEN) fprintf(stderr, "internal error: E600 routine length\n");
    }
    *rn = n;
    return *raddr + n <= 0x10000;
}

#define DHDR     17     /* buffer for the tape header the loader reads (and discards) */
#define DSCRATCH 24     /* bytes of scratch stack between the header buffer and the code */
#define DSTACKTOP (DHDR + DSCRATCH)
/* Loader for games that fill RAM right up to FFFF: it lives in the dead stack space just below the game's own
   stack pointer.  It reads the next tape block (a normal CODE header + data for 5C00-5DFF) with the ROM tape
   routine -- the BASIC session that is running it is destroyed by that -- then restores all CPU registers and
   starts the game.  Image = header buffer + scratch stack + code; d0 = address of the image.  Returns its length. */
static unsigned g_lowin;   /* 128K: the loader also reads 5B00-5BFF from tape (BASIC must not load into the 128/+3 ROM's paging code there) */
static unsigned g_dxtra = 0;     /* 128K: bytes after 5DFF that the dead-stack loader reads too (BASIC needs the room) */
/* The general form: read a header and then ld_len bytes to ld_addr (ld_len 0: no tape reads), then either restore the
   game's registers and start it, or (jp != 0) jump to the next loader stage at jp. */
static size_t build_loader(uint8_t *rb, unsigned d0, const Z80 *z, unsigned entry, unsigned ld_addr, unsigned ld_len, unsigned jp)
{
    size_t n = DSTACKTOP;
    memset(rb, 0, DSTACKTOP);
    e8(rb, &n, 0xF3);                                                    /* DI */
    e16(rb, &n, 0x31, d0 + DSTACKTOP);                                   /* LD SP,top of scratch stack */
    if (ld_len) {
    e8(rb, &n, 0xDD); e16(rb, &n, 0x21, d0);                             /* LD IX,header buffer */
    e16(rb, &n, 0x11, DHDR);                                             /* LD DE,17 */
    e8(rb, &n, 0xAF);                                                    /* XOR A  (header flag 00) */
    e8(rb, &n, 0x37);                                                    /* SCF = LOAD */
    e16(rb, &n, 0xCD, 0x0556);                                           /* CALL LD-BYTES */
    e8(rb, &n, 0xF3);                                                    /* DI (the ROM enables interrupts) */
    e8(rb, &n, 0x38); e8(rb, &n, 0x01);                                  /* JR C,+1 */
    e8(rb, &n, 0xC7);                                                    /* RST 0: tape error */
    e8(rb, &n, 0xDD); e16(rb, &n, 0x21, ld_addr);                        /* LD IX,ld_addr */
    e16(rb, &n, 0x11, ld_len);                                           /* LD DE,ld_len */
    e8(rb, &n, 0x3E); e8(rb, &n, 0xFF);                                  /* LD A,FF (data block flag) */
    e8(rb, &n, 0x37);                                                    /* SCF */
    e16(rb, &n, 0xCD, 0x0556);                                           /* CALL LD-BYTES */
    e8(rb, &n, 0xF3);                                                    /* DI */
    e8(rb, &n, 0x38); e8(rb, &n, 0x01);                                  /* JR C,+1 */
    e8(rb, &n, 0xC7);                                                    /* RST 0 */
    }
    if (jp) { e16(rb, &n, 0xC3, jp); return n; }                         /* JP next stage */
    size_t m = n - DSTACKTOP;
    emit_tail(rb + DSTACKTOP, &m, d0 + DSTACKTOP, z, entry, 0);
    return DSTACKTOP + m;
}
static size_t build_dead_stub(uint8_t *rb, unsigned d0, const Z80 *z, unsigned entry)
{
    unsigned a = g_lowin ? 0x5B00 : 0x5C00;                              /* 5C00 (5B00 with the printer buffer) */
    return build_loader(rb, d0, z, entry, a, 0x5E00 + g_dxtra - a, 0);   /* to 5DFF (+ extra) */
}

/* 48K .SNA snapshot of the captured game-start state (PC is pushed on the stack, as the format requires) */
static int write_sna(const char *path, const Z80 *z, const uint8_t *mem, int border)
{
    uint8_t h[27];
    h[0] = z->i; h[1] = z->l2; h[2] = z->h2; h[3] = z->e2; h[4] = z->d2; h[5] = z->c2; h[6] = z->b2;
    h[7] = z->f2; h[8] = z->a2; h[9] = z->l; h[10] = z->h; h[11] = z->e; h[12] = z->d; h[13] = z->c; h[14] = z->b;
    h[15] = z->iyl; h[16] = z->iyh; h[17] = z->ixl; h[18] = z->ixh;
    h[19] = z->iff2 ? 4 : 0; h[20] = z->r; h[21] = z->f; h[22] = z->a;
    uint16_t sp = (uint16_t)(z->sp - 2);
    h[23] = sp & 0xff; h[24] = sp >> 8; h[25] = (uint8_t)z->im; h[26] = (uint8_t)(border & 7);
    uint8_t *ram = malloc(49152);
    if (!ram) return -1;
    memcpy(ram, mem + 0x4000, 49152);
    if (sp >= 0x4000) { ram[sp - 0x4000] = z->pc & 0xff; if (sp != 0xffff) ram[sp + 1 - 0x4000] = z->pc >> 8; }
    FILE *fp = fopen(path, "wb");
    if (!fp) { free(ram); return -1; }
    fwrite(h, 1, sizeof h, fp); fwrite(ram, 1, 49152, fp);
    fclose(fp); free(ram);
    return 0;
}

/* 128K .SNA: the same 27-byte header (SP is NOT adjusted, PC is stored after the RAM), banks 5, 2 and the paged bank,
   then PC, the 7FFD value, a TR-DOS flag, and every other bank in ascending order. */
static int write_sna128(const char *path, const Z80 *z, const uint8_t *mem, const uint8_t *bk, unsigned cur, unsigned reg, int border)
{
    uint8_t h[27];
    h[0] = z->i; h[1] = z->l2; h[2] = z->h2; h[3] = z->e2; h[4] = z->d2; h[5] = z->c2; h[6] = z->b2;
    h[7] = z->f2; h[8] = z->a2; h[9] = z->l; h[10] = z->h; h[11] = z->e; h[12] = z->d; h[13] = z->c; h[14] = z->b;
    h[15] = z->iyl; h[16] = z->iyh; h[17] = z->ixl; h[18] = z->ixh;
    h[19] = z->iff2 ? 4 : 0; h[20] = z->r; h[21] = z->f; h[22] = z->a;
    h[23] = z->sp & 0xff; h[24] = z->sp >> 8; h[25] = (uint8_t)z->im; h[26] = (uint8_t)(border & 7);
    FILE *fp = fopen(path, "wb");
    if (!fp) return -1;
    fwrite(h, 1, sizeof h, fp); fwrite(mem + 0x4000, 1, 49152, fp);
    uint8_t t[4] = { (uint8_t)(z->pc & 0xff), (uint8_t)(z->pc >> 8), (uint8_t)reg, 0 };
    fwrite(t, 1, 4, fp);
    for (unsigned b = 0; b < 8; b++) if (b != 5 && b != 2 && b != cur) fwrite(bk + b * 16384, 1, 16384, fp);
    fclose(fp);
    return 0;
}

static int screen_loaded(Machine *m, const Cand *c)
{
    int n = 0;
    for (int a = 0x4000; a < 0x5B00; a++) n += c->mem[a] != m->boot_mem[a];
    return n > 1500;
}

/* Say WHY a tape could not be converted, from what the emulator saw at the end of the run. */
static void diagnose(const Tape *t, unsigned err_nr, unsigned pc, unsigned nkw, unsigned long long trapped)
{
    int first_custom = 0, any_std = 0;
    for (size_t i = 0; i < t->nblk; i++)
        if (t->blk[i].data && t->blk[i].len > 2) { if (!t->blk[i].standard) first_custom = !any_std; else any_std = 1; if (any_std || first_custom) break; }
    if (first_custom && err_nr != 255)
        fprintf(stderr, "diagnosis: this tape does not start with ROM-speed blocks, so LOAD \"\" can not start it (the ROM\n"
                        "          stopped with BASIC error code %u).  It is a continuation tape - the second side or a later\n"
                        "          part of a multi-load game - that the game's first part loads and starts.  It can not be\n"
                        "          converted on its own; convert the first side/part of the game instead.\n", err_nr);
    else if (err_nr != 255)
        fprintf(stderr, "diagnosis: BASIC stopped with error code %u while loading (the ROM reported an error and\n"
                        "          is waiting in the editor).\n", err_nr);
    else if (nkw)
        fprintf(stderr, "diagnosis: the program kept waiting for a key (%u times; the converter pressed keys and started\n"
                        "          the tape each time) without ever loading a game.  It may want a particular key; try -K\n"
                        "          with the keys it asks for, e.g. -K 1 or -K Y.\n", nkw);
    else if (pc >= 0x0556 && pc <= 0x05F3)
        fprintf(stderr, "diagnosis: when the tape ended the program was still waiting for more tape data (PC=%04X in the\n"
                        "          ROM tape routine).  This is the first part of a multi-load game that wants its next part\n"
                        "          from tape; a single TAP can not hold it.\n", pc);
    (void)trapped;
}

static void le16(uint8_t *p, unsigned v) { p[0] = v & 0xff; p[1] = v >> 8; }

static int real_main(int argc, char **argv);
/* the later parts of a CRL Excelerator / Injectaload side (see tape_keep_part): set by main_run, used by main */
static int want_part;
static const char *g_in, *g_out; static char g_fam[64]; static int g_parts;

static int main_run(int argc, char **argv);

/* Run this program again on the same tape for each later part (--part k), into NAME (part k).tap; its log goes to
   NAME (part k).log and the result line is shown here.  The first part's result decides the exit status. */
static void convert_later_parts(int argc, char **argv)
{
    for (int k = 2; k <= g_parts; k++) {
        char base[1024], tap[1100], log[1100], kk[16];
        snprintf(base, sizeof base, "%s", g_out); { char *d = strrchr(base, '.'); if (d && !strchr(d, '/')) *d = 0; }
        snprintf(tap, sizeof tap, "%s (part %d).tap", base, k); snprintf(log, sizeof log, "%s (part %d).log", base, k);
        snprintf(kk, sizeof kk, "%d", k);
        char **av = calloc((size_t)argc + 6, sizeof *av); if (!av) return;
        int n = 0; av[n++] = argv[0]; av[n++] = "--part"; av[n++] = kk;
        for (int i = 1; i < argc; i++) { if (!strcmp(argv[i], "-o") && i + 1 < argc) { i++; continue; } av[n++] = argv[i]; }
        av[n++] = "-o"; av[n++] = tap; av[n] = NULL;
        printf("Part %d of %d on this side (its own loader, %s): converting into %s\n", k, g_parts, g_fam, tap);
        fflush(stdout); fflush(stderr);
        pid_t pid = fork();
        if (pid == 0) { FILE *lf = freopen(log, "w", stdout); (void)lf; dup2(fileno(stdout), 2); execv("/proc/self/exe", av); execv(argv[0], av); _exit(127); }
        free(av);
        int st = 0, ok = 0; char line[512], verdict[512] = "no result";
        if (pid > 0) waitpid(pid, &st, 0);
        FILE *f = fopen(log, "r");
        if (f) { while (fgets(line, sizeof line, f)) if (!strncmp(line, "Run check:", 10) || !strncmp(line, "Verify:", 7)) { snprintf(verdict, sizeof verdict, "%s", line); verdict[strcspn(verdict, "\n")] = 0; if (!strncmp(line, "Run check: OK", 13)) ok = 1; } fclose(f); }
        printf("  part %d: %s%s (log: %s)\n", k, ok ? "" : "FAILED - ", verdict, log);
    }
}

/* Several tapes on one command line (zxdeprotect -r 48.rom ... *.tzx): each tape is converted by a child run of this
   program with only that tape, its output shown as it comes; with --xr and --xrom0 (the +2 ROMs) a tape that fails on the
   48K ROM (other than "works in 48K mode only", exit 4) is converted again on the +2 ROMs, as a 128K game.  A table of the
   results follows.  Exit status 0 if every tape converted, else 1. */
static int opt_has_arg(const char *a)
{
    static const char *w[] = { "-r", "--rom0", "--xr", "--xrom0", "--p3", "-o", "-n", "-K", "-T", "-D", "-I", "--part", NULL };
    for (int i = 0; w[i]; i++) if (!strcmp(a, w[i])) return 1;
    return 0;
}

typedef struct { int rc, ok, star, skip, data; } ChildRes;

static int opt_out(int argc, char **argv)
{
    for (int i = 1; i < argc; i++) if (!strcmp(argv[i], "-o")) return 1;
    return 0;
}

static ChildRes run_child(char **av)
{
    ChildRes r = { 127, 0, 0, 0, 0 };
    int pfd[2]; if (pipe(pfd)) return r;
    fflush(stdout); fflush(stderr);
    pid_t pid = fork();
    if (pid < 0) { close(pfd[0]); close(pfd[1]); return r; }
    if (pid == 0) {
        prctl(PR_SET_PDEATHSIG, SIGTERM);       /* stopped (Ctrl-C, timeout): the conversion stops with it */
        close(pfd[0]); dup2(pfd[1], 1); dup2(pfd[1], 2); close(pfd[1]); setenv("ZXD_MULTI_CHILD", "1", 1);
        execv("/proc/self/exe", av); execv(av[0], av); _exit(127);
    }
    close(pfd[1]);
    FILE *f = fdopen(pfd[0], "r"); char line[1024];
    while (f && fgets(line, sizeof line, f)) {
        fputs(line, stdout);
        if (!strncmp(line, "Verify: OK", 10)) r.ok = 1;
        if (strstr(line, "no clean game-start") || strstr(line, "NOT saved")) r.star = 1;
        if (!strncmp(line, "skip:", 5)) r.skip = 1;
        if (!strncmp(line, "level-data side:", 16) || !strncmp(line, "skip: this tape does not start with a ROM-speed header", 54)) r.data = 1;
    }
    if (f) fclose(f); else close(pfd[0]);
    int st = 0;
    if (waitpid(pid, &st, 0) == pid && WIFEXITED(st)) r.rc = WEXITSTATUS(st);
    fflush(stdout);
    return r;
}

static int multi_main(int argc, char **argv)
{
    int nin = 0, ident = 0, nover = 0; const char *xr = NULL, *xr0 = NULL;
    for (int i = 1; i < argc; i++) {
        if (opt_has_arg(argv[i]) && i + 1 < argc) {
            if (!strcmp(argv[i], "--xr")) xr = argv[i + 1];
            if (!strcmp(argv[i], "--xrom0")) xr0 = argv[i + 1];
            i++;
        } else if (!strcmp(argv[i], "--identify")) ident = 1;
        else if (!strcmp(argv[i], "--no-verify")) nover = 1;
        else if (argv[i][0] != '-') nin++;
    }
    for (int i = 1; i < argc; i++) if ((!strcmp(argv[i], "-o") || !strcmp(argv[i], "-n")) && nin > 1) {
        fprintf(stderr, "error: %s names one output, so it can not be used with more than one tape (each TAP is written next to its tape)\n", argv[i]);
        return 2;
    }
    char **av = calloc((size_t)argc + 8, sizeof *av), **av2 = calloc((size_t)argc + 8, sizeof *av2);
    const char **name = calloc((size_t)nin + 1, sizeof *name); char (*res)[48] = calloc((size_t)nin + 1, sizeof *res);
    if (!av || !av2 || !name || !res) return 1;
    int k = 0, failed = 0, npass = 0, lastrc = 0;
    for (int t = 1; t < argc; t++) {
        if (opt_has_arg(argv[t]) && t + 1 < argc) { t++; continue; }
        if (argv[t][0] == '-') continue;
        /* the options, and this tape only */
        int n = 0; av[n++] = argv[0];
        for (int i = 1; i < argc; i++) {
            if (opt_has_arg(argv[i]) && i + 1 < argc) { av[n++] = argv[i]; av[n++] = argv[++i]; }
            else if (argv[i][0] == '-') av[n++] = argv[i];
        }
        av[n++] = argv[t]; av[n] = NULL;
        name[k] = argv[t];
        if (nin > 1) printf("\n=== %d of %d: %s\n", k + 1, nin, argv[t]);
        ChildRes r = run_child(av);
        if (nover && r.rc == 0) r.ok = 1;           /* nothing to check: exit status 0 is all there is */
        int r128 = 0;
        if (!ident && !(r.rc == 0 && r.ok) && r.rc != 4 && r.rc != 2 && !r.data && xr && xr0) {
            /* a 128K game: the +2 ROMs as the main machine (-r ROM1 --rom0 ROM0), still checked on the +3 with --p3 */
            int m = 0; av2[m++] = argv[0];
            for (int i = 1; i < argc; i++) {
                if (opt_has_arg(argv[i]) && i + 1 < argc) {
                    if (!strcmp(argv[i], "-r") || !strcmp(argv[i], "--rom0") || !strcmp(argv[i], "--xr") || !strcmp(argv[i], "--xrom0")) { i++; continue; }
                    av2[m++] = argv[i]; av2[m++] = argv[++i];
                } else if (argv[i][0] == '-') av2[m++] = argv[i];
            }
            av2[m++] = "-r"; av2[m++] = (char *)xr; av2[m++] = "--rom0"; av2[m++] = (char *)xr0; av2[m++] = argv[t]; av2[m] = NULL;
            printf("\n--- %s did not convert on the 48K ROM: trying again on the +2 ROMs, as a 128K game\n", argv[t]);
            ChildRes r2 = run_child(av2);
            if (r2.rc == 0 && r2.ok) { r = r2; r128 = 1; }
            else if (r2.rc == 4) r = r2;               /* converted on the +2 ROMs, but fails on the +3 */
        }
        if (ident) snprintf(res[k], sizeof res[k], "%s", r.rc == 0 ? "identified" : "error");
        else if (r.rc == 0 && r.ok) { npass++; snprintf(res[k], sizeof res[k], "PASS%s%s", r.star ? "*" : "", r128 ? " (128K game, +2 ROMs)" : ""); }
        else {
            failed++;
            if (r.data) snprintf(res[k], sizeof res[k], "SKIP (second side / level data)");
            else if (r.rc == 3 || r.skip) snprintf(res[k], sizeof res[k], "SKIP (multi-load or 128K game)");
            else if (r.rc == 4) snprintf(res[k], sizeof res[k], "FAIL (fails in 128 mode on the +2 or +3)");
            else snprintf(res[k], sizeof res[k], "FAIL (exit status %d)", r.rc);
            /* with many tapes, a TAP that failed a check is not left next to the ones that work */
            if (nin > 1 && !ident && !opt_out(argc, argv)) {
                char o[1100]; snprintf(o, sizeof o, "%s", argv[t]); char *d = strrchr(o, '.'), *sl = strrchr(o, '/');
                if (d && (!sl || d > sl)) *d = 0;
                size_t l = strlen(o); snprintf(o + l, sizeof o - l, "_deprotected.tap");
                if (!remove(o)) { l = strlen(o); snprintf(o + l - 4, sizeof o - (l - 4), ".sna"); remove(o); printf("(the TAP of %s was removed: it did not pass every check)\n", argv[t]); }
            }
        }
        lastrc = (r.rc == 0 && r.ok) ? 0 : r.rc;
        k++;
    }
    if (nin > 1) {
        printf("\n=== results\n");
        for (int i = 0; i < k; i++) { const char *b = strrchr(name[i], '/'); printf("  %-44s %s\n", b ? b + 1 : name[i], res[i]); }
        if (!ident) printf("%d of %d converted.\n", npass, k);
    }
    free(av); free(av2); free(name); free(res);
    if (nin == 1) return lastrc;                  /* one tape: its own exit status (0, 1, 3 skip, 4 fails in 128 mode, ...) */
    return failed ? 1 : 0;
}

static void print_help(const char *prog)
{
    printf(
"zxdeprotect - converts protected ZX Spectrum tapes (TAP/TZX) into plain TAPs with a BASIC loader\n"
"\n"
"Usage:\n"
"  %1$s -r 48.rom [options] game.tzx           convert one tape\n"
"  %1$s -r 48.rom [options] *.tzx              convert every tape given, then show a results table\n"
"  %1$s --identify *.tzx                       name each tape's loader, no conversion\n"
"\n"
"Full check (48K mode, 128 mode on a +2, and a +3):\n"
"  %1$s -r roms/48.rom --xr roms/plus2-1.rom --xrom0 roms/plus2-0.rom --p3 roms/plus3-41- *.tzx\n"
"\n"
"ROMs:\n"
"  -r FILE          main ROM: the 48K ROM, or +2 ROM 1 for a 128K game (required)\n"
"  --rom0 FILE      +2 ROM 0; with -r plus2-1.rom, converts on a 128K machine\n"
"  --xr FILE        +2 ROM 1: the TAP is also loaded and run in 128 mode on a +2\n"
"  --xrom0 FILE     +2 ROM 0 for --xr; with both, a tape that fails on the 48K ROM\n"
"                   is converted again on the +2 ROMs (a 128K game)\n"
"  --p3 PREFIX      +3 ROMs PREFIX0.rom..PREFIX3.rom: the TAP is also loaded and run on a +3\n"
"\n"
"Output:\n"
"  -o FILE          output TAP (default NAME_deprotected.tap next to the tape; one tape only)\n"
"  -n NAME          name in the TAP's header, up to 10 characters (one tape only)\n"
"  -v               verbose: every step and decision (use it when a tape fails)\n"
"  --raw            write the TAP with no BASIC loader\n"
"  --no-verify      do not reload the finished TAP to check it\n"
"  -I FILE          version database for naming Speedlock versions\n"
"  --identify       name the loader only\n"
"  -h, --help       show this help\n"
"\n"
"Difficult tapes (most are tried automatically when a tape fails; use them to force one):\n"
"  -K KEYS          keys to press when a loader waits at a menu or \"press a key\" (default 1)\n"
"  --side2          add the blocks of the other side (file with Side 2 / Side B in its name)\n"
"  --part N         convert part N of a side with several parts (CRL Excelerator)\n"
"  --menu-keys      press 0 at a loader menu, then ENTER after loading\n"
"  --basic-keys     stop the tape at a BASIC PAUSE and press S\n"
"  --invert-ear     read the tape signal the other way up\n"
"  --pad-tail       pad long blocks that were cut short at the end\n"
"  --pilot-parity   even up pilot tones of mixed length\n"
"  --slow-tape      play the tape 1%% slower\n"
"  --long-gaps      make the gap before each turbo block at least 8 seconds\n"
"  --int-phase1|2|3 move the interrupt 1/4, 1/2 or 3/4 of a frame later\n"
"  --tape-rom       for a loader that loads its own copy of the ROM\n"
"  --force          convert even when the tape would normally be skipped\n"
"\n"
"Debugging:\n"
"  -T A,B           print the jumps the CPU makes between A and B seconds\n"
"  -D SECS[,ADDR]   dump the CPU state at that time and stop\n"
"\n"
"Exit status (one tape): 0 converted and passed, 1 failed, 2 wrong command line,\n"
"  3 skipped (multi-load, or a second side / level data), 4 works in 48K mode but fails on the +2 or +3.\n"
"Several tapes: 0 if every tape converted, else 1.\n", strrchr(prog, '/') ? strrchr(prog, '/') + 1 : prog);
}

int main(int argc, char **argv)
{
    for (int i = 1; i < argc; i++) {
        if (opt_has_arg(argv[i]) && i + 1 < argc) { i++; continue; }
        if (!strcmp(argv[i], "-h") || !strcmp(argv[i], "--help")) { print_help(argv[0]); return 0; }
    }
    /* more than one tape, or a 128K second chance to offer: run each tape on its own (see multi_main) */
    if (!getenv("ZXD_MULTI_CHILD") && !getenv("ZXD_RETRY_CHILD")) {
        int nin = 0, x = 0, x0 = 0;
        for (int i = 1; i < argc; i++) {
            if (opt_has_arg(argv[i]) && i + 1 < argc) { x |= !strcmp(argv[i], "--xr"); x0 |= !strcmp(argv[i], "--xrom0"); i++; }
            else if (argv[i][0] != '-') nin++;
        }
        if (nin > 1 || (nin == 1 && x && x0)) return multi_main(argc, argv);
    }
    int rc = main_run(argc, argv);
    if (rc == 0 && !want_part && !getenv("ZXD_RETRY_CHILD") && g_parts > 1 && g_out && !strcmp(g_fam, "Injectaload / Excelerator")) convert_later_parts(argc, argv);
    return rc;
}

static int main_run(int argc, char **argv)
{
    int rc = real_main(argc, argv);
    if (rc == 1 && use_retry_fallback()) rc = 0;
    else for (int j = 0; j < NRETRY; j++) drop_retry(&RT[j]);
    return rc;
}

/* "... Side 1 ...tzx" -> "... Side 2 ...tzx" in the same directory (also Side A / Side B), or that name + ".side2" */
static int other_side(const char *in, char *buf, size_t n)
{
    if (strlen(in) + 8 > n) return 0;
    strcpy(buf, in);
    char *b = strrchr(buf, '/'), *p = strstr(b ? b : buf, "Side 1"), *q = strstr(b ? b : buf, "Side A");
    if (p) p[5] = '2'; else if (q) q[5] = 'B'; else return 0;
    FILE *f = fopen(buf, "rb");
    if (!f) { strcat(buf, ".side2"); f = fopen(buf, "rb"); }
    if (!f) return 0;
    fclose(f); return 1;
}

static int real_main(int argc, char **argv)
{
    setvbuf(stdout, NULL, _IOLBF, 0);          /* keep progress and error lines in order in a log file */
    const char *rom = NULL, *in = NULL, *out = NULL, *name = NULL;
    int raw = 0, noverify = 0, identify_only = 0, force = 0, invert_ear = 0, pad_tail = 0, pilot_parity = 0, slow_tape = 0, long_gaps = 0, int_phase = 0, menu_keys = 0, basic_keys = 0, side2 = 0, tape_rom = 0;
    const char *ukeys = "1"; double dump_secs = 0, tr0 = 0, tr1 = 0; int dump_lo = -1;
    const char *idb = NULL;
    const char *xrom = NULL, *xrom0 = NULL;   /* --xr/--xrom0: cross-check the output on a second ROM set */
    const char *p3rom = NULL;                 /* --p3: and on a +3 (PREFIX0.rom..PREFIX3.rom, or one 64K file) */
    const char *rom0 = NULL;      /* --rom0: emulate a 128K/+2 machine; -r is then ROM 1 (the 48K BASIC ROM) */
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "-r") && i + 1 < argc) rom = argv[++i];
        else if (!strcmp(argv[i], "--rom0") && i + 1 < argc) rom0 = argv[++i];
        else if (!strcmp(argv[i], "--xr") && i + 1 < argc) xrom = argv[++i];        /* also verify on these ROMs (ROM1 / 48 BASIC ROM) */
        else if (!strcmp(argv[i], "--xrom0") && i + 1 < argc) xrom0 = argv[++i];   /* ... and this ROM0 (128 editor ROM) */
        else if (!strcmp(argv[i], "--p3") && i + 1 < argc) p3rom = argv[++i];       /* ... and on a +3 */
        else if (!strcmp(argv[i], "-o") && i + 1 < argc) out = argv[++i];
        else if (!strcmp(argv[i], "-n") && i + 1 < argc) name = argv[++i];
        else if (!strcmp(argv[i], "-v")) verbose = 1;
        else if (!strcmp(argv[i], "--identify")) identify_only = 1;
        else if (!strcmp(argv[i], "--force")) force = 1;
        else if (!strcmp(argv[i], "-K") && i + 1 < argc) ukeys = argv[++i];
        else if (!strcmp(argv[i], "-T") && i + 1 < argc) sscanf(argv[++i], "%lf,%lf", &tr0, &tr1);   /* debug: print jumps between these seconds */
        else if (!strcmp(argv[i], "-D") && i + 1 < argc) { char *c = strchr(argv[i + 1], ','); dump_secs = atof(argv[i + 1]); if (c) dump_lo = (int)strtol(c + 1, NULL, 16); i++; }   /* debug: dump CPU state at this time and stop */
        else if (!strcmp(argv[i], "-I") && i + 1 < argc) idb = argv[++i];
        else if (!strcmp(argv[i], "--raw")) raw = 1;
        else if (!strcmp(argv[i], "--no-verify")) noverify = 1;
        else if (!strcmp(argv[i], "--invert-ear")) invert_ear = 1;     /* read the tape signal the other way up */
        else if (!strcmp(argv[i], "--pad-tail")) pad_tail = 1;         /* play 2 zero bytes after each long block */
        else if (!strcmp(argv[i], "--pilot-parity")) pilot_parity = 1; /* one parity for all custom-speed pilot tones */
        else if (!strcmp(argv[i], "--slow-tape")) slow_tape = 1;       /* play the tape 1% slower */
        else if (!strcmp(argv[i], "--menu-keys")) menu_keys = 1;       /* press 0 at a loader's menu, ENTER when the game has loaded */
        else if (!strcmp(argv[i], "--part") && i + 1 < argc) want_part = atoi(argv[++i]);   /* convert part N of a multi-part side (CRL Excelerator) */
        else if (!strcmp(argv[i], "--side2")) side2 = 1;               /* add the blocks of the tape's other side (file name with Side 2 / Side B) */
        else if (!strcmp(argv[i], "--basic-keys")) basic_keys = 1;     /* stop the tape at a PAUSE 0 and press S until the ROM loads again */
        else if (!strncmp(argv[i], "--int-phase", 11) && argv[i][11] >= '1' && argv[i][11] <= '3') { int_phase = argv[i][11] - '0'; machine_trap_delay = (unsigned)int_phase * 17472; }
        else if (!strcmp(argv[i], "--long-gaps")) long_gaps = 1;       /* gaps before turbo blocks at least 8 s */
        else if (!strcmp(argv[i], "--tape-rom")) tape_rom = 1;         /* writes over the 48K ROM stick (a loader that loads its own copy of the ROM over it) */
        else if (argv[i][0] == '-') { fprintf(stderr, "unknown option %s\n", argv[i]); return 2; }
        else in = argv[i];
    }
    if (!in || (!rom && !identify_only)) {
        fprintf(stderr, "usage: %s -r 48.rom [-o out.tap] [-n NAME] [-v] [-K keys] [-I versions.db] [--rom0 ROM0] [--xr ROM1 [--xrom0 ROM0]] [--p3 PLUS3ROMS] input.tap|input.tzx\n"
                        "       %s --help     (every option)\n"
                        "       %s -r 48.rom [options] *.tzx     (several tapes: each converted in turn, then a results table)\n"
                        "       %s --identify [-I versions.db] input.tap|input.tzx     (name the loader, no conversion)\n", argv[0], argv[0], argv[0], argv[0]);
        return 2;
    }
    char err[160], defname[300], nm[11];
    if (!out) {
        snprintf(defname, sizeof defname, "%s", in);
        char *dot = strrchr(defname, '.');
        if (dot) *dot = 0;
        size_t l = strlen(defname);
        snprintf(defname + l, sizeof defname - l, "_deprotected.tap");
        out = defname;
    }
    if (pad_tail) tape_pad_tail = 2;
    tape_pilot_parity = pilot_parity;
    if (slow_tape) tape_speed_permille = 1010;
    static char s2path[1100];
    if (side2) {
        if (!other_side(in, s2path, sizeof s2path)) { fprintf(stderr, "error: --side2: no file with Side 2 / Side B in its name next to %s\n", in); return 1; }
        tape_side2 = s2path;
    }
    if (long_gaps) tape_min_gap_ms = 8000;
    if (tape_load(&T, in, err, sizeof err)) { fprintf(stderr, "error: %s\n", err); return 1; }
    g_parts = tape_count_parts(&T); g_in = in; g_out = out;
    if (want_part > 1) {
        if (tape_keep_part(&T, want_part)) { fprintf(stderr, "error: --part %d: this tape has %d part(s)\n", want_part, g_parts); return 1; }
        printf("Part %d of %d of this side: the blocks before it are left out\n", want_part, g_parts);
    }
    {
        size_t nb0 = T.nblk, cut = tape_drop_backup_copy(&T);
        if (cut) printf("Tape holds a second copy of the program from block %zu on (a backup recording): only the first is played (%zu of %zu blocks)\n", cut, cut, nb0);
    }
    {
        Ident idn; ident_tape(&T, &idn, idb);
        snprintf(g_fam, sizeof g_fam, "%s", idn.family);
        if (!strcmp(idn.family, "Digital Integration loader") && !tape_di_markers) {
            Tape T2; tape_di_markers = 1;
            if (!tape_load(&T2, in, err, sizeof err) && tape_di_fixed && !tape_keep_part(&T2, want_part)) {
                tape_drop_backup_copy(&T2); tape_free(&T); T = T2;
                printf("note: %d Digital Integration block(s) in this tape image had lost the marker tone between pilot and sync\n"
                       "      (the pilot just went on); put it back as on the other blocks, which the loader cannot do without.\n", tape_di_fixed);
            } else if (!tape_di_fixed) tape_free(&T2);
        }
        ident_print(&idn, stdout, verbose || identify_only);
        if (identify_only) return 0;
        size_t nrom = 0;
        for (size_t i = 0; i < T.nblk; i++)          /* ROM-speed blocks, and headers at any speed (Smash Out (System 4) is a whole tape recorded a little fast) */
            if (T.blk[i].data && (T.blk[i].standard || (T.blk[i].len == 19 && T.blk[i].data[0] == 0x00))) nrom++;
        if (!nrom) {     /* nothing LOAD "" can read: another side's level data (Shadow Dancer (Kixx) Side 2) */
            printf("level-data side: this tape has no ROM-speed block, so it cannot be started with LOAD \"\" on its own;\n"
                   "it holds data that the program on another side loads (a multi-load game).  Nothing to convert.\n");
            return 3;
        }
        if (!strcmp(idn.family, "Busy soft loader")) poli_endkey = 1;
        if (!strcmp(idn.family, "Poliload")) {
            poli_endkey = 1;
            for (size_t i = 0; i < T.nblk && !pw_script[0]; i++) {
                const TBlock *b = &T.blk[i];
                if (!b->data || !b->standard) continue;
                const uint8_t *q = memmem(b->data, b->len, "INTRODUCE LA CLAVE: ", 20);
                if (!q) continue;
                q += 20; size_t n = 0; char pw[24];
                while (q < b->data + b->len && n < sizeof pw - 1 && ((*q >= 'A' && *q <= 'Z') || (*q >= '0' && *q <= '9'))) pw[n++] = (char)*q++;
                pw[n] = 0;
                if (n < 3) continue;
                for (size_t j = i + 1; j < T.nblk; j++)      /* the next data block: Poliload's first one is at ROM speed */
                    if (T.blk[j].data && T.blk[j].len) { pw_seg = T.blk[j].first; break; }
                if (pw_seg != (size_t)-1 && pw_seg < T.nseg) {
                    T.seg[pw_seg].stop = 1;
                    snprintf(pw_script, sizeof pw_script, "1%s1", pw);
                    printf("note: Poliload part 2 asks for the password from part 1: the tape is stopped before its data and\n"
                           "      a key, the password %s and a key are typed, as the player would.\n", pw);
                }
            }
        }
        if (!strncmp(idn.family, "Speedlock", 9)) {
            int nf = tape_repair_speedlock_markers(&T);
            if (tape_trim_stage_tails(&T)) printf("note: unread bits after a Speedlock parameter block were silenced (the loader\n"
                           "      counts edges in the pause that follows and wipes memory if it still sees data).\n");
            if (nf) printf("note: %d Speedlock marker block(s) in this tape image were damaged (a spurious leading 1 bit, so the\n"
                           "      loader would read 1E instead of 1D); dropped that bit, as the original tape cannot have carried it.\n", nf);
        }
    }
    /* A tape that LOAD "" can start must begin with a ROM-speed header block.  One that does not (headerless data,
       or custom-speed blocks from the first byte) is the second side or the level data of a multi-load game: the
       game itself loads it later, it is not a program of its own.  Exit status 3 = "not a standalone game".
       A header block may be longer than 19 bytes (Kung-Fu Master has 20): the ROM reads 19 and ignores the rest.
       A few stray custom-speed bytes before the header (Midnight Resistance 128k, Hit Squad: a 28-byte turbo block)
       are noise to LOAD "" and are passed over; a real second side never has a ROM header after them. */
    if (!force) {
        const TBlock *fb0 = NULL;
        for (size_t i = 0; i < T.nblk && !fb0; i++) {
            if (!T.blk[i].data || !T.blk[i].len) continue;
            if (!T.blk[i].standard && T.blk[i].len < 64) {
                size_t j = i + 1;
                while (j < T.nblk && (!T.blk[j].data || !T.blk[j].len || (!T.blk[j].standard && T.blk[j].len < 64))) j++;
                if (j < T.nblk && T.blk[j].standard && T.blk[j].len >= 19 && T.blk[j].data[0] == 0) continue;
            }
            fb0 = &T.blk[i];
        }
        /* a header recorded a little off the ROM timings (Metal Army: sync 655/655, bits 839/1697; Task Force (EDOS):
           sync 556/635, bits 796/1594) still loads with LOAD "": the ROM only needs a long pilot and bits either side
           of its threshold */
        int romhdr = fb0 && fb0->len >= 19 && fb0->data[0] == 0 && fb0->data[1] <= 3 &&
                     (fb0->standard || (fb0->pcount > 1000 && fb0->pilot >= 1800 && fb0->pilot <= 2600 &&
                                        fb0->zero >= 600 && fb0->zero <= 1050 && fb0->one >= 1300 && fb0->one <= 2100 &&
                                        fb0->used_bits == 8));
        if (!romhdr) {
            printf("skip: this tape does not start with a ROM-speed header block, so LOAD \"\" cannot start it.\n"
                   "      It is the second side or the level data of a multi-load game (the game loads it from tape\n"
                   "      while it runs), not a program of its own.  Convert the first side instead.  (--force to try anyway)\n");
            return 3;
        }
    }
    if (machine_init(&M, rom, err, sizeof err) || (rom0 && machine_use_rom0(&M, rom0, err, sizeof err))) { fprintf(stderr, "error: %s\n", err); return 1; }
    M.ear_invert = invert_ear; M.rom_writable = tape_rom;
    describe_tape(&T);

    if (name) { clean_name((const uint8_t *)name, strlen(name), nm); name = nm; }
    else {
        /* use the name of the first tape header if there is one */
        name = "GAME";
        for (size_t i = 0; i < T.nblk; i++)
            if (T.blk[i].data && T.blk[i].standard && T.blk[i].len >= 19 && T.blk[i].data[0] == 0) {
                clean_name(T.blk[i].data + 2, 10, nm);
                name = nm;
                break;
            }
    }

    /* run */
    if (raw) { machine_tape_play(&M, &T); }
    else { machine_boot_and_load(&M, &T); }
    memset(M.page_ever, 0, sizeof M.page_ever);
    M.track = 1;

    double total = 0;
    for (size_t i = 0; i < T.nblk; i++) total += T.blk[i].secs;
    uint64_t limit = M.cpu.t + (uint64_t)((total + 60.0) * 3500000.0);
    tape_side2 = NULL;      /* the input only, not the TAP when it is checked */
    const uint64_t IDLE = 4ull * 3500000, AFTER_END = 1ull * 3500000;

    Cand weak = {0}, strong = {0}, fb = {0}, disc = {0}, stopc = {0}, menuc = {0};   /* stopc: the start point valid when the tape reached a stop marker */
    int kw_hold = 0;
    Cand stops = {0};   /* snapshot of the running game at the tape's first stop marker (before any key is pressed) */   /* disc: the last candidate dropped because tape activity resumed */
    int used_fb = 0;
    Cand *cand = NULL;
    int accepted = 0;
    uint64_t tape_end_t = 0;
    const uint64_t IDLE_WEAK = 8ull * 3500000;
    size_t rem_idx = (size_t)-1, rem_bytes = 0;
    /* Quiet time only counts while the tape is really playing signal.  Speedlock tapes pause 4 s or more after
       the BASIC loader; that gap must not look like "the loader has finished". */
    unsigned lsp_lo = 0xFFFF, lsp_hi = 0;
    int kept_note = 0;
    uint64_t sig_acc = 0, prev_t = M.cpu.t, last_heavy = M.heavy_t, next_trace = M.cpu.t;
    /* A real tape deck stops at a TZX "stop the tape" block until the user presses Play, and a loader that
       stopped it is usually waiting for a key (a menu, "press any key").  Play the user: after a short wait press
       the next key of ukeys, let go, and press Play. */
    int ustate = 0; uint64_t ut = 0; unsigned uidx = 0;
    /* A loader can also sit in the ROM's keyboard routines ("press any key", a menu) while the tape keeps playing.
       A person would press the key, then start the tape; so when the CPU has run only ROM code for over a second,
       and that code includes the key-input routines (10A8-1105, 15D4-1601) but not the tape routines, stop the tape
       as if at a stop marker and let the code above press a key. */
    uint64_t kw_start = 0; int kw_key = 0;
    int lead_state = 0; uint64_t lead_next = 0;      /* aligning the tape's pilot lead-ins with the loader's own table */
    while (M.cpu.t < limit) {
        Z80 *z = &M.cpu;
        if (dump_secs > 0 && z->t >= (uint64_t)(dump_secs * 3500000.0)) {
            printf("DUMP at %.2fs: PC=%04X SP=%04X AF=%02X%02X BC=%02X%02X DE=%02X%02X HL=%02X%02X IX=%04X IY=%04X IM=%d IFF=%d I=%02X R=%02X tape_on=%d tidx=%zu/%zu\n",
                   z->t / 3.5e6, z->pc, z->sp, z->a, z->f, z->b, z->c, z->d, z->e, z->h, z->l, z->ixh << 8 | z->ixl, z->iyh << 8 | z->iyl,
                   z->im, z->iff1, z->i, z->r, M.tape_on, M.tidx, T.nseg);
            for (int base = dump_lo >= 0 ? dump_lo : (int)z->pc - 48; base < (dump_lo >= 0 ? dump_lo + 0x140 : (int)z->pc + 80); base += 16) {
                printf("  %04X:", base & 0xFFFF);
                for (int k = 0; k < 16; k++) printf(" %02X", M.mem[(base + k) & 0xFFFF]);
                printf("\n");
            }
            printf("  stack:"); for (int k = 0; k < 12; k++) printf(" %02X%02X", M.mem[(z->sp + 2 * k + 1) & 0xFFFF], M.mem[(z->sp + 2 * k) & 0xFFFF]);
            printf("\n"); return 0;
        }
        if (!M.hold && M.tape_on) {
            if (z->pc >= 0x4000 || (z->pc >= 0x0556 && z->pc <= 0x05F3)) kw_start = 0;
            else {
                if (!kw_start) { kw_start = z->t; kw_key = 0; }
                if ((z->pc >= 0x10A8 && z->pc <= 0x1105) || (z->pc >= 0x15D4 && z->pc <= 0x1601)) kw_key = 1;
                if (kw_key && z->t - kw_start > 3500000ull * 6 / 5) {
                    if (verbose) printf("CPU idle in ROM key wait at %.1fs (PC=%04X), ERR_NR=%u\n", z->t / 3.5e6, z->pc, M.mem[0x5C3A]);
                    M.hold = 1; M.hold_t = z->t; M.nholds++; kw_start = 0; kw_hold = 1;
                }
            }
        }
        static int bk; static uint64_t bt; static int bdown;
        if (basic_keys) {
            /* Dynamite Dan (Circulo De Soft): a trainer in BASIC says "PARA EL CASSETTE Y PULSA UNA TECLA", asks S/N questions (first: JUEGO
               NORMAL), says "PON EN MARCHA EL CASSETTE" and loads on.  S is yes to all of it */
            if (!bk && z->pc == 0x1F3D && !z->b && !z->c && !M.hold) {
                M.hold = 1; M.hold_t = z->t; bk = 1; bt = z->t + 5250000; bdown = 0;
                if (verbose) printf("tape stopped at %.1fs: BASIC waits for a key\n", z->t / 3.5e6);
            } else if (bk && (z->pc == 0x0556 || z->pc == 0x0562)) {
                machine_press_key(&M, 0); machine_tape_release(&M); bk = 0;
                if (verbose) printf("tape started again at %.1fs\n", z->t / 3.5e6);
            } else if (bk && z->t >= bt) {
                bdown = !bdown; machine_press_key(&M, bdown ? 'S' : 0); bt = z->t + (bdown ? 525000 : 3500000);
            }
            if (bk) { sig_acc = 0; kw_hold = 1; }
        }
        if (M.hold && !kw_hold && !stopc.valid) {     /* also a start made while the tape stands still (Double Dragon 2 48k) */
            /* the tape's own "stop the tape" marker while the game runs: what follows is level data for a multi-load
               game (Double Dragon 2, Ninja Warriors, Vixen, Kick Boxing), loaded when the player gets there */
            const Cand *c = strong.valid ? &strong : weak.valid ? &weak : NULL;
            /* at a TZX "stop the tape if 48K" the rest is 128K-only data: the start may be anywhere in RAM
               (Avenger, Erbe Serie Leyenda: starts at 4400 in the screen) */
            int stop48 = M.tidx < T.nseg && T.seg[M.tidx].stop == 2;
            if (c && (c->cpu.pc >= 0x5E00 || (stop48 && c->cpu.pc >= 0x4000)) && tape_remaining(&T, 0) - tape_remaining(&T, c->tidx) >= 8192) {
                copy_cand(&stopc, c);
                if (verbose) printf("  start point %04X is running at a stop marker (kept for a multi-load game)\n", c->cpu.pc);
            }
        }
        if (M.hold && !kw_hold && !stopc.valid && !stops.valid && ustate == 0 && z->t - M.hold_t > 3500000ull * 7 / 5 &&
            z->pc >= 0x5E00 && tape_remaining(&T, 0) - tape_remaining(&T, M.tidx) >= 8192) {
            save_cand(&stops, &M);
            if (verbose) printf("  snapshot at the first stop marker taken at %.2fs (PC=%04X)\n", z->t / 3500000.0, z->pc);
        }
        if (!M.hold) kw_hold = 0;
        if (bk) { }
        else if (M.hold && pw_script[0] && M.tidx == pw_seg) {      /* Poliload part 2: key, password, key, then Play */
            static size_t pk = 0; static uint64_t pt = 0; static int down = 0;
            sig_acc = 0;     /* the wait for the password is no quiet tape: nothing is accepted while it lasts */
            if (!pt) pt = z->t + 3500000ull * 3 / 2;
            if (z->t >= pt) {
                if (down) { machine_press_key(&M, 0); down = 0; pt = z->t + 3500000ull * 2 / 5; }
                else if (pw_script[pk]) {
                    machine_press_key(&M, pw_script[pk]); down = 1; pt = z->t + 3500000ull * 3 / 20;
                    if (verbose) printf("tape stopped at %.1fs for the password: pressing %c\n", z->t / 3.5e6, pw_script[pk]);
                    pk++;
                } else { machine_tape_release(&M); pw_script[0] = 0; }
            }
        } else if (M.hold) {
            if (ustate == 0 && z->t - M.hold_t > 3500000ull * 3 / 2) {
                char k = ukeys[uidx % strlen(ukeys)]; uidx++;
                machine_press_key(&M, k == '\\' ? '\n' : k); ut = z->t; ustate = 1;
                if (verbose) printf("tape stopped at %.1fs (stop #%u): pressing %c then Play\n", z->t / 3.5e6, M.nholds, k == ' ' ? '_' : k);
            } else if (ustate == 1 && z->t - ut > 3500000ull * 3 / 10) {
                machine_press_key(&M, 0); machine_tape_release(&M); ustate = 0;
            }
        }
        if (z->pc >= 0x4000 && !M.page_ever[z->pc >> 8] && M.tape_on) {
            unsigned pg = z->pc >> 8;
            int q = M.page_wt[pg] > M.heavy_t && M.page_wfrom[pg] >= 0x40 && M.page_wfrom[pg] != pg;
            if (q && !strong.valid) {
                save_cand(&strong, &M);
                if (verbose) printf("strong candidate %04X (written by code in page %02X) at %.2fs\n",
                                    z->pc, M.page_wfrom[pg], z->t / 3500000.0);
            } else if (!weak.valid) {
                save_cand(&weak, &M);
                if (verbose) printf("weak candidate %04X at %.2fs\n", z->pc, z->t / 3500000.0);
            }
        }
        if (lead_state == 0 && M.tape_on && z->t >= lead_next) {
            lead_next = z->t + 3500000 / 2;
            int r = tape_align_lead_ins(&T, M.mem, M.tidx);
            if (r >= 0) {
                lead_state = 1;
                if (r > 0) {
                    printf("note: %d pilot-tone group(s) on this tape do not match the loader's own count table (a\n"
                           "      transfer error of two pulses); adjusted them so the loader keeps in sync.\n", r);
                }
            } else if (M.tidx > 0 && T.nseg && M.tidx > 100000) lead_state = 2;
        }
        if (menu_keys) {
            /* Barbarian II (Palace, 48K): the first stage shows a menu (0 START GAME, 1-3 controls) while the tape runs on; after the
               load "STOP TAPE AND PRESS ENTER", then JP 5B00.  Key 0 goes down 2 s after the menu's start point, ENTER each time the
               tape has been quiet for 4 s once 16K have loaded; the start is the first page not run while loading. */
            static int st; static uint64_t up, q0, ct; static size_t rd0; static uint8_t ran[256]; static unsigned nold, nnew;
            const Cand *c = strong.valid ? &strong : weak.valid ? &weak : NULL;
            size_t rd = rd0 ? rd0 - tape_remaining(&T, M.tidx) : 0;
            if ((st == 0 || (st == 2 && rd < 16384)) && z->iff1 && c && c->cpu.pc >= 0x5B00 && c->t > up && z->t - c->t > 7000000 && z->t - M.heavy_t > 7000000) {
                machine_press_key(&M, '0'); up = z->t + 7000000; rd0 = tape_remaining(&T, M.tidx); st = 1;
                if (verbose) printf("menu at %.1fs: key 0\n", z->t / 3.5e6);
            } else if (st == 1 && z->t > up) { machine_press_key(&M, 0); st = 2; memset(ran, 0, sizeof ran); }
            else if (st == 2 && z->iff1 && rd >= 16384 && (q0 ? z->t - q0 > 10500000 : z->t - M.heavy_t > 14000000)) {
                machine_press_key(&M, '\n'); q0 = z->t; st = 3; ct = 0;      /* then every 3 s: the loader that polls the port looks like tape activity */
            } else if (st == 3 && !ct && z->t - q0 > 1750000) { machine_press_key(&M, 0); st = 2; }
            if (st == 2) ran[z->pc >> 8] = 1;
            if (st == 3 && !ct && z->pc >= 0x5B00 && !ran[z->pc >> 8]) { save_cand(&menuc, &M); ct = z->t; nold = nnew = 0; }
            if (st == 3 && ct) {      /* the game when it stays away from the loader's pages for a second, else a key or print routine not run before */
                if (z->pc >= 0x5B00) { if (ran[z->pc >> 8]) nold++; else nnew++; }
                if (z->t - ct > 1750000) machine_press_key(&M, 0);
                if (z->t - ct > 3500000) {
                    if (nold * 10 < nnew) {
                        cand = &menuc; accepted = 1;
                        printf("note: the loader's menu needed key 0, and ENTER after the load; the game starts at %04X.  Tape data after this point\n"
                               "      is level data the game loads later (multi-load), which stays on the original tape\n", cand->cpu.pc);
                        break;
                    }
                    if (verbose) printf("  %04X is not the game (%u steps in the loader, %u elsewhere)\n", menuc.cpu.pc, nold, nnew);
                    ran[menuc.cpu.pc >> 8] = 1; st = 2;
                }
            }
        }
        unsigned tr_pc = z->pc;
        machine_step(&M);
        if (tr1 > 0 && z->t >= tr0 * 3.5e6 && z->t <= tr1 * 3.5e6) {
            static unsigned char seen[1 << 20]; unsigned d = (z->pc - tr_pc) & 0xFFFF;
            unsigned h = (tr_pc * 2654435761u ^ z->pc * 40503u) & ((1 << 20) - 1);      /* print each distinct jump once */
            if ((d == 0 || d > 4) && !seen[h] && (seen[h] = 1)) printf("  jump %04X -> %04X  (SP=%04X A=%02X HL=%04X) at %.4fs\n", tr_pc, z->pc, z->sp, z->a, z->h << 8 | z->l, z->t / 3.5e6);
        }
        if (verbose && z->t >= next_trace) {      /* progress trace: where is the tape, what is the CPU doing */
            size_t bk = 0;
            while (bk + 1 < T.nblk && T.blk[bk + 1].first <= M.tidx) bk++;
            printf("  [%7.1fs] tape block %zu/%zu, PC=%04X SP=%04X, last tape activity %.1fs ago\n", z->t / 3500000.0,
                   bk, T.nblk, z->pc, z->sp, (z->t - M.heavy_t) / 3500000.0);
            next_trace = z->t + 10ull * 3500000;
        }
        {
            uint64_t dt = z->t - prev_t; prev_t = z->t;
            if (M.heavy_t != last_heavy) { last_heavy = M.heavy_t; sig_acc = 0; }
            else if (M.tape_on && M.tidx < T.nseg && T.seg[M.tidx].len < FRAME_T) sig_acc += dt;
            /* where the loader keeps its stack while it reads the tape (top of RAM): its leftovers are not game data */
            if (M.tape_on && z->t - M.heavy_t < 350000 && z->sp >= 0xF000) {
                if (z->sp < lsp_lo) lsp_lo = z->sp;
                if (z->sp > lsp_hi) lsp_hi = z->sp;
            }
        }
        if (weak.valid && M.heavy_t > weak.t) { copy_cand(&disc, &weak); weak.valid = 0; }
        if (strong.valid && M.heavy_t > strong.t) {
            /* a game that polls the keyboard port in a tight loop "sees" the tape too.  When the tape after the
               candidate holds almost no data (Boulder Dash 2: a 2-byte block after the game has started), nothing
               more can be loaded: the activity is the game, not a further loader stage */
            size_t rest = 0;
            for (size_t i = 0; i < T.nblk; i++) if (T.blk[i].data && T.blk[i].pstart > strong.tidx) rest += T.blk[i].len;   /* blocks whose data has not finished playing */
            if (rest < 64) {
                if (verbose && !kept_note) printf("  kept: only %zu bytes of tape data follow it (the game reads the port, not a loader)\n", rest);
                kept_note = 1;
            } else {
            if (verbose) printf("  discarded (tape activity resumed at %.2fs)\n", M.heavy_t / 3500000.0);
            copy_cand(&disc, &strong);
            strong.valid = 0;
            }
        }
        if (!tape_end_t && machine_tape_done(&M)) tape_end_t = z->t;
        if (poli_endkey && tape_end_t && !accepted) {
            static uint64_t up = 0;
            if (poli_endkey == 1 && z->t - tape_end_t > 2ull * 3500000) {
                machine_press_key(&M, '1'); up = z->t + 3500000ull * 3 / 20; poli_endkey = 2;
                if (verbose) printf("tape ended at %.1fs: pressing 1 (this loader can wait for a key before it starts the game)\n", tape_end_t / 3.5e6);
            } else if (poli_endkey == 2 && z->t >= up) { machine_press_key(&M, 0); poli_endkey = 3; }
        }
        /* last resort: a snapshot of the running game a few seconds after the tape finished */
        if (!fb.valid && tape_end_t && z->t - tape_end_t > 5ull * 3500000 && (z->pc >= 0x4000 || z->t - tape_end_t > 12ull * 3500000)) {   /* in RAM: a snapshot taken inside a ROM routine would restart in the ROM */
            save_cand(&fb, &M);
            if (verbose) printf("fallback snapshot taken at %.2fs (PC=%04X)\n", z->t / 3500000.0, z->pc);
        }
        /* A loader can go quiet for several seconds between stages (decrypting, filling memory).  While a
           lot of tape data is still ahead, a quiet spell this short is not the game starting, so wait much
           longer before believing it. */
        uint64_t idle_s = IDLE, idle_w = IDLE_WEAK;
        /* sig_acc counts from the last tape activity, which can be well before the candidate (EC90 in a Speedlock variant that
           computes for 18 s between blocks: Athena, Tank): so this must not wait for the candidate to be IDLE old */
        if ((strong.valid || weak.valid) && (sig_acc > IDLE || z->t - (strong.valid ? strong.t : weak.t) > IDLE)) {
            if (M.tidx != rem_idx) { rem_idx = M.tidx; rem_bytes = tape_remaining(&T, M.tidx); }
            if (rem_bytes >= 2048) idle_s = idle_w = 60ull * 3500000;
        }
        if (strong.valid && (sig_acc > idle_s ||
            (tape_end_t && z->t - tape_end_t > AFTER_END && z->t - strong.t > AFTER_END))) {
            cand = &strong; accepted = 1; break;
        }
        if (weak.valid && !strong.valid && (sig_acc > idle_w || (tape_end_t && z->t - weak.t > idle_w))) {
            cand = &weak; accepted = 1; break;
        }
    }
    if (verbose) {
        printf("border colours written by code in RAM while the tape ran:");
        for (int k = 0; k < 8; k++) printf(" %d:%lu", k, M.bord_ram[k]);
        printf("\n");
    }
    unsigned end_err_nr = M.mem[0x5C3A], end_pc = M.cpu.pc; unsigned long long end_trapped = M.trapped_blocks;
    /* a loader that loaded a near copy of the ROM over the ROM (the writes are lost): the ROM the game was made for */
    unsigned romw_n = 0, romw_same = 0;
    for (unsigned a = 0; a < 16384; a++) if (M.romw_set[a]) { romw_n++; romw_same += M.romw[a] == M.rom[a]; }
    int romw_copy = romw_n >= 8192 && romw_same < romw_n && romw_same * 10 >= romw_n * 9;
    if (romw_copy && verbose) printf("  the loader wrote %u bytes over the ROM, %u of them differ from it\n", romw_n, romw_n - romw_same);
    machine_free(&M);
    if (!accepted && fb.valid && stopc.valid) {
        cand = &stopc; accepted = 1;
        printf("note: using the start point at %04X: the game was running when the tape reached a stop marker; the\n"
               "      tape after it is level data the game loads later (multi-load), which stays on the original tape\n", stopc.cpu.pc);
    }
    if (!accepted && fb.valid && disc.valid) {
        /* A start point dropped because the tape went on (a multi-load game sits in its menu polling the keyboard
           while the level data plays past: Shinobi, F16 (System 4), Rastan 128k): if hardly any memory changed
           between it and the fallback snapshot, nothing more was loaded and it was the real start.  It must come
           after a real part of the tape (not the loader's first stage, Typhoon (Erbe)), and the change must be small
           next to the tape data that played after it. */
        unsigned d = 0;
        for (unsigned a = 0x5B00; a < 0x10000; a++) d += disc.mem[a] != fb.mem[a];
        size_t after = bytes_left(&T, disc.tidx), before = bytes_left(&T, 0) - after;
        if (verbose || getenv("ZXD_DBG"))
            printf("  last dropped start point %04X at %.2fs: %u bytes of 5B00-FFFF changed by the fallback; tape data %zu before, %zu after it\n",
                   disc.cpu.pc, disc.t / 3500000.0, d, before, after);
        if (d <= 2048 && before >= 8192 && end_trapped == disc.trapped   /* the ROM loader read nothing more (Druid II) */ && ((size_t)d * 16 <= (after ? after : 32768) || basic_keys /* Dynamite Dan: C800, 218 bytes before the end */) && disc.cpu.pc >= 0x5E00) {   /* not in the screen, printer buffer or system variables */
            cand = &disc; accepted = 1;
            printf("note: using the start point at %04X: the tape that played after it changed only %u bytes (nothing more was loaded)\n", disc.cpu.pc, d);
        }
    }
    if (!accepted && romw_copy && !tape_rom) {
        int rc = run_retry(11, argc, argv, out, 0); if (rc >= 0) return rc; }
    if (!accepted && fb.valid && fb.cpu.pc >= 0x1F3A && fb.cpu.pc <= 0x1F4E && !invert_ear && !pad_tail && !pilot_parity && !slow_tape && !long_gaps && !int_phase && !menu_keys && !basic_keys && !side2) {
        int rc = run_retry(9, argc, argv, out, 0); if (rc >= 0) return rc; }
    if (!accepted && !invert_ear && !pad_tail && !slow_tape && !long_gaps && !int_phase && !menu_keys && !basic_keys && !side2 && !getenv("ZXD_NOINV")) {    /* the --pilot-parity child tries this too */
        int turbo = 0;
        for (size_t i = 0; i < T.nblk; i++)    /* custom-speed data, or pulses in any other form (Dark Star) */
            if ((T.blk[i].data && !T.blk[i].standard) || (T.blk[i].id >= 0x11 && T.blk[i].id <= 0x19)) turbo = 1;
        if (turbo) { int rc = run_retry(0, argc, argv, out, 0); if (rc >= 0) return rc; }
    }
    if (!accepted && !invert_ear && !pad_tail && !pilot_parity && !slow_tape && !long_gaps && !int_phase && !menu_keys && !basic_keys && !side2 && !getenv("ZXD_NOPAD")) {
        int big = 0;
        for (size_t i = 0; i < T.nblk; i++) if (T.blk[i].data && T.blk[i].len >= 16384) big = 1;
        if (big) { int rc = run_retry(1, argc, argv, out, 0); if (rc >= 0) return rc; }
    }
    if (!accepted && !invert_ear && !pad_tail && !pilot_parity && !slow_tape && !long_gaps && !int_phase && !menu_keys && !basic_keys && !side2 && !getenv("ZXD_NOPAR")) {
        int np[2] = { 0, 0 };     /* custom-speed ID11 pilot tones (not at ROM pilot timing), by parity of their length */
        for (size_t i = 0; i < T.nblk; i++)
            if (T.blk[i].id == 0x11 && T.blk[i].pcount && (T.blk[i].pilot < 1950 || T.blk[i].pilot > 2385)) np[T.blk[i].pcount & 1]++;
        if (np[0] && np[1]) { int rc = run_retry(2, argc, argv, out, 0); if (rc >= 0) return rc; }
    }
    if (!accepted && !invert_ear && !pad_tail && !pilot_parity && !slow_tape && !long_gaps && !int_phase && !menu_keys && !basic_keys && !side2 && !getenv("ZXD_NOSLOW")) {
        int tones = 0;    /* custom pilot or marker tones (ID12), where a loader can time a pulse after a fixed delay */
        for (size_t i = 0; i < T.nblk; i++) if (T.blk[i].id == 0x12) tones = 1;
        if (tones) { int rc = run_retry(3, argc, argv, out, 0); if (rc >= 0) return rc; }
    }
    if (!accepted && !invert_ear && !pad_tail && !pilot_parity && !slow_tape && !long_gaps && !int_phase && !menu_keys && !basic_keys && !side2 && !getenv("ZXD_NOGAP")) {
        int gap = 0;      /* a custom-speed block of 1K+ after a short recorded gap (TZX only; tape.c checks the gap) */
        for (size_t i = 1; i < T.nblk; i++)
            if (T.blk[i].data && !T.blk[i].standard && T.blk[i].len >= 1024 && T.blk[i - 1].data && T.blk[i - 1].pause_ms && T.blk[i - 1].pause_ms < 4000) gap = 1;
            else if (T.blk[i].id == 0x12 && T.blk[i - 1].data && T.blk[i - 1].id == 0x10 && T.blk[i - 1].pause_ms && T.blk[i - 1].pause_ms < 100) gap = 1;
        if (gap || tape_tone_lost) { int rc = run_retry(4, argc, argv, out, 0); if (rc >= 0) return rc; }
    }
    int plain = !invert_ear && !pad_tail && !pilot_parity && !slow_tape && !long_gaps && !int_phase && !menu_keys && !basic_keys && !side2;
    size_t tape_total = tape_remaining(&T, 0), tape_read = 0, turbo_left = 0;
    if (accepted) {
        tape_read = tape_total - bytes_left(&T, cand->tidx);
        for (size_t i = 0; i < T.nblk; i++) if (!T.blk[i].standard) turbo_left += block_left(&T, i, cand->tidx);
    }
    /* A "start" with most of the tape unread and turbo blocks still to come may be a crashed loader: an interrupt inside a
       decrypter keyed on R (13 games "started" at EC90, a Speedlock stage).  Try the interrupt at other points of the frame,
       and take a run that reads much more of the tape.  The same when there was no start at all. */
    int early = accepted && cand != &stopc /* a game that ran to a stop marker: Way of the Tiger's own menu */ && turbo_left >= 8192 && tape_read * 2 < tape_total, any_turbo = 0;
    for (size_t i = 0; i < T.nblk; i++) if (T.blk[i].data && !T.blk[i].standard && T.blk[i].len >= 1024) any_turbo = 1;
    if (plain && (early || (!accepted && any_turbo)) && !getenv("ZXD_NOPHASE"))
        for (int k = 5; k < 8; k++) { int rc = run_retry(k, argc, argv, out, early ? tape_read + tape_total / 4 : 0); if (rc >= 0) return rc; }
    /* hardly any of the tape read: perhaps a menu that waits for a key (the Erbe tapes of Barbarian II are all ROM-speed blocks) */
    if (plain && accepted && tape_read * 8 < tape_total && tape_total - tape_read >= 32768 && !getenv("ZXD_NOMENU")) {
        int rc = run_retry(8, argc, argv, out, tape_read + tape_total / 4); if (rc >= 0) return rc; }
    if (!accepted && plain && fb.valid) {      /* Chase HQ (Portuguese): the last two blocks are at the start of side 2 */
        char o2[1100];
        if (other_side(in, o2, sizeof o2)) { int rc = run_retry(10, argc, argv, out, 0); if (rc >= 0) return rc; }
    }
    if (early && tape_read < 10240) {
        fprintf(stderr, "error: the loader stopped at %04X after only %zu of the tape's %zu bytes (a protection stage, not the game)\n",
                cand->cpu.pc, tape_read, tape_total);
        return 1;
    }
    if (!accepted && fb.valid && stops.valid) {
        /* a multi-load game started without a fresh page of code: the converter's key presses at later stop markers
           make it load level after level (Human Killing Machine), so the state at the first stop is the one to keep */
        cand = &stops; accepted = 1; used_fb = 1;
        printf("warning: no clean game-start point was found (the game did not jump into a fresh page of\n"
               "         loaded code).  Using a snapshot of the running game taken when the tape reached its first\n"
               "         stop marker; the output restarts the game from that exact state.\n");
    }
    if (!accepted && fb.valid) {
        cand = &fb; accepted = 1; used_fb = 1;
        printf("warning: no clean game-start point was found (the game did not jump into a fresh page of\n"
               "         loaded code).  Using a snapshot of the running game taken %.1fs after the tape ended;\n"
               "         the output restarts the game from that exact state.\n", 5.0);
    }
    if (!accepted) {
        fprintf(stderr, "tape ended at %.1fs; last tape activity seen by the CPU at %.1fs; stopped at PC=%04X\n",
                tape_end_t / 3500000.0, M.heavy_t / 3500000.0, M.cpu.pc);
        fprintf(stderr, "error: could not find the point where the game starts (loaded %llu ROM-speed blocks).\n"
                        "The tape may use a loader that needs contended-memory timing, a 128K-only feature,\n"
                        "or a multi-load scheme not covered here.\n", (unsigned long long)M.trapped_blocks);
        diagnose(&T, end_err_nr, end_pc, M.nholds, end_trapped);
        return 1;
    }

    Cand cand_s = *cand;
#define cand cand_s
    if (!(cand.pg_writes && (cand.pg_seen & ~1u)) && !lenslok_pass(&cand, rom) && !lenslok_di(&cand, rom)) seccode_pass(&cand, rom);
    if (!(cand.pg_writes && (cand.pg_seen & ~1u))) romkey_pass(&cand, rom, xrom);
    Z80 *z = &cand.cpu;
    unsigned entry = z->pc;
    /* 128K game: it paged RAM banks through port 7FFD.  Every bank other than the fixed 5 and 2 and the one paged at
       C000 (those are in the ordinary memory image) that holds anything is saved as its own 16K block. */
    int k128 = cand.pg_writes && (cand.pg_seen & ~1u), xb[8], nxb = 0;
    if (k128) {
        static const int order[6] = { 0, 1, 3, 4, 6, 7 };
        for (int k = 0; k < 6; k++) {
            int b = order[k]; if (b == (int)cand.pg_cur) continue;
            const uint8_t *p = cand.bk + b * 16384; int any = 0;
            for (int a = 0; a < 16384 && !any; a++) any = p[a] != 0;
            if (any) xb[nxb++] = b;
        }
        g_pg = cand.pg_reg;
        int b7 = cand.pg_cur == 7; for (int k = 0; k < nxb; k++) b7 |= xb[k] == 7;
        unsigned v7 = cand.pg_cur == 7 ? cand.mem[0xE600] : cand.bk[7 * 16384 + 0x2600];
        g_e600 = b7 && v7 ? (int)v7 : -1;
        g_1ffd = (g_pg & 0x1D) == 0;
        if (!(g_pg & 0x10) && !g_1ffd)
            printf("  warning: the game runs with ROM 0 paged (7FFD=%02X); on a +3 the ROM paged then depends on port 1FFD\n", (unsigned)g_pg);
        printf("128K game: %d RAM bank(s) besides the fixed ones (%d..) hold data; bank %d is paged in at C000, 7FFD=%02X\n",
               nxb, nxb ? xb[0] : 0, cand.pg_cur, cand.pg_reg);
    }
    /* A 48K game must see a 48K machine in 128 mode too.  FLAGS bit 4 (set in 128 BASIC, and by this emulator for
       "128K only" BASIC loaders) makes the +2's interrupt routine scan the keypad, which crashes games that use the ROM
       interrupt with their own data there (Gunrunner, Leviathan, Exodus): captured system variables get it cleared.
       Paging is locked by the BASIC loader (below). */
    if (!k128 && z->iyh == 0x5C && z->iyl == 0x3A) cand.mem[0x5C3B] &= 0xEF;
    /* The game may look for a 128K by its ROM: LD A,(1540); CP "S": "Sinclair" in the 48K ROM, "Amstrad" in the +2/+3 (Intensity,
       Madballs, Typhoon), and then go for 128K data this TAP does not have.  Such a load gets the 48K ROM's byte as a constant. */
    if (!k128)
        for (unsigned a = 0x5B00; a < 0xFFFC; a++)
            if (cand.mem[a] == 0x3A && cand.mem[a + 2] == 0x15 && cand.mem[a + 1] >= 0x40 && cand.mem[a + 1] <= 0x54 && cand.mem[a + 3] == 0xFE) {
                printf("  note: the 128K check at %04X (LD A,(%04X); CP %02X) now always sees the 48K ROM\n", a, 0x1500 + cand.mem[a + 1], cand.mem[a + 4]);
                cand.mem[a] = 0x3E; cand.mem[a + 1] = M.rom[0x1500 + cand.mem[a + 1]]; cand.mem[a + 2] = 0x00;
            }
    /* the same by the spare area of the 48K ROM: LD A,(386E); CP FF (Eliminator; the +2 ROM has its keypad routine there) */
    if (!k128 && M.rom[0x386E] == 0xFF)
        for (unsigned a = 0x5B00; a < 0xFFFC; a++)
            if (!memcmp(cand.mem + a, "\x3A\x6E\x38\xFE\xFF", 5)) {
                printf("  note: the 128K check at %04X (LD A,(386E); CP FF) now always sees the 48K ROM\n", a);
                cand.mem[a] = 0x3E; cand.mem[a + 1] = 0xFF; cand.mem[a + 2] = 0x00;
            }
    /* Tai-Pan 128k: LD A,0F; OUT (C),A; IN A,(C); CP E5; RET Z; RST 0 - AY register 15 must still hold what the original loader
       left there, else reset.  A copy check: it now always returns. */
    for (unsigned a = 0x5B00; a < 0xFFF6; a++)
        if (cand.mem[a] == 0x3E && cand.mem[a + 1] == 0x0F && cand.mem[a + 2] == 0xED && cand.mem[a + 3] == 0x79 && cand.mem[a + 4] == 0xED &&
            cand.mem[a + 5] == 0x78 && cand.mem[a + 6] == 0xFE && cand.mem[a + 8] == 0xC8 && cand.mem[a + 9] == 0xC7) {
            printf("  note: the copy check at %04X (AY register 15 must be %02X, else reset) is switched off\n", a, cand.mem[a + 7]);
            cand.mem[a + 8] = 0xC9;
        }
    /* reference run: the captured original itself, running on from its start (a 128K game on the 128K ROMs when they are given) */
    RunRes ref = {0};
    const char *ref1 = k128 && !rom0 && xrom && xrom0 ? xrom : rom, *ref0 = k128 && !rom0 && xrom && xrom0 ? xrom0 : rom0;
    ref_run(&cand, k128, ref1, ref0, NULL, 0, &ref);
    Range r;
    if (find_code_range(&M, &cand, &r)) { fprintf(stderr, "error: no loaded machine code found\n"); diagnose(&T, end_err_nr, end_pc, M.nholds, end_trapped); return 1; }
    if (used_fb) {   /* a snapshot of a loader that never finished is worthless: say so instead of writing it */
        size_t tape_bytes = 0;
        for (size_t i = 0; i < T.nblk; i++) if (T.blk[i].data) tape_bytes += T.blk[i].len;
        if (((size_t)(r.hi - r.lo + 1) + (size_t)nxb * 16384) * 4 < tape_bytes && r.hi - r.lo + 1 >= 16000) {
            /* a whole game part is in memory and the tape still holds several times that much: the game loads the
               rest while it runs (levels), or it is a 128K game.  One TAP can not hold that. */
            printf("skip: multi-load or 128K game.  The first part (%d bytes) loads, but the tape holds %zu bytes in\n"
                   "      all and the game appears to go back to the tape for the rest while it plays (levels, or 128K banks).\n"
                   "      That can not be made into a single 48K TAP.\n", r.hi - r.lo + 1, tape_bytes);
            free(weak.mem); free(strong.mem); free(fb.mem);
            return 3;
        }
        if (((size_t)(r.hi - r.lo + 1) + (size_t)nxb * 16384) * 4 < tape_bytes) {
            fprintf(stderr, "error: the tape finished playing but only %d bytes of its %zu bytes of data ended up in memory.\n"
                            "The protection loader got stuck (stopped at PC=%04X, SP=%04X) before loading the game, so no\n"
                            "usable output can be made.  Run again with -v to see where the loader stalled.\n",
                    r.hi - r.lo + 1, tape_bytes, z->pc, z->sp);
            diagnose(&T, end_err_nr, end_pc, M.nholds, end_trapped);
            free(weak.mem); free(strong.mem); free(fb.mem);
            return 1;
        }
    }
    if (entry >= 0x5E00 && entry < (unsigned)r.lo && (unsigned)r.lo - entry <= 0x2000) {
        /* the game starts below the code it loaded and has changed bytes there (International 3D Tennis: entry 8000,
           code from 8401): without them the TAP only works when the same bytes happen to be in memory already */
        int chg = 0;
        for (unsigned a = entry; a < (unsigned)r.lo; a++) chg += cand.mem[a] != M.boot_mem[a];
        if (chg) { printf("  note: the saved range now starts at the entry point %04X (was %04X; %d changed bytes there)\n", entry, r.lo, chg); r.lo = (int)entry; }
    }
    int scr = k128 && r.lo < 0x6000 ? 0 : screen_loaded(&M, &cand);   /* 128K with the code from 5E00: no BASIC room for the extra header */
    if (!scr && !k128 && g_romkey) { scr = 1; printf("  note: the start was moved past the decryption, so the screen the game shows then is saved too\n"); }
    if (!scr) {      /* unless the game reads it: a key summed over the display (Deflektor), data in the display, or a picture it copies (Skull & Crossbones (The Hit Squad)) */
        int n = 0;
        for (unsigned a = 0x4000; a < 0x5B00; a++) n += live[a] && cand.mem[a] != M.boot_mem[a];
        if (n >= 16) { scr = 1; printf("  note: the game reads %d bytes of the screen before it draws there, so the screen is saved too\n", n); }
    }
    unsigned sp = z->sp;
    int need_stub = z->im != 1 || z->i != 0x3f || k128;

    /* Everything the game owns below 5E00 (printer buffer, system variables, the area after them) cannot be
       loaded by LOAD "" CODE without wrecking the BASIC session.  Store it after the main code and let a
       small routine copy it into place once everything has loaded, then restore the CPU registers. */
    {   /* every changed byte above the main cluster belongs to the game (or its loader remnants): keep it if we can */
        int lastchg = -1;
        for (int a = r.hi + 1, cur = r.hi; a < 0x10000; a++) {      /* follow changes that are within 2K of each other */
            if (cand.mem[a] != M.boot_mem[a]) { lastchg = a; cur = a; }
            else if (a - cur > 0x800) break;
        }
        if (lastchg > r.hi) {
            LR t1 = {0x5B00, 0x5DFF}, t2 = {-1, -1};
            uint8_t tb[220]; size_t tl = 0; unsigned ta = 0;
            if (build_routine(tb, &tl, &ta, (unsigned)lastchg, t1, t2, z, entry)) {
                printf("  note: extended the saved range from %04X to %04X to keep %d changed bytes above it\n",
                       r.hi, lastchg, lastchg - r.hi);
                r.hi = lastchg;
            }
        }
        /* the game's stack (Macadam Bumper: SP=FDE2, code ends at F619) or the JR at FFFF of its interrupt routine
           (Thanatos: IM 2, vector FFFF) lies above the saved range: save everything up to there, even when that leaves no room for
           the relocator above the code (then the dead-stack loader is used) */
        int need = -1;
        if (sp && (int)sp > r.hi) for (unsigned a = sp; a < 0x10000 && a < sp + 256; a++) if (cand.mem[a] != M.boot_mem[a]) need = (int)a;
        if (z->im == 2) {
            unsigned v = (unsigned)z->i * 256 + 255, t = cand.mem[v] | cand.mem[(v + 1) & 0xFFFF] << 8;
            for (unsigned a = t; a < 0x10000 && a < t + 3; a++) if ((int)a > r.hi && cand.mem[a] != M.boot_mem[a] && (int)a > need) need = (int)a;
        }
        for (int a = 0xFFFF; a > r.hi && a > need; a--) if (live[a] && cand.mem[a] != M.boot_mem[a]) need = a;
        if (need > r.hi) {
            printf("  note: the saved range now ends at %04X (was %04X): the game's stack or interrupt routine is above the code\n", need, r.hi);
            r.hi = need;
        }
    }
    {   /* changed memory between the BASIC area and the main block: the game's stack (Chaos: SP=78F3, code from 7D00; without it
           the first RET of the game jumps to 0), whatever else it keeps from 6000 up, and 5E00-5FFF when the game uses it */
        unsigned lo = (unsigned)r.lo;
        for (unsigned a = 0x6000; a < (unsigned)r.lo; a++) if (cand.mem[a] != M.boot_mem[a]) { lo = a; break; }
        if (sp >= 0x5E00 && sp < lo)
            for (unsigned a = sp; a < lo && a < sp + 256; a++) if (cand.mem[a] != M.boot_mem[a]) { lo = sp; break; }
        for (unsigned a = 0x5E00; a < lo; a++) if (cand.mem[a] != M.boot_mem[a] && live[a]) { lo = 0x5E00; break; }
        if (lo < (unsigned)r.lo) {
            printf("  note: the saved range now starts at %04X (was %04X): the game's stack or data is below the code\n", lo, r.lo);
            r.lo = (int)lo;
        }
    }
    if (z->im == 2 && z->i < 0x40 && p3rom && (!k128 || (cand.pg_reg & 0x10))) {
        /* The interrupt vector is read from the 48 BASIC ROM at I*256+FF.  Tomahawk: I=39, 39FF holds FF FF in the 48K and +2 ROMs,
           so its routine is reached through the JR at FFFF; the +3's ROM uses that spare space for its own code (00 21 there:
           the game jumps into BASIC).  Choose an I that gives the same vector on every model: first another ROM page where all
           the ROMs agree (Tomahawk: 3B, FF FF in all three), else a page of the saved RAM that holds the same bytes and that the
           game never writes, else two such bytes made in free space, else a JP in free space that a page's own bytes point to.
           RAM pages 80-BF first: never paged out and not contended (I at 40-7F, or C0-FF on a 128K, can crash a 128K machine). */
        uint8_t p3r[16384], x1[16384]; int have_x1 = 0;
        unsigned v = (unsigned)z->i * 256 + 255;
        uint8_t w0 = M.rom[v], w1 = v + 1 < 0x4000 ? M.rom[v + 1] : cand.mem[v + 1];     /* I=3F: the high byte is RAM at 4000 */
        int pick = -1, made = 0; unsigned jpat = 0, tgt = w0 | w1 << 8;
        if (!rom_part(p3rom, 3, p3r)) {
            if (xrom && !rom_part(xrom, -1, x1)) have_x1 = 1;
            if (p3r[v] == w0 && (v + 1 >= 0x4000 || p3r[v + 1] == w1)) pick = z->i;            /* the same on the +3: nothing to do */
            for (unsigned pg = 0; pg < 0x40 && pick < 0; pg++) {
                unsigned a = pg * 256 + 255;
                if (a + 1 >= 0x4000) continue;
                if (M.rom[a] == w0 && M.rom[a + 1] == w1 && p3r[a] == w0 && p3r[a + 1] == w1 && (!have_x1 || (x1[a] == w0 && x1[a + 1] == w1))) {
                    pick = (int)pg;
                    printf("  note: the interrupt vector is read from the ROM at %04X (%02X %02X), which holds other bytes on a +3; I=%02X reads\n"
                           "        the same bytes from the ROM at %04X on every model\n", v, w0, w1, pick, a);
                }
            }
            for (int pass = 0; pass < 2 && pick < 0; pass++)
                for (unsigned pg = pass ? 0xC0 : 0x80; pg <= (pass ? 0xFEu : 0xBFu) && pick < 0; pg++) {
                    if (pass && k128) break;
                    unsigned a = pg * 256 + 255;
                    if ((int)a < r.lo || (int)a + 1 > r.hi) continue;
                    if (cand.mem[a] == w0 && cand.mem[a + 1] == w1 && !wrote[a] && !wrote[a + 1]) pick = (int)pg;
                }
            for (int pass = 0; pass < 2 && pick < 0; pass++)
                for (unsigned pg = pass ? 0xC0 : 0x80; pg <= (pass ? 0xFEu : 0xBFu) && pick < 0; pg++) {
                    if (pass && k128) break;
                    unsigned a = pg * 256 + 255, lo = a - 16, hi = a + 17;
                    if ((int)lo < r.lo || (int)hi > r.hi) continue;
                    int ok = 1;
                    for (unsigned b = lo; b <= hi && ok; b++) ok = !live[b] && !wrote[b] && cand.mem[b] == cand.mem[lo];
                    if (ok) { pick = (int)pg; made = 1; cand.mem[a] = w0; cand.mem[a + 1] = w1; }
                }
            for (int pass = 0; pass < 2 && pick < 0; pass++)
                for (unsigned pg = pass ? 0xC0 : 0x80; pg <= (pass ? 0xFEu : 0xBFu) && pick < 0; pg++) {
                    if (pass && k128) break;
                    unsigned a = pg * 256 + 255, w = cand.mem[a] | cand.mem[a + 1] << 8;
                    if (wrote[a] || wrote[a + 1] || w < 0x5E00 || (int)w - 16 < r.lo || (int)w + 19 > r.hi) continue;
                    if (k128 && w >= 0xC000) continue;
                    int ok = !(a + 1 >= w - 16 && a <= w + 18);
                    for (unsigned b = w - 16; b <= w + 18 && ok; b++) ok = !live[b] && !wrote[b] && cand.mem[b] == cand.mem[w - 16];
                    if (ok) { pick = (int)pg; jpat = w; cand.mem[w] = 0xC3; cand.mem[w + 1] = (uint8_t)tgt; cand.mem[w + 2] = (uint8_t)(tgt >> 8); }
                }
            if (pick < 0) printf("  warning: the interrupt vector is read from the ROM at %04X, which holds other bytes on a +3, and no other\n"
                                 "        page gives the same vector: the game will not start the same way on a +3\n", v);
            else if (pick >= 0x40 && jpat)
                printf("  note: the interrupt vector is read from the ROM at %04X (to %04X), other bytes on a +3; I=%02X reads %04X from RAM,\n"
                       "        where the TAP puts JP %04X (free space the game never touched)\n", v, tgt, pick, jpat, tgt);
            else if (pick >= 0x40)
                printf("  note: the interrupt vector is read from the ROM at %04X (%02X %02X), other bytes on a +3; I=%02X reads them from RAM\n"
                       "        at %04X%s\n", v, w0, w1, pick, pick * 256 + 255, made ? ", where the TAP stores them (free space the game never touched)" : "");
            if (pick >= 0) cand.cpu.i = (uint8_t)pick;
        }
    }
    if (p3rom && (cand.mem[0x5C3B] & 0x10) && (z->im == 1 || z->i < 0x40 || k128) && !(k128 && cand.mem[0x5B5C] == cand.pg_reg)) {
        /* FLAGS bit 4 (128 mode) makes the +3's 48 BASIC ROM call its disk-motor routine at 387F from every interrupt: it pages
           RAM by BANKM (5B5C) with OUT 7FFD, counts E600 down and may write 1FFD.  The captured system variables keep that bit,
           but not a BANKM that matches the game's paging (Samurai Warrior: 7FFD=10, BANKM=00, so ROM 0 comes in and the game
           crashes; The Planets, Road Blasters).  The 48K ROM never reads the bit, the +2's ROM only scans the keypad for it.
           Not for a 128K game whose BANKM matches its paging: the ROM then pages back what is there, and the game may need the bit
           (Pac-Land 128k stops in 128 mode without it) */
        cand.mem[0x5C3B] &= (uint8_t)~0x10;
        printf("  note: FLAGS bit 4 is cleared: on a +3 it makes the ROM's interrupt routine page memory by BANKM\n");
    }
    if (p3rom && (!k128 || (cand.pg_reg & 0x10))) {
        /* The same for an I the game sets itself after the start (Mikie: IM 2 / LD A,39 / LD I,A at 9EC8; 39FF holds FF FF in the
           48K and +2 ROMs, other bytes on the +3): each LD A,n ... LD I,A in the saved code with such an n gets a ROM page where all
           the ROMs hold the same two bytes */
        uint8_t p3r[16384], x1[16384]; int have_x1 = 0;
        if (!rom_part(p3rom, 3, p3r)) {
            if (xrom && !rom_part(xrom, -1, x1)) have_x1 = 1;
            for (int a = r.lo; a + 1 <= r.hi; a++) {
                if (cand.mem[a] != 0xED || cand.mem[a + 1] != 0x47) continue;
                int at = -1;                  /* LD A,n right before, or with IM 2 / DI / IM 1 between */
                for (int back = 2; back <= 6 && at < 0; back += 2) {
                    int b = a - back;
                    if (b < r.lo) break;
                    if (cand.mem[b] == 0x3E) { int ok = 1;
                        for (int q = b + 2; q < a && ok; q += 2)
                            ok = cand.mem[q] == 0xED && (cand.mem[q + 1] == 0x5E || cand.mem[q + 1] == 0x56);
                        if (ok) at = b + 1; }
                    else if (back == 2 && cand.mem[a - 1] == 0xF3 && a - 3 >= r.lo && cand.mem[a - 3] == 0x3E) at = a - 2;
                }
                /* LD A,r (DI) LD I,A with LD r,n shortly before: Street Hawk, LD C,39 at A985 ... LD A,C / DI / LD I,A at A997 */
                for (int b = a - 1, k = 0; at < 0 && k < 2 && b >= r.lo; b--, k++) {
                    uint8_t o = cand.mem[b];
                    if (o == 0xF3) continue;
                    if (o >= 0x78 && o <= 0x7D) {
                        uint8_t ld = (uint8_t)(0x06 + 8 * (o - 0x78));            /* LD B,n 06 / C 0E / D 16 / E 1E / H 26 / L 2E */
                        for (int c = b - 2; c >= r.lo && c >= b - 24 && at < 0; c--)
                            if (cand.mem[c] == ld && cand.mem[c + 1] < 0x3F) at = c + 1;
                    }
                    break;
                }
                if (at < 0) continue;
                unsigned n = cand.mem[at], v = n * 256 + 255;
                if (n >= 0x3F) continue;      /* 3FFF/4000: the high byte is RAM, and 3FFF is the same in all the ROMs */
                uint8_t w0 = M.rom[v], w1 = M.rom[v + 1];
                if (p3r[v] == w0 && p3r[v + 1] == w1 && (!have_x1 || (x1[v] == w0 && x1[v + 1] == w1))) continue;
                int pick = -1;
                for (unsigned pg = 0; pg < 0x3F && pick < 0; pg++) {
                    unsigned b = pg * 256 + 255;
                    if (M.rom[b] == w0 && M.rom[b + 1] == w1 && p3r[b] == w0 && p3r[b + 1] == w1 && (!have_x1 || (x1[b] == w0 && x1[b + 1] == w1)))
                        pick = (int)pg;
                }
                if (pick < 0) { printf("  warning: the game sets I=%02X at %04X; the ROM at %04X holds other bytes on a +3, and no ROM page has the same\n", n, at - 1, v); continue; }
                cand.mem[at] = (uint8_t)pick;
                printf("  note: the game sets I=%02X at %04X; the ROM at %04X (%02X %02X) holds other bytes on a +3, so the TAP sets I=%02X,\n"
                       "        the same bytes on every model\n", n, at - 1, v, w0, w1, pick);
            }
        }
    }
    if (p3rom) {
        /* A wait for the floating bus with the interrupts off (Street Hawk at 969C: LD A,28 / IN A,(FF) / INC A / RET NZ / JR -8;
           Short Circuit at 883B: ... INC A / JR Z,-7 / RET) never ends on a +3, where port FF always reads FF.  On a +3 only, the
           TAP makes its IN a RET (LD A,28 / RET): there is no beam to wait for.  On a 48K and +2 the game is left as it is */
        for (int a = r.lo; a + 7 <= r.hi; a++) {
            uint8_t *p = cand.mem + a;
            if (p[0] != 0x3E || p[2] != 0xDB || p[3] != 0xFF || p[4] != 0x3C) continue;
            int kind = p[5] == 0xC0 && p[6] == 0x18 && p[7] == 0xF8 ? 1 : p[5] == 0x28 && p[6] == 0xF9 && p[7] == 0xC9 ? 2 : 0;
            if (!kind || g_np3fix >= 32) continue;
            g_p3fix[g_np3fix].addr = (uint16_t)(a + 2); g_p3fix[g_np3fix].val = 0xC9; g_np3fix++;
            printf("  note: a wait for the floating bus at %04X never ends on a +3 (port FF reads FF there): on a +3 the TAP makes\n"
                   "        it return at once\n", a);
            a += 7;
        }
    }
    LR la = {0x5B00, 0x5DFF}, lb = {-1, -1};          /* first choice: the whole 768 bytes, exactly as captured */
    int reloc = 0;
    unsigned reloc_addr = 0, lenA = 0, lenB = 0;
    uint8_t rbuf[220]; size_t rlen = 0;
    if (build_routine(rbuf, &rlen, &reloc_addr, (unsigned)r.hi, la, lb, z, entry)) reloc = 1;
    else {                                            /* not enough free RAM: only the bytes that changed */
        la.lo = la.hi = lb.lo = lb.hi = -1;
        for (int a = 0x5B00; a < 0x5C00; a++)
            if (cand.mem[a] != M.boot_mem[a]) { if (la.lo < 0) la.lo = a; la.hi = a; }
        if (M.first_ram_seen)
            for (int a = 0x5CCB; a < 0x5E00; a++)
                if (cand.mem[a] != M.first_ram_mem[a]) { if (lb.lo < 0) lb.lo = a; lb.hi = a; }
        /* only the bytes changed since the tape's own BASIC ran: wrong when the game starts in that BASIC program
           (salentan: code at 5D2D inside the original BASIC, which the generated BASIC replaces).  Then the
           dead-stack loader, which reads all of 5B00-5DFF from tape, is used instead.
           The same when the game's stack is in 5B00-5DFF (The Great Fire of London: SP=5C7B, in the system variables, which its
           calls to the ROM's BEEP also need): the system variables are not among the changed bytes. */
        if (!(entry >= 0x5B00 && entry < 0x5E00) && !(sp >= 0x5B00 && sp < 0x5E00)
            && build_routine(rbuf, &rlen, &reloc_addr, (unsigned)r.hi, la, lb, z, entry)) reloc = 1;
    }
    if (!scr && !(k128 && r.lo < 0x6000)) {
        /* a little picture the game does not draw again: it draws its title over what the loader left (Three Weeks in
           Paradise 128k: a black screen with a line of grass), and without the screen the ROM's "Bytes:" messages stay there.
           Not with the loader in the dead stack below: an extra screen block breaks it (Bustout, Stormbringer 128k) */
        int low = 0, n = 0;
        if (!reloc) for (int a = 0x5B00; a < 0x5E00; a++) if (cand.mem[a] != M.boot_mem[a]) { low = 1; break; }
        for (unsigned a = 0x4000; a < 0x5800; a++) n += cand.mem[a] != M.boot_mem[a];
        if (!low && n >= 16) { scr = 1; printf("  note: the game starts with %d bytes of picture on the screen, so the screen is saved too\n", n); }
    }
    /* No room above the code (game fills RAM to the top): use the dead stack space below the game's SP instead */
    int dmode = 0, lowskip = 0, lowonly = 0, split = 0, gapmode = 0, inhole = 0;   /* gapmode: the loader sits in free RAM just below the code */
    uint8_t bimg[128]; size_t blen = 0; unsigned split_lo = 0;   /* split: boot stage at 4000 that reads split_lo-5DFF, then jumps to the stage in the dead stack */
    unsigned d0 = 0, dend = 0, stub_entry = 0;
    uint8_t dimg[256]; size_t dlen = 0;
    if (!reloc) {
        int need_low = 0;
        for (int a = 0x5B00; a < 0x5E00; a++) if (cand.mem[a] != M.boot_mem[a]) { need_low = 1; break; }
        if (need_low) {
            /* 128K: game data between 5E00 and a main block that starts at 6000 or below is loaded by the loader too
               (Arkanoid II 128k keeps 505 bytes at 5E00-5FFF; without them it resets) */
            /* the same for 48K captures: 128 BASIC needs more workspace below CLEAR than the ~200 bytes left by code at 5E00 (Star Paws) */
            if (r.lo > 0x5E00 && r.lo <= 0x6000)
                for (int a = 0x5E00; a < r.lo; a++) if (cand.mem[a] != M.boot_mem[a]) { r.lo = 0x5E00; break; }
            if (r.lo == 0x5E00) g_dxtra = 0x200;
            g_lowin = 1;      /* the loader reads 5B00-5BFF itself: BASIC never loads into the printer buffer, so the TAP also loads in 128 mode */
            unsigned top = sp ? sp : 0x10000;
            size_t probe = build_dead_stub(dimg, 0, z, entry);
            int dead = top >= 0x4000 + probe && top <= 0x10000 && !live_in(top - (unsigned)probe, top - 1);
            if (!dead && top >= 0x4000 + probe) printf("  note: the space below the game's stack (SP=%04X) is in use: the loader goes elsewhere\n", sp);
            if (dead) {
                unsigned base = top - (unsigned)probe;
                /* the loader must not sit in the area it reads from tape (5C00-5DFF, plus 5B00-5BFF and 5E00-5FFF on 128K) */
                unsigned ld_hi = 0x5DFF + g_dxtra;
                if (top - 1 < 0x5C00 || base > ld_hi) {
                    if (g_lowin && top > 0x5B00 && base < 0x5C00) {
                        /* 48K, the dead stack is in the printer buffer.  BASIC must not load there (in 128 mode it holds the
                           ROM's paging code), so it loads a boot stage into screen memory instead.  That reads the whole
                           block from split_lo to 5DFF, which already holds the second stage at the dead-stack spot; the
                           second stage loads the screen (over the boot stage), restores the registers and starts the game. */
                        split = 1; split_lo = base < 0x5B00 ? base : 0x5B00;
                        d0 = base; dend = top - 1;
                        dlen = build_loader(dimg, d0, z, entry, 0x4000, scr ? split_lo - 0x4000 : 0, 0);
                        blen = build_loader(bimg, 0x4000, z, entry, split_lo, 0x5E00 + g_dxtra - split_lo, d0 + DSTACKTOP);
                        stub_entry = 0x4000 + DSTACKTOP;
                        dmode = 1;
                    } else {
                    if (g_lowin && top > 0x5B00 && base < 0x5C00) { g_lowin = 0; probe = build_dead_stub(dimg, 0, z, entry); base = top - (unsigned)probe; }   /* the loader itself sits in 5B00-5BFF: it can not load over itself */
                    d0 = base; dend = top - 1; dlen = build_dead_stub(dimg, d0, z, entry);
                    stub_entry = d0 + DSTACKTOP;
                    dmode = 1;
                    }
                } else if (g_lowin && base >= 0x5B00 && r.lo == 0x5E00 && top - 1 > ld_hi && top <= 0x6800) {
                    /* code from 5E00 and the game's stack a little above 5FFF (Monty Is Innocent, Top Gun): the loader's
                       block grows up to the stack so that the second stage can travel in it; the main block starts there */
                    g_dxtra = top - 0x5E00;
                    split = 1; split_lo = 0x5B00;
                    d0 = base; dend = top - 1;
                    dlen = build_loader(dimg, d0, z, entry, 0x4000, scr ? split_lo - 0x4000 : 0, 0);
                    blen = build_loader(bimg, 0x4000, z, entry, split_lo, 0x5E00 + g_dxtra - split_lo, d0 + DSTACKTOP);
                    stub_entry = 0x4000 + DSTACKTOP;
                    dmode = 1;
                } else if (g_lowin && base >= 0x5B00 && top - 1 <= ld_hi) {
                    /* the dead stack is inside the block the loader reads (the game's stack is in the system variables or
                       the BASIC area: I, Ball; Time Flies): the same two stages, the second one travels inside that block */
                    split = 1; split_lo = 0x5B00;
                    d0 = base; dend = top - 1;
                    dlen = build_loader(dimg, d0, z, entry, 0x4000, scr ? split_lo - 0x4000 : 0, 0);
                    blen = build_loader(bimg, 0x4000, z, entry, split_lo, 0x5E00 + g_dxtra - split_lo, d0 + DSTACKTOP);
                    stub_entry = 0x4000 + DSTACKTOP;
                    dmode = 1;
                }
            }
            if (!dmode && r.lo > 0x5E00) {
                /* free RAM between the game's own data just above 5E00 (often its stack) and the main code: the
                   loader sits there and reads 5B00 up to the end of that data itself (Dun Darach: stack at 5E1F, code
                   from 68E6; Sweevo's World: code from 60BE and data in the printer buffer) */
                unsigned lowtop = 0x5E00;
                for (unsigned a = 0x5E00; a < (unsigned)r.lo; a++) if (cand.mem[a] != M.boot_mem[a]) lowtop = a + 1;
                unsigned ox = g_dxtra; int olw = g_lowin;
                g_dxtra = lowtop - 0x5E00; g_lowin = 1;
                size_t pr = build_dead_stub(dimg, 0, z, entry);
                if ((unsigned)r.lo >= lowtop + pr) {
                    d0 = (unsigned)r.lo - (unsigned)pr; dend = (unsigned)r.lo - 1; dlen = build_dead_stub(dimg, d0, z, entry);
                    stub_entry = d0 + DSTACKTOP; dmode = 1; gapmode = 1;
                } else { g_dxtra = ox; g_lowin = olw; }
            }
            if (!dmode && !k128) {
                /* a run of one byte value inside the saved memory that the game does not read before writing it (Super Bowl: code right up
                   to the stack at FFFF) */
                probe = build_dead_stub(dimg, 0, z, entry);
                unsigned from = (unsigned)r.lo > 0x5E00 + g_dxtra ? (unsigned)r.lo : 0x5E00 + g_dxtra, run = 0;
                for (unsigned a = (unsigned)r.hi; a >= from; a--) {
                    run = live[a] ? 0 : run && cand.mem[a] == cand.mem[a + 1] ? run + 1 : 1;
                    if (run >= probe) {
                        d0 = a; dend = a + (unsigned)probe - 1; dlen = build_dead_stub(dimg, d0, z, entry);
                        stub_entry = d0 + DSTACKTOP; dmode = 1; inhole = 1;
                        break;
                    }
                }
            }
            if (!dmode && !(entry >= 0x4000 && entry < 0x5B00)) {
                /* the display can hold the loader (128K games; Dan Dare III: 5E0E-FFBF all in use).  A screen that is saved loads first and the
                   loader over it, so it goes where the game does not read the display before drawing there (Rock 'n Wrestle: the top) */
                probe = build_dead_stub(dimg, 0, z, entry);
                unsigned at = 0x4000;
                if (!k128 && scr) while (at + (unsigned)probe <= 0x5B00 && live_in(at, at + (unsigned)probe - 1)) at++;
                if (at + (unsigned)probe > 0x5B00) {      /* it reads all of it: where that is fewest bytes, if system variables would be lost otherwise */
                    int nd = 0, best = 1 << 30;
                    if (M.first_ram_seen) for (int a = 0x5CCB; a < 0x5E00; a++) nd += cand.mem[a] != M.first_ram_mem[a];
                    int pb = 0;
                    for (int a = 0x5B00; a < 0x5C00; a++) pb |= cand.mem[a] != M.boot_mem[a];
                    if (!pb) nd++;      /* nothing in the printer buffer to save as a block of its own: all of 5C00-5DFF would be lost (Dan Dare III (Dro Soft)) */
                    if (nd) for (unsigned p = 0x4000; p + (unsigned)probe <= 0x5B00; p++) {
                        int n = 0;
                        for (unsigned a = p; a < p + (unsigned)probe; a++) n += live[a];
                        if (n < best) { best = n; at = p; }
                    }
                    if (nd) printf("  note: the loader overwrites %d bytes of the picture that the game reads\n", best);
                }
                if (at + (unsigned)probe <= 0x5B00) {
                    d0 = at; dend = at + (unsigned)probe - 1; dlen = build_dead_stub(dimg, d0, z, entry);
                    stub_entry = d0 + DSTACKTOP; dmode = 1;
                }
            }
            if (!dmode && k128 && probe <= 0x100) {      /* last resort: the loader lives in the printer buffer (its game data is not saved) */
                g_lowin = 0; d0 = 0x5C00 - (unsigned)probe; dend = 0x5BFF; dlen = build_dead_stub(dimg, d0, z, entry);
                stub_entry = d0 + DSTACKTOP; dmode = 1; lowskip = 1;
            }
            if (!dmode && !k128) {      /* no room for any relocator: save the printer-buffer part as an ordinary CODE block */
                la.lo = la.hi = -1;
                for (int a = 0x5B00; a < 0x5C00; a++)
                    if (cand.mem[a] != M.boot_mem[a]) { if (la.lo < 0) la.lo = a; la.hi = a; }
                if (la.lo >= 0) {
                    lowonly = 1; lb.lo = lb.hi = -1;
                    unsigned nd = 0;
                    if (M.first_ram_seen) for (int a = 0x5CCB; a < 0x5E00; a++) nd += cand.mem[a] != M.first_ram_mem[a];
                    printf("  note: the game keeps code/data at %04X-%04X (printer buffer); it is saved as its own CODE block\n", la.lo, la.hi);
                    if (nd) printf("  note: %u changed system-variable bytes (5CCB-5DFF) are not restored; there is no free RAM for a restorer\n", nd);
                }
            }
            if (!dmode && !lowonly)
                fprintf(stderr, "warning: game memory below 5E00 needs relocating but there is no free RAM above the "
                                "code (ends at %04X) and no room below the stack (SP=%04X): it is NOT saved\n", r.hi, sp);
        }
        if (dmode) { la.lo = la.hi = lb.lo = lb.hi = -1; if (g_dxtra && !gapmode) r.lo += (int)g_dxtra; }
        else { g_dxtra = 0; g_lowin = 0; }
    }
    lenA = la.lo >= 0 ? (unsigned)(la.hi - la.lo + 1) : 0;
    lenB = lb.lo >= 0 ? (unsigned)(lb.hi - lb.lo + 1) : 0;
    {   /* changed memory the saved ranges do not cover */
        unsigned stray = 0, first = 0;
        for (int a = 0x5E00 + (dmode ? (int)g_dxtra : 0); a < 0x10000; a++)     /* 5E00-5FFF is in the loader's block with g_dxtra */
            if ((a < r.lo || a > r.hi) && cand.mem[a] != M.boot_mem[a]) { if (!stray) first = (unsigned)a; stray++; }
        if (stray) printf("  note: %u changed bytes outside the saved range (first at %04X) are not restored\n", stray, first);
    }
    printf("Game start state captured at %.1fs of emulated time\n", cand.t / 3500000.0);
    printf("Tape data read before the start: %zu of %zu bytes\n", tape_total - bytes_left(&T, cand.tidx), tape_total);
    printf("  Machine code: %04X-%04X (%d bytes)\n", r.lo, r.hi, r.hi - r.lo + 1);
    printf("  Entry point (RANDOMIZE USR): %u (%04X)\n", entry, entry);
    printf("  Screen block: %s   IM %d  I=%02X  SP=%04X  interrupts %s\n", scr ? "yes" : "no",
           z->im, z->i, sp, z->iff1 ? "enabled" : "disabled");
    if (entry < (unsigned)r.lo || entry > (unsigned)r.hi)
        printf("  note: entry point is outside the detected code range\n");
    if (dmode)
        printf("  RAM is full to the top, so a loader at %04X-%04X (%s) loads the\n"
               "  system-variable area %04X-%04X from tape, restores all CPU registers and starts the game\n", d0, dend,
               !split && !gapmode && d0 < 0x5B00 && !(z->sp > dend && z->sp <= dend + 16) ? "in screen memory, which the game draws over" : split ? "in the unused stack space below SP, started by a boot loader in screen memory" : gapmode ? "in free RAM just below the code" : inhole ? "in memory the game does not use yet" : "in the unused stack space below SP",
               g_lowin ? 0x5B00 : 0x5C00, 0x5DFF + g_dxtra);
    if (reloc)
        printf("  Relocator at %04X restores %s%s%s and all CPU registers (appended to the code block)\n", reloc_addr,
               la.lo >= 0 ? (la.lo == 0x5B00 && la.hi == 0x5DFF ? "memory 5B00-5DFF incl. system variables" : "5B00-5BFF") : "",
               la.lo >= 0 && lb.lo >= 0 ? " + " : "", lb.lo >= 0 ? "5CCB-5DFF" : "");

    /* A loader that lives in screen memory (a stack in the display) must not be overwritten by the screen block:
       then the screen is loaded first, as before.  Otherwise it goes last so the "Bytes:" messages do not stay on it. */
    int scr_first = 0;
    if (!scr && !split && entry >= 0x4000 && entry < 0x5B00) {
        /* the game starts in screen memory (Navy Seals (Erbe): a block move at 4000; Splat (System 4): a snapshot
           restorer at 401C with its data in the display): the screen holds code and must be saved.  It loads last,
           so the ROM's "Bytes:" messages of the other LOADs cannot overwrite it (Thundercats: code all over 4000-5AFF) */
        scr = 1;
        printf("  note: the game starts in screen memory, so the screen is saved too\n");
    }
    if (scr && !split && ((dmode && d0 < 0x5B00) || (reloc && reloc_addr < 0x5B00))) scr_first = 1;
    /* ---- build BASIC loader ---- */
    unsigned prog_start = 0x5CCB;
    Basic b = {0};
    size_t mk;
    uint8_t stub[48];
    size_t sl = 0;
    unsigned stub_addr = 0;
    if (need_stub && !reloc && !dmode) {
        /* IM n; LD A,I-value; LD I,A; LD SP,nn; EI/DI; JP entry — placed inside a REM */
        if (k128 && g_e600 >= 0) { stub[sl++] = 0xF3; emit_e600(stub, &sl); }    /* DI first: no +3 interrupt between the two */
        if (k128) emit_1ffd(stub, &sl);
        if (k128) { stub[sl++] = 0x01; stub[sl++] = 0xFD; stub[sl++] = 0x7F; stub[sl++] = 0x3E; stub[sl++] = (uint8_t)cand.pg_reg;
                    stub[sl++] = 0xED; stub[sl++] = 0x79; }                    /* LD BC,7FFD; LD A,reg; OUT (C),A */
        if (!(z->im == 1 && z->i == 0x3f)) {                     /* BASIC already runs IM 1 with I=3F: skip 5 bytes */
        stub[sl++] = 0xED; stub[sl++] = z->im == 2 ? 0x5E : z->im == 1 ? 0x56 : 0x46;
        stub[sl++] = 0x3E; stub[sl++] = z->i;
        stub[sl++] = 0xED; stub[sl++] = 0x47;
        }
        stub[sl++] = 0x31; stub[sl++] = sp & 0xff; stub[sl++] = sp >> 8;
        stub[sl++] = z->iff1 ? 0xFB : 0xF3;
        stub[sl++] = 0xC3; stub[sl++] = entry & 0xff; stub[sl++] = entry >> 8;
        mk = basic_begin_line(&b, 5);
        basic_byte(&b, TK_REM);
        stub_addr = prog_start + (unsigned)b.len;
        basic_raw(&b, stub, sl);
        basic_end_line(&b, mk);
    }
    /* LD BC,7FFD; LD A,30; OUT (C),A; RES 4,(IY+1); LD BC,target; JP target, in a REM: bank 0, ROM 1, paging locked and FLAGS
       back to 48 BASIC, so that in 128 mode the game runs on what is a 48K machine.  Otherwise a game that looks for a 128K
       pages in banks this 48K TAP never filled (Avenger, Future Knight, Athena).  It must be machine code, not POKE/OUT: 128 BASIC
       still needs its other ROM to get to the RANDOMIZE USR.  On a 48K machine it does nothing. */
    unsigned usr = dmode ? stub_entry : reloc ? reloc_addr : need_stub ? stub_addr : entry;
    if (k128 && g_e600 >= 0 && (dmode || (reloc && g_e600_basic))) {
        /* the relocator or dead-stack loader may sit at C000-FFFF: put the +3 E600 fix in BASIC (below C000) and go on from there.
           DI; LD BC,7FFD; LD A,(BANKM); OR 7; OUT (C),A; LD A,byte; LD (E600),A; LD A,(BANKM); OUT (C),A; JP usr */
        uint8_t ek[] = { 0xF3, 0x01, 0xFD, 0x7F, 0x3A, 0x5C, 0x5B, 0xF6, 0x07, 0xED, 0x79, 0x3E, (uint8_t)g_e600, 0x32, 0x00, 0xE6,
                         0x3A, 0x5C, 0x5B, 0xED, 0x79, 0xC3, (uint8_t)usr, (uint8_t)(usr >> 8) };
        mk = basic_begin_line(&b, 5);
        basic_byte(&b, TK_REM);
        usr = prog_start + (unsigned)b.len;
        basic_raw(&b, ek, sizeof ek);
        basic_end_line(&b, mk);
    }
    if (g_np3fix) {
        /* Is there a floating bus?  LD DE,0C00 / l: XOR A / IN A,(FF) / INC A / JR NZ,go / DEC DE / LD A,D / OR E / JR NZ,l: port FF
           read 3072 times (more than a frame) gives only FF on a +3 (and +2A), screen bytes on a 48K and +2.  Then
           (LD A,val / LD (addr),A)... go: JP usr.  Only bytes of the main block, which BASIC has loaded by now; not in a 128K
           bank (C000-FFFF) */
        uint8_t pk[14 + 32 * 5 + 3]; size_t pn = 0; int nfix = 0;
        static const uint8_t fb[14] = { 0x11, 0x00, 0x0C, 0xAF, 0xDB, 0xFF, 0x3C, 0x20, 0, 0x1B, 0x7A, 0xB3, 0x20, 0xF5 };
        memcpy(pk, fb, sizeof fb); pn = sizeof fb;
        for (int k = 0; k < g_np3fix; k++) {
            unsigned ad = g_p3fix[k].addr;
            if ((int)ad < r.lo || (int)ad > r.hi || ad < 0x5E00 + g_dxtra || (dmode && ad >= d0 && ad <= dend) || (k128 && ad >= 0xC000)) {
                printf("  warning: the +3 fix at %04X cannot be made by the BASIC: the byte is not loaded by then\n", ad); continue; }
            pk[pn++] = 0x3E; pk[pn++] = g_p3fix[k].val; pk[pn++] = 0x32; pk[pn++] = (uint8_t)ad; pk[pn++] = (uint8_t)(ad >> 8); nfix++;
            g_p3fix[k].used = 1;
        }
        pk[8] = (uint8_t)(pn - 9);
        pk[pn++] = 0xC3; pk[pn++] = (uint8_t)usr; pk[pn++] = (uint8_t)(usr >> 8);
        if (nfix) {
            mk = basic_begin_line(&b, 5);
            basic_byte(&b, TK_REM);
            usr = prog_start + (unsigned)b.len;
            basic_raw(&b, pk, pn);
            basic_end_line(&b, mk);
        }
    }
    if (!k128) {
        uint8_t lk[] = { 0x01, 0xFD, 0x7F, 0x3E, 0x30, 0xED, 0x79, 0xFD, 0xCB, 0x01, 0xA6, 0x01, (uint8_t)usr, (uint8_t)(usr >> 8),
                         0xC3, (uint8_t)usr, (uint8_t)(usr >> 8) };
        /* a game that looks at BANKM to see whether this is a 128K (Shark): 0, as it was when captured */
        static const uint8_t bm[] = { 0xAF, 0x32, 0x5C, 0x5B };       /* XOR A; LD (5B5C),A */
        mk = basic_begin_line(&b, 6);
        basic_byte(&b, TK_REM);
        usr = prog_start + (unsigned)b.len;
        if (!cand.mem[0x5B5C] && live[0x5B5C]) {
            basic_raw(&b, lk, 7); basic_raw(&b, bm, sizeof bm); basic_raw(&b, lk + 7, sizeof lk - 7);
        } else basic_raw(&b, lk, sizeof lk);
        basic_end_line(&b, mk);
    }
    if (r.lo < 0x5E00)
        fprintf(stderr, "warning: code starts at %04X which overlaps the BASIC loader area; "
                        "the generated loader may not run correctly.\n", r.lo);

    if (k128) {
        /* One short line: every byte of BASIC counts, the main block starts at 5E00 and the ROM needs ~80 bytes of
           free space between the variables and the machine stack for each LOAD. */
        unsigned clr1 = (unsigned)((dmode && d0 >= 0x5E00 && (int)d0 < r.lo) ? d0 : (unsigned)r.lo) - 1; if (clr1 > 0xBFFF) clr1 = 0xBFFF;
        mk = basic_begin_line(&b, 10);
        basic_byte(&b, TK_CLEAR); basic_num(&b, clr1);
        if (scr_first) { basic_byte(&b, ':'); basic_byte(&b, TK_LOAD); basic_str(&b, "\"\""); basic_byte(&b, TK_SCREEN); }
        if (nxb) {
            /* a$ holds the OUT values (16+bank) as characters: no 16+ and VAL, no digits to store as numbers */
            char bl[10]; for (int k = 0; k < nxb; k++) bl[k] = (char)(16 + xb[k]); bl[nxb] = (char)(16 + cand.pg_cur); bl[nxb + 1] = 0;   /* the last entry: the bank that receives the main block */
            basic_byte(&b, ':'); basic_byte(&b, TK_LET); basic_str(&b, "a$=\""); basic_str(&b, bl); basic_str(&b, "\"");
            basic_byte(&b, ':'); basic_byte(&b, TK_FOR); basic_str(&b, "f=");
            basic_num(&b, 1); basic_byte(&b, TK_TO); basic_num(&b, (unsigned)nxb + 1); basic_byte(&b, ':');
            /* POKE 23388 (BANKM) as well: 128 BASIC's ROM routines page the ROMs from BANKM and would undo a bare OUT */
            basic_byte(&b, TK_POKE); basic_num(&b, 23388); basic_byte(&b, ',');
            basic_byte(&b, TK_CODE); basic_str(&b, "a$(f)"); basic_byte(&b, ':');
            basic_byte(&b, TK_OUT); basic_num(&b, 32765); basic_byte(&b, ',');
            basic_byte(&b, TK_CODE); basic_str(&b, "a$(f)"); basic_byte(&b, ':');
            basic_byte(&b, TK_LOAD); basic_str(&b, "\"\""); basic_byte(&b, TK_CODE); basic_byte(&b, ':');
            basic_byte(&b, TK_NEXT); basic_str(&b, "f");
        }
        if (!nxb) {
            basic_byte(&b, ':'); basic_byte(&b, TK_POKE); basic_num(&b, 23388); basic_byte(&b, ','); basic_num(&b, 16 + (unsigned)cand.pg_cur);
            basic_byte(&b, ':'); basic_byte(&b, TK_OUT); basic_num(&b, 32765); basic_byte(&b, ','); basic_num(&b, 16 + (unsigned)cand.pg_cur);
        }
        for (int k = nxb ? 1 : 0; k < (dmode ? 3 - lowskip - (int)g_lowin : 1); k++) {
            basic_byte(&b, ':'); basic_byte(&b, TK_LOAD); basic_str(&b, "\"\""); basic_byte(&b, TK_CODE);
        }
        if (scr && !scr_first && !split) { basic_byte(&b, ':'); basic_byte(&b, TK_LOAD); basic_str(&b, "\"\""); basic_byte(&b, TK_SCREEN); }
        basic_byte(&b, ':'); basic_byte(&b, TK_RANDOM); basic_byte(&b, TK_USR);
        basic_num(&b, usr);
        basic_end_line(&b, mk);
    } else {
    mk = basic_begin_line(&b, 10);
    /* RAMTOP must lie below everything the tape loads, including a dead-stack loader that sits below the code */
    /* A loader that sits below 5E00 (printer buffer, below the BASIC area) must not be used as the CLEAR address:
       the ROM refuses a RAMTOP under the program ("M RAMTOP no good").  Such a loader is not in BASIC's way anyway. */
    unsigned clr = (unsigned)((dmode && d0 >= 0x5E00 && (int)d0 < r.lo) ? d0 : (unsigned)r.lo) - 1;
    if (k128 && clr > 0xBFFF) clr = 0xBFFF;                 /* the bank blocks load at C000: keep the BASIC stack below them */
    basic_byte(&b, TK_CLEAR); basic_num(&b, clr);
    if (!k128) {   /* 128K: every byte of BASIC counts, the main block starts at 5E00 */
    basic_byte(&b, ':'); basic_byte(&b, TK_BORDER); basic_num(&b, 0); basic_byte(&b, ':');
    basic_byte(&b, TK_PAPER); basic_num(&b, 0); basic_byte(&b, ':');
    basic_byte(&b, TK_INK); basic_num(&b, 7); basic_byte(&b, ':'); basic_byte(&b, TK_CLS);
    }
    basic_end_line(&b, mk);
    if (k128) {
        /* LET a$="13467": FOR f=1 TO 5: OUT 32765,16+VAL a$(f): LOAD "" CODE: NEXT f
           (a loop, not one line per bank: with the main block at 5E00 the BASIC program has very little room) */
        if (nxb) {
            char bl[10]; for (int k = 0; k < nxb; k++) bl[k] = (char)('0' + xb[k]); bl[nxb] = 0;
            mk = basic_begin_line(&b, 21);
            basic_byte(&b, TK_LET); basic_str(&b, "a$=\""); basic_str(&b, bl); basic_str(&b, "\"");
            basic_end_line(&b, mk);
            mk = basic_begin_line(&b, 22);
            basic_byte(&b, TK_FOR); basic_str(&b, "f="); basic_num(&b, 1); basic_byte(&b, TK_TO); basic_num(&b, (unsigned)nxb); basic_byte(&b, ':');
            basic_byte(&b, TK_OUT); basic_num(&b, 32765); basic_byte(&b, ','); basic_num(&b, 16); basic_byte(&b, '+');
            basic_byte(&b, TK_VAL); basic_str(&b, "a$(f)"); basic_byte(&b, ':');
            basic_byte(&b, TK_LOAD); basic_str(&b, "\"\""); basic_byte(&b, TK_CODE); basic_byte(&b, ':');
            basic_byte(&b, TK_NEXT); basic_str(&b, "f");
            basic_end_line(&b, mk);
        }
        mk = basic_begin_line(&b, 29);                       /* the bank that is paged in at game start receives the main block */
        basic_byte(&b, TK_OUT); basic_num(&b, 32765); basic_byte(&b, ','); basic_num(&b, 16 + (unsigned)cand.pg_cur);
        basic_end_line(&b, mk);
    }
    if (scr_first) {
        mk = basic_begin_line(&b, 20);
        basic_byte(&b, TK_LOAD); basic_str(&b, "\"\""); basic_byte(&b, TK_SCREEN);
        /* the screen is loaded before the code, so the ROM's "Bytes:" messages of the next LOADs would land on it: wrong when
           the display holds game data (BC's Quest for Tires loads one block 4000-FFFB and reads data there, else it resets).
           POKE 23739,111 sends those messages nowhere; the loader in the display reads all system variables back from tape,
           so the game never sees the POKE */
        if (dmode && d0 < 0x5B00) { basic_byte(&b, ':'); basic_byte(&b, TK_POKE); basic_num(&b, 23739); basic_byte(&b, ','); basic_num(&b, 111); }
        basic_end_line(&b, mk);
    }
    mk = basic_begin_line(&b, 30);
    basic_byte(&b, TK_LOAD); basic_str(&b, "\"\""); basic_byte(&b, TK_CODE);
    basic_end_line(&b, mk);
    if (lowonly) {
        mk = basic_begin_line(&b, 32);
        basic_byte(&b, TK_LOAD); basic_str(&b, "\"\""); basic_byte(&b, TK_CODE);
        basic_end_line(&b, mk);
    }
    if (dmode) for (int k = (lowskip || g_lowin) ? 1 : 0; k < 2; k++) {                  /* printer buffer 5B00-5BFF, then the loader itself */
        mk = basic_begin_line(&b, 32 + 2 * k);
        basic_byte(&b, TK_LOAD); basic_str(&b, "\"\""); basic_byte(&b, TK_CODE);
        basic_end_line(&b, mk);
    }
    if (scr && !scr_first && !split) {      /* last, so the ROM's "Bytes:" messages of the earlier LOADs do not stay on the game's screen */
        mk = basic_begin_line(&b, 36);
        basic_byte(&b, TK_LOAD); basic_str(&b, "\"\""); basic_byte(&b, TK_SCREEN);   /* token already includes the $ */
        basic_end_line(&b, mk);
    }
    mk = basic_begin_line(&b, 40);
    basic_byte(&b, TK_RANDOM); basic_byte(&b, TK_USR);
    basic_num(&b, usr);
    basic_end_line(&b, mk);
    }

    FILE *fp = fopen(out, "wb");
    if (!fp) { fprintf(stderr, "error: cannot write %s\n", out); return 1; }
    tap_header(fp, 0, name, (uint16_t)b.len, 10, (uint16_t)b.len);
    tap_block(fp, 0xff, b.buf, b.len);
    int scr_done = 0;
    if (scr_first) { tap_header(fp, 3, "screen", 6912, 0x4000, 32768); tap_block(fp, 0xff, cand.mem + 0x4000, 6912); scr_done = 1; }
    for (int k = 0; k < nxb; k++) {
        char bn[12]; snprintf(bn, sizeof bn, "BANK%d", xb[k]);
        tap_header(fp, 3, bn, 16384, 49152, 32768);
        tap_block(fp, 0xff, cand.bk + xb[k] * 16384, 16384);
    }
    unsigned clen = (unsigned)(r.hi - r.lo + 1);
    unsigned total_len = clen + (reloc ? lenA + lenB + (unsigned)rlen : 0);
    uint8_t *pay = malloc(total_len);
    if (!pay) { fprintf(stderr, "out of memory\n"); return 1; }
    memcpy(pay, cand.mem + r.lo, clen);
    if (reloc) {
        size_t o = clen;
        if (lenA) { memcpy(pay + o, cand.mem + la.lo, lenA); o += lenA; }
        if (lenB) { memcpy(pay + o, cand.mem + lb.lo, lenB); o += lenB; }
        memcpy(pay + o, rbuf, rlen);
    }
    tap_header(fp, 3, name, (uint16_t)total_len, (uint16_t)r.lo, 32768);
    tap_block(fp, 0xff, pay, total_len);
    free(pay);
    if (lowonly) {
        tap_header(fp, 3, "lowmem", (uint16_t)(la.hi - la.lo + 1), (uint16_t)la.lo, 32768);
        tap_block(fp, 0xff, cand.mem + la.lo, (size_t)(la.hi - la.lo + 1));
    }
    if (dmode) {
        if (!lowskip && !g_lowin) {
        tap_header(fp, 3, "lowmem", 256, 0x5B00, 32768);
        tap_block(fp, 0xff, cand.mem + 0x5B00, 256);
        }
        if (split) { tap_header(fp, 3, "loader", (uint16_t)blen, 0x4000, 32768); tap_block(fp, 0xff, bimg, blen); }
        else { tap_header(fp, 3, "loader", (uint16_t)dlen, (uint16_t)d0, 32768); tap_block(fp, 0xff, dimg, dlen); }
        if (split) {      /* split_lo-5DFF (+ extra) with the second stage in place of the dead stack; the screen follows */
            unsigned sl2 = 0x5E00 + g_dxtra - split_lo;
            uint8_t *sb = malloc(sl2);
            if (!sb) { fclose(fp); return 1; }
            memcpy(sb, cand.mem + split_lo, sl2); memcpy(sb + (d0 - split_lo), dimg, dlen);
            tap_header(fp, 3, "sysvars", (uint16_t)sl2, (uint16_t)split_lo, 32768); tap_block(fp, 0xff, sb, sl2);
            free(sb);
            if (scr) {    /* the second stage reads 4000..split_lo only: it may sit in the attributes (Druid II: 5AF1) */
                tap_header(fp, 3, "screen", (uint16_t)(split_lo - 0x4000), 0x4000, 32768);
                tap_block(fp, 0xff, cand.mem + 0x4000, split_lo - 0x4000); scr_done = 1;
            }
        } else {
        if (scr && !scr_done) { tap_header(fp, 3, "screen", 6912, 0x4000, 32768); tap_block(fp, 0xff, cand.mem + 0x4000, 6912); scr_done = 1; }
        unsigned sv0 = g_lowin ? 0x5B00 : 0x5C00, svl = 512 + g_dxtra + (g_lowin ? 256 : 0);
        tap_header(fp, 3, "sysvars", (uint16_t)svl, (uint16_t)sv0, 32768);     /* read by the loader via LD-BYTES, not by BASIC */
        tap_block(fp, 0xff, cand.mem + sv0, svl);
        }
    }
    if (scr && !scr_done) { tap_header(fp, 3, "screen", 6912, 0x4000, 32768); tap_block(fp, 0xff, cand.mem + 0x4000, 6912); }
    fclose(fp);
    printf("Wrote %s\n", out);
    {   /* snapshot of exactly what was captured, for comparing against the TAP in any emulator */
        char sna[320];
        snprintf(sna, sizeof sna, "%s", out);
        char *dot = strrchr(sna, '.');
        if (dot) *dot = 0;
        size_t l = strlen(sna);
        snprintf(sna + l, sizeof sna - l, ".sna");
        if (k128 ? write_sna128(sna, z, cand.mem, cand.bk, cand.pg_cur, cand.pg_reg, M.border) == 0
                 : write_sna(sna, z, cand.mem, M.border) == 0) printf("Wrote %s (captured game-start state, loadable in any emulator)\n", sna);
    }

    /* ---- self-check: load our own output through the real ROM and make sure it starts ---- */
    int vrc = 0, xrc = 0, vrc0 = 0;
    RunRes run[3] = {{0}}; int bad_start = 0;
    int kinds[3], npass = 0;                  /* 0: Verify, 1: Cross-check on the other ROM set, 2: +3 check */
    kinds[npass++] = 0; if (xrom) kinds[npass++] = 1; if (p3rom) kinds[npass++] = 2;
    for (int pi = 0; pi < npass; pi++) {
    int pass = kinds[pi];
    const char *vrom = pass == 1 ? xrom : rom, *vrom0 = pass == 1 ? xrom0 : pass == 0 ? rom0 : NULL;
    const char *VP = pass == 2 ? "+3 check" : pass ? "Cross-check" : "Verify";      /* the same TAP on another ROM set */
    if (pass == 1) printf("Cross-check: loading the TAP with %s%s%s\n", xrom, xrom0 ? " + " : "", xrom0 ? xrom0 : "");
    if (pass == 2) printf("+3 check: loading the TAP on a +3 (%s), 128 mode through Loader\n", p3rom);
    if (pass) { if (!pi || kinds[pi - 1] == 0) vrc0 = vrc; vrc = 0; }
    if (!raw && !noverify) {
        Tape T2;
        if (tape_load(&T2, out, err, sizeof err)) { fprintf(stderr, "verify: cannot reload output: %s\n", err); vrc = 1; }
        else if (machine_init(&M, vrom, err, sizeof err) || (vrom0 && machine_use_rom0(&M, vrom0, err, sizeof err))
                 || (pass == 2 && machine_use_plus3(&M, p3rom, err, sizeof err))) { fprintf(stderr, "verify: %s\n", err); vrc = 1; }
        else {
            if (!vrom0 && !k128 && pass != 2) M.pg_lock = 1;      /* a real 48K machine has no port 7FFD */
            unsigned target = (reloc || dmode) ? entry : need_stub ? stub_addr : entry;
            /* the whole BASIC loader can finish inside the boot sequence (fast-loading), so the emulator
               itself watches the relocator and the start address from the first instruction on */
            if (reloc) { M.watch_en[0] = 1; M.watch_pc[0] = (uint16_t)reloc_addr; }
            if (dmode) { M.watch_en[0] = 1; M.watch_pc[0] = (uint16_t)stub_entry; }
            M.watch_en[1] = 1; M.watch_pc[1] = (uint16_t)target;
            if (target >= 0x4000 && !(dmode && target + 16 > d0 && target <= dend)) {     /* another ROM may run its own code at the same address (the 128K paging routine at 5B00) */
                M.watch_siglen[1] = target <= 0xFFF0 ? 16 : (int)(0x10000 - target);
                memcpy(M.watch_sig[1], cand.mem + target, (size_t)M.watch_siglen[1]);
            }
            machine_boot_and_load(&M, &T2);
            unsigned first_code = (unsigned)r.lo;
            /* on a +3 the BASIC has made the +3 fixes: those bytes are expected changed */
            static uint8_t p3m[65536]; const uint8_t *expm = cand.mem;
            if (pass == 2 && g_np3fix) { memcpy(p3m, cand.mem, 65536); for (int k = 0; k < g_np3fix; k++) if (g_p3fix[k].used) p3m[g_p3fix[k].addr] = g_p3fix[k].val; expm = p3m; }
            uint64_t lim = M.cpu.t + (uint64_t)((total + 60.0) * 3500000.0), idle0 = 0;
            int reached = 0, berr = -1, hit_reloc = 0, code_loaded = 0;
            while (M.cpu.t < lim && !M.watch_hit[1]) {
                machine_step(&M);
                if (machine_tape_done(&M)) {
                    if (!idle0) idle0 = M.cpu.t;
                    else if (M.cpu.t - idle0 > 3ull * 3500000 && M.mem[0x5C3A] < 0x1C) { berr = M.mem[0x5C3A]; break; }
                }
            }
            reached = M.watch_hit[1];
            hit_reloc = (reloc || dmode) && M.watch_hit[0];
            if (hit_reloc) code_loaded = memcmp(M.watch_mem[0] + first_code, expm + first_code, (size_t)(r.hi - r.lo + 1)) == 0;
            if (reached) {
                int bad = 0;
                const uint8_t *snap = M.watch_mem[1];
                int stale = 0; if (verbose) printf("  loader stack seen at %04X-%04X while loading\n", lsp_lo, lsp_hi);
                int sw_lo = lsp_hi ? (int)lsp_lo - 8 : 1, sw_hi = lsp_hi ? (int)lsp_hi + 40 : 0;
                int game_sp_in = cand.cpu.sp >= sw_lo && cand.cpu.sp <= sw_hi, in_win = 0;
                for (int a = r.lo; a <= r.hi; a++) {
                    if (snap[a] == expm[a] || (dmode && a >= (int)d0 && a <= (int)dend)) continue;
                    if (a >= sw_lo && a <= sw_hi) in_win++; else bad++;
                }
                /* leftovers of the loader's own stack: when the game has its own stack elsewhere any number is fine;
                   when the game starts on that very stack, a few bytes are timing noise (they differ between two
                   identical loads) and are tolerated, more are not */
                if (in_win && (!game_sp_in || in_win <= 4)) {
                    stale = in_win;
                    printf("%s note: %d byte(s) in the loader's own stack area (%04X-%04X) differ%s\n", VP, stale, sw_lo, sw_hi,
                           game_sp_in ? "; the game starts on this stack and the bytes are loader timing noise"
                                      : "; leftover loader stack, the game's stack is elsewhere");
                } else bad += in_win;
                if (la.lo >= 0 && (reloc || lowonly)) for (int a = la.lo; a <= la.hi; a++) bad += snap[a] != cand.mem[a];
                if (lb.lo >= 0 && reloc) for (int a = lb.lo; a <= lb.hi; a++) bad += snap[a] != cand.mem[a];
                if (k128) {          /* every saved bank must have arrived intact, with the right bank paged in at the end */
                    for (int k = 0; k < nxb; k++) {
                        const uint8_t *got = BANK_PTR(M.watch_mem[1], M.watch_banks[1], M.watch_cur[1], xb[k]);
                        int d = 0;
                        for (int a = 0; a < 16384; a++) d += got[a] != cand.bk[xb[k] * 16384 + a];
                        if (d) { printf("  bank %d: %d of 16384 bytes differ from the capture\n", xb[k], d); bad += d; }
                    }
                    if (target == entry && M.watch_reg[1] != cand.pg_reg) {
                        printf("  paging register is %02X at the start, captured %02X\n", M.watch_reg[1], cand.pg_reg); bad++; }
                }
                if (bad) {
                    printf("%s: loader reached %04X but %d code bytes differ from the captured game\n", VP, target, bad); vrc = 1;
                    int shown = 0;
                    for (int a = r.lo; a <= r.hi && shown < 12; a++)
                        if (snap[a] != expm[a] && !(dmode && a >= (int)d0 && a <= (int)dend)) {
                            printf("  differs at %04X: reloaded %02X, captured %02X\n", a, snap[a], expm[a]); shown++; }
                }
                else printf("%s: OK - the generated TAP loads and reaches %04X with identical code%s\n", VP, target,
                            k128 ? " and identical RAM banks" : "");
                if (!bad) {
                    char rt[160];
                    run_on(&M, &run[pass]); run_text(&run[pass], rt, sizeof rt);
                    printf("Run (%s): %s\n", pass == 2 ? "+3, 128 mode" : vrom0 ? "128 mode" : "48K", rt);
                }
            } else {
                unsigned pc = M.cpu.pc, line = (unsigned)(M.mem[0x5C45] | (M.mem[0x5C46] << 8));
                if (berr >= 0) {
                    char code[4];
                    if (berr < 9) snprintf(code, sizeof code, "%d", berr + 1); else snprintf(code, sizeof code, "%c", 'A' + berr - 9);
                    printf("%s FAILED: Spectrum BASIC reported error %s (ERR_NR=%d) in line %u\n", VP, code, berr, line);
                    if (getenv("ZXD_DBG")) { printf("  ERR_NR set at pc=%04X SP=%04X STKEND=%04X stack:", M.errdbg_pc, M.errdbg_sp, M.errdbg_stkend); for (int k=0;k<12;k++) printf(" %02X", M.errdbg_stk[k]); printf("\n"); } printf("  last RST 8 from %04X (SP=%04X, %u calls), E_LINE=%04X WORKSP=%04X STKBOT=%04X STKEND=%04X\n", M.rst8_ret, M.rst8_sp, M.rst8_n, M.mem[0x5C59]|M.mem[0x5C5A]<<8, M.mem[0x5C61]|M.mem[0x5C62]<<8, M.mem[0x5C63]|M.mem[0x5C64]<<8, M.mem[0x5C65]|M.mem[0x5C66]<<8);
                } else printf("%s FAILED: the generated TAP never reached %04X\n", VP, target);
                if (getenv("ZXD_DBG")) { { printf("  ring:"); for (int k=0;k<64;k++) printf(" %04X", M.ringcp[k]); printf("\n"); } printf("  ERR_NR set at pc=%04X SP=%04X stack:", M.errdbg_pc, M.errdbg_sp); for (int k=0;k<12;k++) printf(" %02X", M.errdbg_stk[k]); printf("\n"); } printf("  last RST 8 from %04X (SP=%04X, %u calls), E_LINE=%04X WORKSP=%04X STKBOT=%04X STKEND=%04X\n", M.rst8_ret, M.rst8_sp, M.rst8_n, M.mem[0x5C59]|M.mem[0x5C5A]<<8, M.mem[0x5C61]|M.mem[0x5C62]<<8, M.mem[0x5C63]|M.mem[0x5C64]<<8, M.mem[0x5C65]|M.mem[0x5C66]<<8);
                size_t blk = 0;
                while (blk + 1 < T2.nblk && T2.blk[blk + 1].first <= M.tidx) blk++;
                const char *where = pc >= 0x0556 && pc < 0x0606 ? "inside the ROM tape loader (still waiting for tape data)"
                                  : pc >= 0x15D4 && pc < 0x1650 ? "at the ROM keyboard prompt (program stopped without running)"
                                  : pc < 0x4000 ? "somewhere in the ROM" : "in RAM";
                printf("  stopped at PC=%04X (%s), SP=%04X, interrupts %s\n", pc, where, M.cpu.sp, M.cpu.iff1 ? "on" : "off");
                printf("  ERR_NR=%02X  BASIC line=%u  tape: %zu of %zu segments, in output block %zu of %zu, %llu block(s) fast-loaded\n",
                       M.mem[0x5C3A], line, M.tidx, T2.nseg, blk, T2.nblk, (unsigned long long)M.trapped_blocks);
                printf("  PROG=%04X VARS=%04X RAMTOP=%04X\n", M.mem[0x5C53] | (M.mem[0x5C54] << 8),
                       M.mem[0x5C4B] | (M.mem[0x5C4C] << 8), M.mem[0x5CB2] | (M.mem[0x5CB3] << 8));
                int loaded = 0;
                for (int a = r.lo; a <= r.hi; a++) loaded += M.mem[a] == expm[a];
                printf("  game code now in memory: %d of %d bytes identical to the capture\n", loaded, r.hi - r.lo + 1);
                if (reloc || dmode) printf("  progress: relocator at %04X %s%s\n", dmode ? stub_entry : reloc_addr, hit_reloc ? "was reached" : "was NEVER reached",
                                  hit_reloc ? (code_loaded ? "; code block was fully loaded when it started" : "; but the code block was NOT intact when it started") : "");
                printf("  generated BASIC (%zu bytes):", b.len);
                for (size_t i = 0; i < b.len && i < 160; i++) printf(" %02X", b.buf[i]);
                printf("\n");
                vrc = 1;
            }
            machine_free(&M);
            tape_free(&T2);
        }
    }
    if (pass) { xrc |= vrc; vrc = vrc0; }
    }
    if (run[0].done) {
        char rt[160]; run_text(&ref, rt, sizeof rt); printf("Run (original): %s\n", rt);
        const char *mode[3] = { rom0 ? "128 mode" : "48K mode", "128 mode", "+3 128 mode" };
        int bad = 0, p3_game = 0;
        for (int p = 0; p < 3 && !bad; p++) {
            if (!run[p].done || (k128 && !p && !rom0 && run[1].done)) continue;      /* a 128K game: only the 128K machine counts */
            if (run[p].crash && !(ref.crash && ref.at < run[p].at + 1)) bad = 1;
            else if (!ref.crash && !ref.tape && !run[p].tape && run[p].ran * 2 < ref.ran) bad = 2;
            /* the +3 differs from the 48K and +2 (its ROM, no floating bus): when the TAP's game does worse there, the original is
               run on the +3 too, to say whose fault it is.  It is a failure either way: every game must run on the +3 */
            if (bad && p == 2) {
                RunRes q = {0}; ref_run(&cand, k128, ref1, NULL, p3rom, 0, &q);
                char qt[160]; run_text(&q, qt, sizeof qt); printf("Run (original on the +3): %s\n", qt);
                if (q.done && (bad == 1 ? q.crash == run[p].crash && q.pc == run[p].pc && q.at < run[p].at + 1 : q.ran <= run[p].ran * 2 || q.crash)) {
                    p3_game = 1; printf("  note: the original game does the same on the +3: the game itself must be made to work there\n"); }
            }
            /* a game can have a race of its own (Skull & Crossbones crashes when a key comes at the wrong moment of the frame):
               the original gets the same keys at other moments before the TAP is blamed */
            for (unsigned sh = 1; bad && !p3_game && sh <= 12; sh++) {
                RunRes q = {0}; ref_run(&cand, k128, ref1, p == 2 ? NULL : ref0, p == 2 ? p3rom : NULL, sh * 7919, &q);
                if (bad == 1 ? q.crash == run[p].crash && q.pc == run[p].pc : q.ran <= run[p].ran * 2 || q.crash) {
                    bad = 0; printf("  note: the original does the same when the keys come %u T-states earlier\n", sh * 7919); }
            }
            /* the +3 has no floating bus: an unattached Kempston (1F) or Fuller (7F) port reads FF there, junk from the screen on
               a 48K and +2.  A game whose menu keys (the run's key presses) chose such a joystick then sees every direction and fire
               held on the +3 only (Boulder Dash, Antiriad).  When the original on the 48K/+2 does the same with those ports at FF,
               the difference is the missing interface, not the +3 */
            if (bad && p == 2) {
                RunRes q = {0}; ref_joyff = 1; ref_run(&cand, k128, ref1, ref0, NULL, 0, &q); ref_joyff = 0;
                if (q.done && (bad == 1 ? q.crash == run[p].crash && q.pc == run[p].pc : q.ran <= run[p].ran * 2 || q.crash)) {
                    bad = 0; printf("  note: the original does the same on the 48K/+2 when its joystick ports read FF, as on a +3 with no joystick\n"
                                    "        interface: the game took a joystick that is not there, the +3 is not the cause\n"); }
            }
            if (bad) printf(bad == 1 ? "Run check FAILED: the game stops in %s but the original does not\n"
                                     : "Run check FAILED: in %s the game runs less than half of the code the original runs\n", mode[p]);
        }
        if (!bad && ref.crash && ref.at < 1) {
            bad = 3; bad_start = 1; printf("Run check FAILED: even the captured original stops right after its start, so the start point or the capture is wrong\n"); }
        if (!bad && !ref.crash && ref.ran < 20 && (entry >= 0x4000 || (entry >= 0x0556 && entry <= 0x0605))) {
            /* two idle loops are always the same.  Elsewhere in the ROM it may be a game in BASIC; 0556-0605 is the tape loader */
            bad = 3; bad_start = 1; printf("Run check FAILED: the captured original only waits in a loop (%u addresses), so this is not the running game\n", (unsigned)ref.ran); }
        if (bad) xrc = 1;
        else printf("Run check: OK - the TAP's game runs like the original%s%s%s\n", run[1].done ? ", in 48K and 128 mode" : "", run[2].done ? " and on the +3" : "",
                    ref.crash ? " (which itself stops, see above)" : "");
    }
    basic_free(&b);
    free(weak.mem); free(strong.mem); free(fb.mem); (void)used_fb;
    (void)le16;
    return vrc ? vrc : xrc ? (bad_start ? 1 : 4) : 0;       /* 4: loads, but fails the cross-check in 128 mode or the run check */
}
