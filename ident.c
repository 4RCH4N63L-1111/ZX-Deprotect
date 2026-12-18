/* Loader identification: which protection / custom loader is this tape, and which version of it.
 *
 * Evidence used (none of it needs the emulator):
 *   - text and dates inside the ROM-speed BASIC stub that Speedlock and Alkatraz put in front of the game
 *     ("SPEEDLOCK Protection System", "Software by David Aubrey Jones 1984", "ALKATRAZ PROTECTION SYSTEM ... 1986");
 *   - the pulse timings and block layout of the turbo blocks (lead-in kind, bit lengths, number of stages,
 *     one-byte sync stubs, final pause).
 * Text evidence gives confidence 3.  Layout evidence alone gives 1 or 2: it says "this looks like a Speedlock-style
 * tape" but cannot name a version.  Versions are taken from the stub's own date; named versions come from the
 * built-in table below or from the user's database file. */
#define _GNU_SOURCE
#include <ctype.h>
#include <stdlib.h>
#include <string.h>
#include "ident.h"
#include "z80.h"

static void ev(Ident *id, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
#include <stdarg.h>
static void ev(Ident *id, const char *fmt, ...)
{
    if (id->nev >= 12) return;
    va_list ap; va_start(ap, fmt);
    vsnprintf(id->ev[id->nev++], sizeof id->ev[0], fmt, ap);
    va_end(ap);
}

static const uint8_t *memci(const uint8_t *h, size_t n, const char *needle)
{
    size_t m = strlen(needle);
    if (m > n) return NULL;
    for (size_t i = 0; i + m <= n; i++) {
        size_t k = 0;
        while (k < m && toupper(h[i + k]) == toupper((unsigned char)needle[k])) k++;
        if (k == m) return h + i;
    }
    return NULL;
}

/* A year 1983..1992 written as text: preceded by a space and followed by a non-digit.  Searches from p to end. */
static int find_year(const uint8_t *p, const uint8_t *end)
{
    for (const uint8_t *q = p; q + 5 <= end; q++)
        if (q[0] == ' ' && q[1] == '1' && q[2] == '9' && isdigit(q[3]) && isdigit(q[4]) && (q + 5 == end || !isdigit(q[5]))) {
            int y = 1900 + (q[3] - '0') * 10 + (q[4] - '0');
            if (y >= 1983 && y <= 1992) return y;
        }
    return 0;
}

static int within(unsigned v, unsigned c, unsigned pct) { return v * 100 >= c * (100 - pct) && v * 100 <= c * (100 + pct); }

/* Named versions.  The stub carries the date of that release of the system, and that is all the tape proves.
   Numbered versions ("Speedlock 3") are not guessed: put them in a database file (-I) once you know them. */
typedef struct { const char *family; int year; int tel; const char *name; } VerRow;
static const VerRow builtin[] = {
    { "Speedlock", 1984, 1, "early Speedlock (stub dated 1984, with phone number)" },
    { "Speedlock", 1985, 0, "Speedlock, 1985 stub" },
    { "Speedlock", 1986, 0, "Speedlock, 1986 stub" },
    { "Speedlock", 1987, 0, "Speedlock, 1987 stub" },
    { "Alkatraz",  1986, 0, "version 1 (Alkatraz, 1986 stub)" },
};

static int lookup_db(const char *db, const char *fam, int year, int tel, char *out, size_t osz)
{
    FILE *f = fopen(db, "r");
    if (!f) return 0;
    char line[300]; int hit = 0;
    while (!hit && fgets(line, sizeof line, f)) {
        if (line[0] == '#' || line[0] == '\n') continue;
        char *s[4] = {0}; int n = 0; char *p = line;
        while (n < 4) { s[n++] = p; p = strchr(p, '|'); if (!p) break; *p++ = 0; }
        if (n < 4) continue;
        s[3][strcspn(s[3], "\r\n")] = 0;
        if (strcasecmp(s[0], fam)) continue;
        if (strcmp(s[1], "*") && atoi(s[1]) != year) continue;
        if (strcmp(s[2], "*") && atoi(s[2]) != tel) continue;
        snprintf(out, osz, "%s (from database)", s[3]); hit = 1;
    }
    fclose(f);
    return hit;
}

/* ---- Speedlock types (the numbering of World of Spectrum / ZXDB; Jon North's articles in Your Sinclair call type 4
   "Speedlock 2", type 5 "Speedlock 3" and type 7 "Speedlock 4" to "7") ----
   1  BASIC stub of 829-922 bytes without text (Decathlon, Beach Head) or 1423-1564 bytes "Protected by SPEEDLOCK"
   2  the same text, stub of 1772-1789 bytes, the game in several stages
   3  a short BASIC, then a CODE block of about 6900 bytes whose decrypters start with LD B,n; LD HL,nn; LD A,(HL); XOR B; LD B,A ...
   4  as 3 with another tape loop: the delay before an edge is LD A,16 reached by a CALL; mostly parameter block CF DC 33 DD
   5  as 4, CODE block of about 8100 bytes and a parameter block of 268 bytes, bits 564/1129
   6  type 5's loader at a lower tape speed (bits 714/1428 or 753/1506)
   7  one BASIC block: RANDOMIZE USR ((PEEK 23635 + ...), then decrypters keyed on R */
typedef struct { uint8_t m[65536]; int hit; } Sbx;
static Sbx *sbx;
static uint8_t sb_rd(void *c, uint16_t a) { return ((Sbx *)c)->m[a]; }
static void sb_wr(void *c, uint16_t a, uint8_t v) { if (a >= 0x4000) ((Sbx *)c)->m[a] = v; }
static uint8_t sb_in(void *c, uint16_t p) { if (!(p & 1)) ((Sbx *)c)->hit = 1; return 0xBF; }
static void sb_out(void *c, uint16_t p, uint8_t v) { (void)c; (void)p; (void)v; }

/* Types 3 and 4 differ in the loader below the decrypters, so these run here by themselves (bare memory, no ROM, no tape) until
   the loader first reads the port.  Returns 3, 4, or 0 when neither loop shows up. */
static int speedlock_loop(const uint8_t *d, size_t len, unsigned at)
{
    static const uint8_t t4[] = { 0x3E, 0x16, 0x3D, 0x20, 0xFD, 0xA7, 0x04, 0xC8, 0x3E, 0x7F, 0xDB, 0xFE };
    static const uint8_t t3[] = { 0x3D, 0x20, 0xFD, 0xA7, 0x04, 0xC8, 0x3E, 0x7F, 0xDB, 0xFE };
    int r = 0;
    if (at >= 0x5B00 && at + len > 65536) len = 65536 - at;      /* Falcon's ends one byte past the top of memory */
    if (at < 0x5B00 || !(sbx = calloc(1, sizeof *sbx))) return 0;
    memcpy(sbx->m + at, d, len);
    Z80 z; memset(&z, 0, sizeof z); z80_reset(&z);
    z.ctx = sbx; z.rd = sb_rd; z.wr = sb_wr; z.in = sb_in; z.out = sb_out;
    z.pc = at; z.sp = 0x7F00; z.iyh = 0x5C; z.iyl = 0x3A; z.im = 1;
    for (long n = 0; n < 40000000 && !sbx->hit; n++) {
        if (z.pc < 0x4000) { z.pc = sbx->m[z.sp] | sbx->m[(uint16_t)(z.sp + 1)] << 8; z.sp += 2; if (z.pc < 0x4000) break; }   /* a ROM call: skip it */
        z80_step(&z);
    }
    for (unsigned a = 0x5B00; a + sizeof t4 <= 65536 && !r; a++) if (!memcmp(sbx->m + a, t4, sizeof t4)) r = 4;
    for (unsigned a = 0x5B00; a + sizeof t3 <= 65536 && !r; a++) if (!memcmp(sbx->m + a, t3, sizeof t3)) r = 3;
    free(sbx); sbx = NULL;
    return r;
}

/* The Speedlock type of a tape, 0 if there is none; why = the reason in words */
static int speedlock_type(const Tape *t, char *why, size_t wsz)
{
    static const uint8_t dec[] = { 0x7E, 0xA8, 0x47, 0x77, 0x23, 0x7C, 0xB5, 0x28, 0x02, 0x18, 0xF5 };
    const TBlock *code = NULL; unsigned at = 0;
    for (size_t i = 0; i < t->nblk; i++) {
        const TBlock *b = &t->blk[i];
        if (!b->data || b->len < 800) continue;
        const uint8_t *d = b->data;
        if (b->len <= 2000 && memci(d, b->len, "Protected by SPEEDLOCK")) {
            snprintf(why, wsz, "\"Protected by SPEEDLOCK\" stub of %zu bytes (type 1: up to 1564, type 2: 1772 and more)", b->len);
            return b->len < 1700 ? 1 : 2;
        }
        if (b->len <= 1000 && memci(d, b->len, "23659") && memci(d, b->len, "23662") && memci(d, b->len, "23641") && memci(d, b->len, "23620")) {
            snprintf(why, wsz, "the earliest stub: %zu bytes of BASIC with POKEs to 23659-23620, no text", b->len); return 1;
        }
        if (d[0] == 0xFF) {
            static const uint8_t pat[] = { 0xF9, 0xC0, 0x28, 0x28, 0xBE, '2', '3', '6', '3', '5' };
            for (size_t k = 0; b->len > 2000 && k + sizeof pat <= 80; k++) if (!memcmp(d + k, pat, sizeof pat)) {
                snprintf(why, wsz, "one BASIC block of %zu bytes: RANDOMIZE USR ((PEEK 23635 + ...)", b->len); return 7; }
            for (size_t k = 1; k + sizeof dec <= 120 && k + sizeof dec <= b->len; k++) if (!memcmp(d + k, dec, sizeof dec)) {
                code = b;
                if (i && t->blk[i - 1].data && t->blk[i - 1].len == 19 && t->blk[i - 1].data[1] == 3) at = t->blk[i - 1].data[14] | t->blk[i - 1].data[15] << 8;
                break;
            }
        }
        if (code) break;
    }
    if (!code) return 0;
    for (const TBlock *b = code + 1; b < t->blk + t->nblk; b++) {
        if (!b->data || b->len < 14) continue;
        if (b->len >= 250 && b->len <= 290 && (!memcmp(b->data, "\x70\xCF\x00\x9F", 4) || !memcmp(b->data, "\x7B\xF8\xCB\x48", 4))) {
            snprintf(why, wsz, "decrypter CODE block of %zu bytes and a %zu-byte parameter block; bits %u/%u (type 5: 564, type 6: 714 or 753)", code->len, b->len, b->zero, b->one);
            return b->zero >= 650 ? 6 : 5;
        }
        break;
    }
    int r = speedlock_loop(code->data + 1, code->len - 2, at);
    snprintf(why, wsz, "decrypter CODE block of %zu bytes at %04X%s", code->len, at, r == 4 ? "; its tape loop has the type 4 delay (LD A,16; DEC A; JR NZ)" :
             r == 3 ? "; its tape loop is the type 3 one" : "; its tape loop was not recognised");
    return r ? r : -1;
}

void ident_tape(const Tape *t, Ident *id, const char *db)
{
    memset(id, 0, sizeof *id);
    snprintf(id->family, sizeof id->family, "Unknown");

    /* ---- scan the ROM-speed blocks for the loader's own text ---- */
    int year_cooke = 0, has_cooke = 0, has_search = 0, has_gremlin = 0, has_owens = 0, has_di = 0, has_hewson = 0, has_chipf = 0, has_ply1 = 0, has_ply2 = 0, has_ply1b = 0, has_nova = 0, has_lazer = 0, has_busy = 0;
    int has_sla = 0, has_uni = 0, n_uniq = 0, n_unih = 0, has_edge = 0, has_mmega = 0, n_mmega = 0, has_jet = 0, jet_hdr = 0, has_inject = 0, has_excel = 0, has_alk2 = 0, has_zydro = 0, has_spl = 0, has_rqf = 0, mg_delay = 0, has_msph = 0, has_haxpoc = 0, has_flash = 0, has_cyber = 0, cyber_ver = 0, has_soft = 0, has_soft2 = 0, has_sl = 0, has_alk = 0, has_bleep = 0, has_pl = 0, pl48 = 0, tel = 0, year_sl = 0, year_alk = 0, late_sl = 0;
    size_t stub_len = 0, nstd = 0, nturbo = 0, nother = 0;
    for (size_t i = 0; i < t->nblk; i++) {
        const TBlock *b = &t->blk[i];
        if (!b->data || !b->len) { if (b->id == 0x12 || b->id == 0x13) nother++; continue; }
        {   /* (checked on every block: some dumps record the loader block a little off ROM speed) */
            const uint8_t *d = b->data;
            /* Players' loaders: a CODE block that decrypts itself with the R register (LD R,A; LD A,R; XOR (HL); LD (HL),A).
               Players 1 (Joe Blade 3, Psycho City, Cobra Force, Task Force, ...): 512 bytes at 65024,
               DI; LD HL,FExx (FF00 on Fernandez Must Die); XOR A; LD R,A; LD A,R; XOR (HL); LD (HL),A.  Players 2 (Joe Blade, Thing, Tanium, Metal Army,
               Andy Capp, Tetris, ...): 448 bytes at 32768 or 65088, LD HL,FE53; LD BC,0180; DI; XOR A; LD R,A; ... */
            if (b->len == 514 && d[0] == 0xFF) {
                static const uint8_t p1[] = { 0xAF, 0xED, 0x4F, 0xED, 0x5F, 0xAE, 0x77 };
                if (d[1] == 0xF3 && d[2] == 0x21 && (d[4] == 0xFE || d[4] == 0xFF) && !memcmp(d + 5, p1, sizeof p1)) has_ply1 = 1;
            }
            if (b->len == 450 && d[0] == 0xFF) {
                static const uint8_t p2[] = { 0x21, 0x53, 0xFE, 0x01, 0x80, 0x01, 0xF3, 0xAF, 0xED, 0x4F, 0xED, 0x5F, 0xAE, 0x77,
                                              0x23, 0x0B, 0x78, 0xB1, 0x20, 0xF4 };
                if (!memcmp(d + 1, p2, sizeof p2)) has_ply2 = 1;
            }
            /* Players 1, earlier form (Cybernation, Xanthius): the CODE block is a copy of LD-BYTES with its own border
               colours, LD A,0F; OUT (FE),A ... AND 20; OR 05 (the ROM has OR 02) */
            /* Novaload 48 (Graham "Jedi" Mason for PSS: Swords & Sorcery, The Covenant, Theatre Europe, Macadam Bumper):
               the BASIC says "PROTECTED BY NOVALOAD 48"; the first turbo block is 22 bytes with flag 07: DI; XOR A; LD DE,FFFF */
            if (b->standard && memci(d, b->len, "NOVALOAD")) has_nova = 1;
            /* LazerLoad 48: the same loader under another name, on Macadam Bumper (ERE Informatique, published by PSS):
               "Protected By LazerLoad 48 ... Written By Jedi Of Pss"; same 22-byte flag-07 block */
            if (b->standard && memci(d, b->len, "LAZERLOAD 48")) has_lazer = 1;
            /* Cyberload (Adrian Singh; Silverbird re-releases of Cauldron, Cauldron II, Antiriad): a CODE block "Loader" at 8192
               with the text "Cyberlode V 1.1" (WoS spells it Cyberlode), a 1002-byte block with flag 07, then the game */
            if (b->standard) {
                const uint8_t *cy = memci(d, b->len, "CYBERLODE");
                if (!cy) cy = memci(d, b->len, "CYBERLOAD");
                if (cy) {
                    has_cyber = 1;
                    for (const uint8_t *q = cy + 9; q < cy + 16 && q + 2 < d + b->len; q++)
                        if (*q >= '0' && *q <= '9' && q[1] == '.' && q[2] >= '0' && q[2] <= '9') { cyber_ver = (*q - '0') * 10 + q[2] - '0'; break; }
                }
            }
            /* Really-quite-fast loader (Mark Incley 1988; Gremlin's Gary Lineker's Superskills): a 258-byte CODE block at 49152 with that
               text, then turbo blocks (bits 582/1164) with 3-byte marker blocks between the 16K pages */
            if (b->standard && memci(d, b->len, "QUITE-FAST LOADER")) has_rqf = 1;
            /* Zydroload (Isidro Gilabert "Zydro", New Frontier 1989-90: The Light Corridor, Hostages, North & South, Time Out, Magic
               Johnson's Basketball): turbo blocks with 11- or 12-byte header blocks before each data block (bits ~595/1190).  Its
               LD-EDGE sets the border from R: ... 79 2F 4F ED 5F E6 07 F6 08 D3 FE 37 C9 (Sword of the Samurai and Shooting Range have
               it too, on ROM-speed tapes only, hence the turbo-block condition below) */
            if (b->standard) {
                static const uint8_t zy[] = { 0x3E,0x7F,0xDB,0xFE,0x1F,0xA9,0xE6,0x20,0x28,0xF4,0x79,0x2F,0x4F,0xED,0x5F,0xE6,0x07,0xF6,0x08,0xD3,0xFE,0x37,0xC9 };
                if (memmem(d, b->len, zy, sizeof zy)) has_zydro = 1;
            }
            /* Software Projects' loader (1984: BC's Quest for Tires, Learning with Leeper): 302 bytes of code in the BASIC program move a
               loader to FF03 that reads all of 4000-FFFB in one headerless block (pilot 2168 x 3223, a 10-pulse sync, bits 780/1170) with an
               edge routine that also tests EAR bit 6, flashes the border and resets on BREAK */
            if (b->standard) {
                static const uint8_t spl[] = { 0x3A,0xFB,0xFF,0x0F,0x0F,0xE6,0x3F,0x47,0x08,0x3E,0x7F,0xDB,0xFE,0xA9,0xE6,0x40,0x20,0x04,0x05,0x20,0xF4,0xC7 };
                if (memmem(d, b->len, spl, sizeof spl)) has_spl = 1;
            }
            /* Mikro-Gen's loader: a copy of the ROM's LD-BYTES whose errors reset the machine (JP NC,0000 / JP C,0000), with LD-EDGE's
               delay changed.  Hyper-Loading (1983-84, Laserwarp, Air Traffic Control): LD A,0D, bits 478/839, all of 4000-FFFF in one
               block (Laserwarp.tzx has the ROM's LD A,16 and is recorded at ROM speed).  Later (1985-86: Pyjamarama, Automania,
               Stainless Steel, Three Weeks in Paradise): LD A,08, bits 595/1190, screen + game blocks; Three Weeks 48K has XOR FE for CPL */
            if (b->standard && d[0] == 0xFF && b->len < 1200) {
                static const uint8_t he[] = { 0x3D, 0x20, 0xFD, 0xA7, 0x04, 0xC8, 0x3E, 0x7F, 0xDB, 0xFE, 0x1F, 0xA9, 0xE6, 0x20, 0x28, 0xF4, 0x79 };
                for (size_t k = 2; k + sizeof he + 3 <= b->len; k++)
                    if (d[k - 2] == 0x3E && (d[k - 1] == 0x0D || d[k - 1] == 0x16 || d[k - 1] == 0x08) && !memcmp(d + k, he, sizeof he)
                        && ((d[k + 17] == 0x2F && d[k + 18] == 0x4F) || (d[k + 17] == 0xEE && d[k + 18] == 0xFE && d[k + 19] == 0x4F))) {
                        int jp0 = 0;
                        for (size_t q = 0; q + 3 <= b->len; q++) if ((d[q] == 0xD2 || d[q] == 0xDA) && d[q + 1] == 0 && d[q + 2] == 0) jp0++;
                        if (jp0 >= 2) mg_delay = d[k - 1];
                        break;
                    }
            }
            /* Microsphere's loader (Skool Daze, Back to Skool, Sky Ranger): a 331-byte BASIC whose code decrypts the loader; then the game
               as one 82109-byte block (bits 426/839; Sky Ranger adds 7170 bytes) */
            if (b->standard && d[0] == 0xFF && b->len < 600) {
                static const uint8_t ms[] = { 0xF1, 0x5F, 0xA8, 0xF2, 0xF3, 0x9E, 0x9E, 0xF6, 0x14, 0x07, 0x31, 0xF6, 0x9A, 0x9A, 0x18, 0x04, 0xE1, 0x8F, 0x47, 0x6F };
                for (size_t k = 0; k + sizeof ms <= b->len; k++) if (!memcmp(d + k, ms, sizeof ms)) { has_msph = 1; break; }
            }
            /* Haxpoc-Lock (Domark's Star Wars, 1987): a 725-byte BASIC whose REM holds "HAXPOC-LOCK  1987  C.SMITH,J.BEAN,D.AUSTIN"
               and "NO MORE 2E'S LEFT!", then the whole game in one turbo block of 66-70K (bits 819/1637, 617/1234 or 611/1222) */
            if (b->standard && memci(d, b->len, "HAXPOC")) has_haxpoc = 1;
            /* Flash Load (New Generation Software: Cliff Hanger; Rabbit: The Great Fire of London, whose menu has "Flash load - On"):
               machine code hidden after a BASIC line 100 of length 0 copies an LD-BYTES of its own (bits 543/839) to FF00 / FB80 that
               ends PUSH AF; XOR A; OUT (FE),A; LD A,7F; IN A,(FE); RRA; IM 1; EI; JR NC,+2; POP AF; RET C; RST 0.  The BASIC also has
               the mastering tool's text "READY TO SAVE FIRST PART" */
            if (b->standard && d[0] == 0xFF && b->len < 2048) {
                static const uint8_t fl[] = { 0xF5, 0xAF, 0xD3, 0xFE, 0x3E, 0x7F, 0xDB, 0xFE, 0x1F, 0xED, 0x56, 0xFB, 0x30, 0x02, 0xF1, 0xD8, 0xC7 };
                for (size_t k = 0; k + sizeof fl <= b->len; k++) if (!memcmp(d + k, fl, sizeof fl)) { has_flash = 1; break; }
            }
            /* later Softlock (PHM Pegasus): CODE "SOFTLOCK (c)",23296,511 starting DI; LD HL,5B10; LD B,90; LD A,(HL); XOR L; XOR H */
            if (b->len == 19 && d[0] == 0x00 && d[1] == 3 && memci(d, b->len, "SOFTLOCK")) has_soft2 = 1;
            if (b->len == 513 && d[0] == 0xFF && !memcmp(d + 5, "\xF3\x21\x10\x5B\x06\x90\x7E\xAD\xAC\x77", 10)) has_soft2 = 1;
            if (b->len == 22 && d[0] == 0x07 && d[1] == 0xF3 && d[2] == 0xAF && d[3] == 0x11 && d[4] == 0xFF && d[5] == 0xFF) has_nova = 1;
            if (b->len <= 1100 && d[0] == 0xFF) {
                static const uint8_t pb[] = { 0x14, 0x08, 0x15, 0xF3, 0x3E, 0x0F, 0xD3, 0xFE, 0xDB, 0xFE, 0x1F, 0xE6, 0x20, 0xF6, 0x05, 0x4F, 0xBF, 0xC0 };
                for (size_t k = 1; k + sizeof pb <= b->len && !has_ply1b; k++) if (!memcmp(d + k, pb, sizeof pb)) has_ply1b = 1;
            }
            /* Micromega (1984-85: Jasper, Braxx Bluff, Kentilla, A Day in the Life): BASIC, a CODE header with a junk type byte,
               then a 600-940 byte block that sums itself and holds its own LD-BYTES; it loads a 16-byte header (name, block
               count), N blocks of 3510 bytes (LD DE,0DB6 ... LD DE,0DAC; ADD HL,DE: they overlap by 10), a header and the last
               block, printing "Loading: NAME nn".  The pilot is short-pulsed (1739 T) and the blocks vary from ROM speed to
               ~1.3x; the loader takes them all */
            if (b->len >= 400 && b->len <= 1200) {
                static const uint8_t m1[] = { 0x11, 0xB6, 0x0D }, m2[] = { 0x11, 0xAC, 0x0D, 0x19 };
                const uint8_t *q1 = memmem(d, b->len, m1, sizeof m1);
                if (q1 && memmem(q1, (size_t)(d + b->len - q1), m2, sizeof m2)) has_mmega = 1;
            }
            if (b->len == 3512 && d[0] == 0xFF) n_mmega++;
            /* UnilODE (Oxford Digital Enterprises 1986, Domark's Trivial Pursuit): the ROM-speed main program holds the question-tape
               loader (IN B,(C) / IN A,(C); XOR B; AND 40 edge loop, random border from R) and the text "UnilODE (c)1986 ODE".  The
               question tapes are turbo blocks only (pilot pulses ~465 T, ~12 of them, bits ~472/945) that the TZX records as
               ~250 bytes of 01 filler first; one 272-byte block per question set, then ~16K of questions */
            /* Speedlock Associates loader (Virgin's Dan Dare II, 1988): the Speedlock type 7 BASIC line RANDOMIZE USR ((PEEK 23635 +
               256 * PEEK 23636) + 59), but a stub of only 713 bytes (type 7's are 2400-5800); its loader (at D000) is type 7's, and the
               first stage, decrypted in six passes, carries "(c) 1987 Speedlock Associates" */
            if (b->standard && d[0] == 0xFF && b->len >= 400 && b->len <= 2000) {
                static const uint8_t sa[] = { 0xF9, 0xC0, 0x28, 0x28, 0xBE, '2', '3', '6', '3', '5' };
                for (size_t k = 0; k + sizeof sa <= 80; k++) if (!memcmp(d + k, sa, sizeof sa)) { has_sla = 1; break; }
            }
            if (b->len > 1000) {
                static const uint8_t ul[] = { 0x0E, 0xFE, 0xED, 0x40, 0x24, 0xC8, 0xED, 0x78, 0xA8, 0xE6, 0x40 };
                if (memmem(d, b->len, ul, sizeof ul)) has_uni = 1;     /* (the Hit Squad release has no "UnilODE" text) */
            }
            if (!b->standard && b->len >= 256 && d[0] == 0x01) {
                size_t k = 1; while (k < 200 && d[k] == 0x01) k++;
                if (k == 200) { n_uniq++; if (b->len >= 270 && b->len <= 274) n_unih++; }
            }
            /* Erbe's question tapes (Genus Edition tape 2) hold the same sets recorded as decoded bytes (ID 14): a 19- or 20-byte set header
               starting 24, then the questions starting DB, the marker the UnilODE loader waits for */
            if (!b->standard && (b->len == 19 || b->len == 20) && d[0] == 0x24 && i + 1 < t->nblk) {
                for (size_t j = i + 1; j < t->nblk; j++) {
                    const TBlock *nb = &t->blk[j];
                    if (!nb->data || !nb->len) continue;
                    if (!nb->standard && nb->len > 4000 && nb->data[0] == 0xDB) { n_uniq += 2; n_unih++; }
                    break;
                }
            }
            /* The Edge (1986-87: Starbike, Psytraxx, Brian Bloodaxe): a 292-byte BASIC whose code (from 5CD5) copies 256 bytes to FF00
               (LD HL,5CE3; LD DE,FF00; LD BC,0100; LDIR; JP FF00), then LD SP,FFFF and loads the blocks of a table at FFC7 down
               (screen, game) with the ROM's LD-EDGE and its own timings: no flag byte, short pilots (250 pulses), bits 550/1100;
               "LD ERR" on an error.  Brian Bloodaxe has a 42-byte BASIC before it and loads its last block with the ROM */
            if (b->len >= 200 && b->len <= 600) {
                static const uint8_t eg[] = { 0xED, 0xB0, 0xC3, 0x00, 0xFF, 0x31, 0xFF, 0xFF, 0x21, 0xC7, 0xFF };
                if (memmem(d, b->len, eg, sizeof eg) && memmem(d, b->len, "LD ERR", 6)) has_edge = 1;
            }
        }
        if (b->standard) {
            nstd++;
            const uint8_t *d = b->data, *e = d + b->len, *q;
            if ((q = memci(d, b->len, "SPEEDLOCK"))) {
                has_sl = 1; stub_len = b->len;
                if (!year_sl) {
                    const uint8_t *s = memci(d, b->len, "Jones");       /* "... David Aubrey Jones 1985" */
                    if (!s) s = memci(d, b->len, "Software");
                    year_sl = find_year(s ? s : q, e);
                }
                if (memci(d, b->len, "Tel:")) tel = 1;
            }
            /* Alkatraz 2 (version 2; US Gold 1990-91: Outrun Europa, Gauntlet 3, Shadow Dancer, Strider II): no text in the clear.
               10 RANDOMIZE USR 23775 (shown as 35345) runs DI; LD SP,5CCB; LD C,key; LD HL,5CF3; LD DE,0480; XOR loop, which
               decrypts the loader (which starts LD HL,5D01; LD DE,xx00; LD BC,0400; PUSH DE; LDIR; RET, then leftover assembler
               text: "CASSETTE VERSION OF LOADER -", Shadow Dancer "WRITE "LOADER.CAS"").  Turbo blocks follow, each after a 13-byte
               header block with flag E9 (sync 714/714, bits 564/1129) */
            if (b->standard && b->len >= 0x5CF3 - 0x5CCB + 0x40) {
                static const uint8_t a2a[] = { 0xF3,0x31,0xCB,0x5C,0x0E }, a2b[] = { 0x21,0xF3,0x5C,0x11,0x80,0x04,0x79,0xAE,0x77,0x23,0x1B,0x7A,0xB3,0x20 };
                const uint8_t *q2 = memmem(d, b->len, a2a, sizeof a2a);
                if (q2 && q2 + 6 + sizeof a2b <= d + b->len && !memcmp(q2 + 6, a2b, sizeof a2b)) {
                    static uint8_t dec[0x480]; size_t st = (size_t)(q2 - d) + 0x5CF3 - 0x5CDF, n2 = 0;
                    for (; st + n2 < b->len && n2 < sizeof dec; n2++) dec[n2] = d[st + n2] ^ q2[5];
                    static const uint8_t c1[] = { 0x21,0x01,0x5D,0x11,0x00 }, c2[] = { 0x01,0x00,0x04,0xD5,0xED,0xB0,0xC9,0x3E,0x00,0x21,0xE1,0xE9,0x22,0x00,0xFF,0xCD,0x00,0xFF };
                    if (n2 > 30 && !memcmp(dec + 1, c1, sizeof c1) && !memcmp(dec + 7, c2, sizeof c2)) has_alk2 = 1;   /* LD HL,5D01; LD DE,xx00; LD BC,0400; ...; LDIR */
                }
            }
            if ((q = memci(d, b->len, "ALKATRAZ")) || (q = memci(d, b->len, "ALCATRAZ"))) {
                has_alk = 1; stub_len = b->len;
                if (!year_alk) year_alk = find_year(q, e);
            }
            /* later Speedlock stubs carry no text; their BASIC starts  INK 0: PAPER 0: RANDOMIZE USR ((PEEK 23635 + ... */
            if (b->len > 1000 && d[0] == 0xFF && !has_sl && !has_alk) {
                static const uint8_t pat[] = { 0xF9, 0xC0, 0x28, 0x28, 0xBE, '2', '3', '6', '3', '5' };
                size_t lim = b->len < 80 ? b->len : 80;
                for (size_t k = 0; k + sizeof pat <= lim; k++) if (!memcmp(d + k, pat, sizeof pat)) { late_sl = 1; stub_len = b->len; break; }
            }
            /* Softlock (Firebird 1984-86: Elite, Rasputin, Chimera): the BASIC's machine code starts LD IYL,A; DEC SP; DEC SP;
               POP BC; LD HL,0; PUSH HL; POP IX; LD A,2E and sums the screen for its decrypter's key.  Often, not always, a
               line reads "SOFTLOCKtm (c) 1984" */
            if (b->len < 2048 && d[0] == 0xFF) {
                static const uint8_t sl[] = { 0xFD, 0x6F, 0x3B, 0x3B, 0xC1, 0x21, 0x00, 0x00, 0xE5, 0xDD, 0xE1, 0x3E, 0x2E };
                for (size_t k = 0; k + sizeof sl <= b->len; k++) if (!memcmp(d + k, sl, sizeof sl)) { has_soft = 1; break; }
            }
            if (memci(d, b->len, "BLEEPLOAD") || memci(d, b->len, "BLEEP LOAD")) has_bleep = 1;
            /* D. G. Cooke's loader in the BASIC: "(C) D.G.COOKE 1987" (Gremlin Multiload: Deflektor, Blood Brothers);
               the same code signed "COPYRIGHT SEARCH 1987" is the Search Loader (The Final Matrix; Hewson's Ranarama) */
            /* CRL's Injectaload / Excelerator (1987-88): ROM BASIC + code ("Injectaload Loading System" (3D Game Maker, Book
               of the Dead, Ninja Hamster) or "The Excelerator Loader ... Coded By Merlin" (Jack the Ripper, The Last Mohican,
               Loads of Midnight)), a 1002-byte flag-7 block, then one ~55K turbo block at double speed (582/1164) */
            /* Jet-Load (Sigmasoft 1985; Central Solutions: Dungeon Dare, Classroom Chaos, Prelude, Just Imagine): BASIC, then a
               CODE header named "JET" + the LOAD token (EF) and a ~205-230 byte block holding the ROM's LD-BYTES copied
               into RAM with new timing constants and its own calls, then the turbo blocks (bits ~510-550/1050-1100).
               Some dumps record the BASIC slightly off ROM speed; it reads "'JET-LOAD' BY SIGMASOFT" on some */
            if (b->len == 19 && d[0] == 0x00 && d[1] == 0x03 && !memcmp(d + 2, "JET\xEF", 4)) jet_hdr = 1;
            else if (jet_hdr == 1 && b->len >= 150 && b->len < 400) {
                static const uint8_t ldb[] = { 0x79, 0xEE, 0x03, 0x4F, 0x26, 0x00, 0x06, 0xB0, 0x18, 0x1F, 0x08, 0x20, 0x07, 0x30, 0x0F, 0xDD, 0x75, 0x00 };
                jet_hdr = 2; if (memmem(d, b->len, ldb, sizeof ldb)) has_jet = 1;
            }
            if (memci(d, b->len, "'JET-LOAD'")) has_jet = 1;
            if (memci(d, b->len, "Injectaload Loading System")) has_inject = 1;
            if (memci(d, b->len, "Excelerator Loader") || memci(d, b->len, "Excelerator Loading System")) has_excel = 1;
            if (memci(d, b->len, "D.G.COOKE")) { has_cooke = 1; const uint8_t *qc = memci(d, b->len, "D.G.COOKE"); if (!year_cooke) year_cooke = find_year(qc, d + b->len); }
            if (memci(d, b->len, "COPYRIGHT SEARCH")) has_search = 1;
            /* Paul Owens' Ocean loader (Rainbow Islands, Chase H.Q., Cabal, The Untouchables): a 3870-byte BASIC
               block, the same on every tape apart from the header, holding the text "CHEBICHEV" */
            if (b->len >= 3860 && b->len <= 3880 && memci(d, b->len, "CHEBICHEV")) has_owens = 1;
            /* Digital Integration's turbo loader (Tomahawk, TT Racer, ATF, Bobsleigh): a 994-byte BASIC block that
               POKEs 23730 and decodes its machine code with  FOR x=65300 TO 65535  (later DI games use Speedlock) */
            if (b->len == 994 && d[0] == 0xFF) {
                static const uint8_t dib[] = { 0x10, 0x00, 0xDB, 0x03, 0x16, 0xFF, 0xFF, 0xF4, '2', '3', '7', '3', '0', 0x0E,
                                               0x00, 0x00, 0x44, 0x5C, 0x99, 0x2C, '2', '0', 0x0E, 0x00, 0x00, 0x12, 0x00, 0x11,
                                               0x3A, 0xEB, 'x', '=', '6', '5', '3', '0', '0' };
                if (!memcmp(d + 1, dib, sizeof dib)) has_di = 1;
            }   /* not the game's own copy (Los Intocables) */
            /* Hewson Slowload (Exolon, Zynaps, Nebulus, Cybernoid, Marauder, ...): a 768-byte CODE block at 64512 (FC00)
               that decrypts itself (LD BC,02xx; LD HL,FC13; LD DE,FC14; chain XOR) into a copy of the ROM's LD-BYTES which
               keeps the border black and shows a counter; the game blocks are ordinary ROM-speed blocks */
            if (b->len == 770 && d[0] == 0xFF) {
                static const uint8_t hwb[] = { 0x21, 0x13, 0xFC, 0x11, 0x14, 0xFC, 0x1A, 0xAE, 0x77, 0x23, 0x13, 0x0B, 0x78, 0xB1, 0x20, 0xF6 };
                if (d[1] == 0x01 && d[3] == 0x02 && !memcmp(d + 4, hwb, sizeof hwb)) has_hewson = 1;
            }
            /* Hewson's Chip Factory loader (Technician Ted, 1984): machine code in the BASIC's REM, signed "THE CHIP FACTORY
               BY S.MARSDEN AND D.COOKE"; it loads the ROM-speed game block onto a black screen with little men walking back
               and forth and a countdown "TIME TO LOAD - T MINUS" */
            if (memci(d, b->len, "THE CHIP FACTORY") && memci(d, b->len, "MARSDEN") && memci(d, b->len, "TIME TO LOAD")) has_chipf = 1;
            /* Busy soft loader (Slavomir Labsky, for Ultrasoft: Quadrax, Kliatba noci, Tetris 2): a BASIC line whose machine
               code decrypts the rest with the R register (LD R,A; LD A,R; ADD A,C; XOR IXL; LD C,A; XOR (HL); LD (HL),A;
               INC HL; DEC DE; LD A,D; OR E; JR NZ); its CODE blocks have 20-byte headers with odd names ("e45-98s-3") */
            {
                static const uint8_t bsy[] = { 0xED, 0x4F, 0xED, 0x5F, 0x81, 0xDD, 0xAD, 0x4F, 0xAE, 0x77, 0x23, 0x1B, 0x7A, 0xB3, 0x20, 0xF2 };
                for (size_t k = 0; k + sizeof bsy <= b->len && k < 128; k++) if (!memcmp(d + k, bsy, sizeof bsy)) { has_busy = 1; break; }
            }
            /* Gremlin Turbo's edge loop: LD A,0A (0B on Rocco); DEC A; JR NZ, then LD B,9C / LD B,C9 before CALL LD-EDGE
               and CP E5 (LD A,E5; CP B; RL L).  Ocean/Imagine double-speed loaders use 0C / 8E / BE / EB. */
            {
                static const uint8_t pb1[] = { 0x06, 0x9C, 0xCD }, pb2[] = { 0x06, 0xC9, 0xCD }, pcp[] = { 0x3E, 0xE5, 0xB8, 0xCB, 0x15 };
                int dl = 0;
                for (size_t k = 0; k + 5 <= b->len; k++)
                    if (d[k] == 0x3E && (d[k+1] == 0x0A || d[k+1] == 0x0B) && d[k+2] == 0x3D && d[k+3] == 0x20 && d[k+4] == 0xFD) { dl = 1; break; }
                if (dl && memmem(d, b->len, pb1, 3) && memmem(d, b->len, pb2, 3) && memmem(d, b->len, pcp, 5)) has_gremlin = 1;
            }
            /* Incentive's Power-Load: the BASIC says "POWER-LOAD48  BY INCENTIVE SOFTWARE" */
            if ((q = memci(d, b->len, "POWER-LOAD")) || (q = memci(d, b->len, "POWERLOAD")) || (q = memci(d, b->len, "POWER LOAD"))) {
                has_pl = 1; if (!stub_len) stub_len = b->len;
                const uint8_t *r = q + (q[5] == '-' || q[5] == ' ' ? 10 : 9);
                if (r + 1 < e && r[0] == '4' && r[1] == '8') pl48 = 1;
            }
        } else nturbo++;
    }

    /* Elite Uni-Loader (Elite Systems, Encore, Hit-Pak; loads with a rainbow border): after a ~800 byte "xxxLoad"
       code block at FCxx, headerless ROM-speed blocks numbered by their flag byte: 80 = the 6912-byte screen, then
       81, 82, ... of 4096 bytes each.  (Gremlins 2 numbers its blocks 81.. too, but they are 33-37K: not this.) */
    int uni = 0; size_t uni_n = 0;
    for (size_t i = 0; i + 2 < t->nblk && !uni; i++) {
        const TBlock *b = &t->blk[i];
        if (!b->data || !b->standard || b->len != 6914 || b->data[0] != 0x80) continue;
        size_t n = 0; uint8_t want = 0x81;
        for (size_t j = i + 1; j < t->nblk; j++) {
            const TBlock *c = &t->blk[j];
            if (!c->data) continue;
            if (!c->standard || c->data[0] != want) break;
            n++; want++;
        }
        size_t full = 0;
        for (size_t j = i + 1, k = 0; j < t->nblk && k < n; j++) if (t->blk[j].data) { if (t->blk[j].len == 4098) full++; k++; }
        if (n >= 2 && full + 1 >= n) { uni = 1; uni_n = n; }
    }

    /* Gargoyle Games' loader, also on their FTL (Faster Than Light) label: a ~800-1000 byte CODE block named "L", then
       headerless blocks with flag 99 at ROM pilot/sync with faster bits: 634/1268 (Heavy on the Magick), 829/1658
       (Hydrofool, Shockway Rider, Thundercats; Hydrofool: one 49152-byte block of the whole RAM).  Blue/black border. */
    size_t ftl = 0, ftl_bytes = 0; const TBlock *ftlb = NULL;
    for (size_t i = 0; i < t->nblk; i++) {
        const TBlock *b = &t->blk[i];
        if (b->data && b->len > 1024 && b->data[0] == 0x99 && b->pilot >= 2100 && b->pilot <= 2240 && b->s1 >= 620 && b->s1 <= 710 &&
            b->s2 >= 690 && b->s2 <= 780 && b->zero >= 500 && b->zero <= 900 && b->one >= 2 * b->zero - 40 && b->one <= 2 * b->zero + 40) {
            ftl++; ftl_bytes += b->len; if (!ftlb) ftlb = b;
        }
    }

    /* Gremlin Graphics loaders (Grussu's classification):
       Gremlin Turbo (1985-86): ROM pilot/sync, bits halved (about 460/920 T-states), flag FF data after a ROM-speed
       stub (Metabolis, Monty on the Run, Avenger, Bounder, Jack the Nipper, Way of the Tiger, Future Knight ...).
       Gremlin 2 (MASK, Basil): blocks without a flag byte (first byte 00), pilot about 2550 T-states but only ~1020
       pulses long, odd sync pairs, bits about 560/1120 - 670/1340.
       Gremlin Multiload / Search Loader: see has_cooke / has_search (a big flag-19 block, then level blocks 11, 12 ...). */
    size_t gt = 0, gt_bytes = 0, g2 = 0, f19 = 0; const TBlock *gtb = NULL, *g2b = NULL;
    /* Paul Owens Protection System (Ocean 1989-90): turbo blocks with flag 98, symmetric sync about 714/714 (765-845 on
       some dumps), a "1" bit 2.16 times a "0" bit (735/1590 T-states; some transfers even this out to 763/1526); the
       first is 514-515 bytes, then a 6914-byte screen */
    /* Dinamic's loaders: hundreds of short blocks at ROM bit timings, each with a pilot of only ~11-14 pulses and a
       ~10 ms gap: Dinaload 131-byte blocks (Cosmic Sheriff, Freddy Hardest en Manhattan Sur, Satan, Michel Futbol
       Master, Capitan Trueno, Grand Prix Master), Poliload 36-37-byte blocks (Astro Marine Corps, Rescate Atlantida) */
    size_t dina = 0, poli = 0;
    size_t po = 0, po_bytes = 0, po_rom = 0; int po_head = 0, po_scr = 0; const TBlock *pob = NULL;
    for (size_t i = 0; i < t->nblk; i++) {
        const TBlock *b = &t->blk[i];
        if (b->id == 0x11 && b->data && b->pcount && b->pcount < 200 && b->zero >= 780 && b->zero <= 930 && b->one >= 1560 && b->one <= 1860) {
            if (b->len == 131) dina++;
            else if (b->len == 36 || b->len == 37) poli++;
        }
        /* the Portuguese releases (Chase H.Q., Operation Thunderbolt) keep the loader and its flag-98 blocks at ROM speed */
        if (b->data && b->standard && b->len >= 3 && b->data[0] == 0x98) po_rom += b->len;
        if (b->data && b->len > 16384 && b->data[0] == 0x19) f19++;    /* also at ROM speed (Erbe re-releases) */
        /* the same block recorded as a raw stream of pure-data pieces with no pause between them (Pac-Land.tzx: "MultiLoad
           Block", one pilot and sync, then 8 ID14 pieces ending in part-bytes): flag 19 in the first piece, > 16K in all */
        else if (b->data && b->len >= 2 && b->data[0] == 0x19 && !b->standard && b->pause_ms == 0 && (i == 0 || t->blk[i - 1].pause_ms || !t->blk[i - 1].data)) {
            size_t tot = 0;
            for (size_t j = i; j < t->nblk && t->blk[j].data; j++) { tot += t->blk[j].len; if (t->blk[j].pause_ms) break; }
            if (tot > 16384) f19++;
        }
        if (!b->data || b->standard || !b->len) continue;
        if (b->pilot >= 2050 && b->pilot <= 2200 && b->zero >= 430 && b->zero <= 490 && b->one >= 2 * b->zero - 30 && b->one <= 2 * b->zero + 30) { gt++; gt_bytes += b->len; if (!gtb) gtb = b; }
        if (b->data[0] == 0x98 && b->len >= 3 && b->pilot >= 2050 && b->pilot <= 2300 && b->s1 >= 650 && b->s1 <= 900 && b->s2 >= 650 && b->s2 <= 900
            && b->zero >= 680 && b->zero <= 820 && b->one >= 2 * b->zero - 40 && b->one <= 2 * b->zero + 220) {
            po++; po_bytes += b->len; if (!pob) pob = b;
            if (b->len >= 514 && b->len <= 515 && po == 1) po_head = 1;
            if (b->len >= 6914 && b->len <= 6915) po_scr = 1;
        }
        if (b->data[0] == 0x00 && b->len > 1000 && b->pilot >= 2450 && b->pilot <= 2650 && b->pcount >= 900 && b->pcount <= 1150 && b->zero >= 520 && b->zero <= 700) { g2++; if (!g2b) g2b = b; }
    }

    /* ---- turbo layout ---- */
    const TBlock *big = NULL, *first_turbo = NULL;
    size_t nseq = 0, nsync_stub = 0, nid11 = 0, nid14 = 0, pure_stages = 0, last_pause0 = 0;
    for (size_t i = 0; i < t->nblk; i++) {
        const TBlock *b = &t->blk[i];
        if (b->id == 0x12 && i + 1 < t->nblk && t->blk[i + 1].id == 0x13) nseq++;
        if (!b->data || !b->len || b->standard) continue;
        if (!first_turbo) first_turbo = b;
        if (!big || b->len > big->len) big = b;
        if (b->id == 0x11) nid11++;
        if (b->id == 0x14) nid14++;
        if (b->len <= 2) nsync_stub++; else pure_stages++;
    }
    if (nturbo) {
        const TBlock *lastb = NULL;
        for (size_t i = 0; i < t->nblk; i++) if (t->blk[i].data && t->blk[i].len && !t->blk[i].standard) lastb = &t->blk[i];
        if (lastb && lastb->pause_ms == 0) last_pause0 = 1;
    }

    /* layout line, e.g. "BASIC stub 1423 B | 4 turbo blocks: 1B(6 bits) 21B 1B(5 bits) 43693B | bits 564/1129 | lead-in: pulse sequences 2165/714" */
    {
        char *o = id->layout; size_t left = sizeof id->layout;
        int n = snprintf(o, left, "%zu ROM-speed blocks", nstd); if (n > 0) { o += n; left -= n; }
        if (nturbo) {
            n = snprintf(o, left, " + %zu turbo blocks:", nturbo); if (n > 0) { o += n; left -= n; }
            size_t shown = 0;
            for (size_t i = 0; i < t->nblk && left > 40; i++) {
                const TBlock *b = &t->blk[i];
                if (!b->data || !b->len || b->standard) continue;
                if (++shown > 6) { n = snprintf(o, left, " ..."); if (n > 0) { o += n; left -= n; } break; }
                if (b->used_bits != 8) n = snprintf(o, left, " %zuB(%d bits)", b->len, b->used_bits);
                else n = snprintf(o, left, " %zuB", b->len);
                if (n > 0) { o += n; left -= n; }
            }
            if (big) { n = snprintf(o, left, "; bits %u/%u", big->zero, big->one); if (n > 0) { o += n; left -= n; } }
        }
    }

    /* ---- classify ---- */
    int speedlike_bits = big && within(big->zero, 565, 4) && within(big->one, 1130, 4);
    int seq_leadin = nseq >= 2 && nid14 >= 1;
    int id11_leadin = nid11 >= 1 && first_turbo && first_turbo->pcount > 1000 && first_turbo->s1 && first_turbo->s1 == first_turbo->s2;
    size_t bleep_like = 0;
    for (size_t i = 0; i < t->nblk; i++) { const TBlock *b = &t->blk[i]; if (b->data && !b->standard && b->len >= 250 && b->len <= 300) bleep_like++; }
    if (bleep_like * 10 < nturbo * 7) bleep_like = 0;
    const char *fam = NULL;

    /* (before the Speedlock text: the Excelerator BASIC jokes "Cracking Any Speedlock Program Which is Dead Dead Easy") */
    if (has_sla && nturbo) {
        fam = "Speedlock Associates"; id->confidence = 3;
        ev(id, "Speedlock type 7's BASIC line RANDOMIZE USR ((PEEK 23635 + ...) in a short stub (type 7's are 2400+ bytes)");
        ev(id, "its loader decrypts the text \"(c) 1987 Speedlock Associates\" when it runs");
    }
    else if (n_uniq >= 2 && n_unih >= 1 && (size_t)n_uniq == nturbo && !nstd) {
        fam = "UnilODE"; id->confidence = 3;
        ev(id, "%d question sets for Trivial Pursuit's UnilODE loader (Oxford Digital Enterprises): data the main program loads during play", n_unih);
    }
    else if (has_uni) {
        fam = "UnilODE"; id->confidence = 3;
        ev(id, "a program holding the UnilODE question-tape loader (Oxford Digital Enterprises, Trivial Pursuit); the program itself loads at ROM speed");
    }
    else if (has_edge && nturbo) {
        fam = "The Edge"; id->confidence = 3;
        ev(id, "a BASIC loader that copies itself to FF00 and loads a table of turbo blocks with no flag byte, \"LD ERR\" on an error (The Edge)");
    }
    else if (has_mmega && n_mmega >= 2) {
        fam = "Micromega"; id->confidence = 3;
        ev(id, "a self-summing loader block that loads the game in %d blocks of 3510 bytes (Micromega's loading scheme)", n_mmega);
    }
    else if (has_jet && nturbo) {
        fam = "Jet-Load"; id->confidence = 3;
        ev(id, "a CODE block named \"JET\" + LOAD holding the ROM's LD-BYTES copied with new timings, or \"'JET-LOAD'\" text (Sigmasoft), then turbo blocks");
    }
    else if ((has_inject || has_excel) && nturbo) {
        fam = "Injectaload / Excelerator"; id->confidence = 3;
        ev(id, "a ROM-speed loader signed \"%s\" (CRL), then turbo blocks", has_excel ? "The Excelerator Loader" : "Injectaload Loading System");
    }
    else if (has_sl && !has_alk && !has_excel) { fam = "Speedlock"; id->confidence = 3; ev(id, "stub text \"SPEEDLOCK Protection System\" found in a %zu byte ROM-speed block", stub_len); id->year = year_sl; }
    else if (has_alk && !has_sl) { fam = "Alkatraz"; id->confidence = 3; ev(id, "stub text \"ALKATRAZ PROTECTION SYSTEM\" found in a %zu byte ROM-speed block", stub_len); id->year = year_alk; }
    else if (has_alk2 && nturbo) {      /* (the Erbe ROM-speed re-release of Outrun Europa has the stub too: Standard ROM) */
        fam = "Alkatraz"; id->confidence = 3;
        ev(id, "Alkatraz 2's XOR decrypter at 5CDF in the BASIC, and the loader it decrypts (LD HL,5D01 ... LD BC,0400; PUSH DE; LDIR)");
    }
    else if (has_alk && has_sl) { fam = "Speedlock"; id->confidence = 1; ev(id, "both Speedlock and Alkatraz text present; taking the first"); id->year = year_sl; }
    else if (late_sl) {
        fam = "Speedlock"; id->confidence = nturbo ? 3 : 2;
        ev(id, "%zu byte BASIC stub starting INK/PAPER 0: RANDOMIZE USR ((PEEK 23635 + ...), the later Speedlock series (no text in stub)", stub_len);
    }
    else if (ftl && ftl_bytes >= 16384) {
        fam = "Gargoyle/FTL loader"; id->confidence = 3;
        ev(id, "%zu headerless block(s) with flag 99 (%zu bytes) at ROM pilot/sync and bits %u/%u T-states: the Gargoyle "
               "Games loader (also on their FTL label)", ftl, ftl_bytes, ftlb->zero, ftlb->one);
    }
    else if ((has_cooke || has_search) && f19) {
        fam = has_search ? "Search Loader" : "Gremlin Multiload"; id->confidence = 3;
        ev(id, "a ROM-speed loader signed \"%s\", then a long flag-19 block (D. G. Cooke's loader)",
           has_search ? "COPYRIGHT SEARCH" : "D.G.COOKE");
    }
    else if (g2 >= 2) {
        fam = "Gremlin 2"; id->confidence = 3;
        ev(id, "%zu turbo blocks without a flag byte, pilot %u T-states but only ~%u pulses, sync %u/%u, bits %u/%u: Gremlin's "
               "second loader (MASK, Basil the Great Mouse Detective)", g2, g2b->pilot, g2b->pcount, g2b->s1, g2b->s2, g2b->zero, g2b->one);
    }
    else if (has_gremlin && gt && gt_bytes >= 4096) {
        fam = "Gremlin Turbo"; id->confidence = 3;
        ev(id, "%zu turbo block(s) (%zu bytes) at ROM pilot/sync with halved bit timings %u/%u: the 1985-86 Gremlin Turbo "
               "loader (its edge-loop timing constants are in the ROM-speed code)", gt, gt_bytes, gtb->zero, gtb->one);
    }
    else if (dina >= 100) {
        fam = "Dinaload"; id->confidence = 3;
        ev(id, "%zu blocks of 131 bytes at ROM bit timings, each with a pilot of only a few pulses: Dinamic's Dinaload", dina);
    }
    else if (poli >= 300) {
        fam = "Poliload"; id->confidence = 3;
        ev(id, "%zu blocks of 36-37 bytes at ROM bit timings, each with a pilot of only a few pulses: Dinamic's Poliload "
               "(it runs a game on screen while it loads)", poli);
    }
    else if (has_nova && has_lazer && big && big->len >= 4096 && big->data[0] == 0x07) {
        fam = "LazerLoad 48"; id->confidence = 3;
        ev(id, "LazerLoad 48 (\"Written By Jedi Of Pss\": Novaload 48 under another name): turbo blocks with flag 07 (bits %u/%u "
               "T-states), the first a 22-byte block of loader code", big->zero, big->one);
    }
    else if (has_nova && big && big->len >= 4096 && big->data[0] == 0x07) {
        fam = "Novaload 48"; id->confidence = 3;
        ev(id, "Novaload 48 (Graham \"Jedi\" Mason, PSS): turbo blocks with flag 07 (bits %u/%u T-states), the first a 22-byte "
               "block of loader code", big->zero, big->one);
    }
    else if (has_ply1b && !has_ply1 && !has_ply2 && big && big->len >= 4096) {
        fam = "Players 1"; id->confidence = 3;
        ev(id, "a CODE block holding a copy of LD-BYTES with its own border colours (OR 05), then turbo data (bits %u/%u "
               "T-states): the earlier Players 1 loader (Cybernation, Xanthius)", big->zero, big->one);
    }
    else if ((has_ply1 || has_ply2) && big && big->len >= 4096) {
        fam = has_ply1 ? "Players 1" : "Players 2"; id->confidence = 3;
        ev(id, "a %s-byte CODE block that decrypts itself with the R register, then turbo blocks with flag 00 (bits %u/%u "
               "T-states): the Players loader %s", has_ply1 ? "512" : "448", big->zero, big->one,
           has_ply1 ? "used on Joe Blade 3, Psycho City, Task Force" : "used on Joe Blade, Thing, Tanium, Metal Army");
    }
    else if (has_hewson) {
        fam = "Hewson Slowload"; id->confidence = 3;
        ev(id, "a 768-byte CODE block at 64512 (FC00) that decrypts itself into a copy of the ROM loader with a black border "
               "and a block counter; the game is in ROM-speed blocks: Hewson Slowload");
    }
    else if (has_chipf) {
        fam = "Hewson Chip Factory loader"; id->confidence = 3;
        ev(id, "a BASIC block with machine code in its REM signed \"THE CHIP FACTORY BY S.MARSDEN AND D.COOKE\", loading the "
               "game in ROM-speed blocks onto a black screen with walking men and a countdown: Hewson's Chip Factory loader "
               "(Technician Ted)");
    }
    else if (has_busy) {
        fam = "Busy soft loader"; id->confidence = 3;
        ev(id, "a BASIC block whose machine code decrypts the loader with the R register (Busy soft's loader for Ultrasoft: "
               "\"Loader by Busy soft\", \"Hardware error !\"); the game is in ROM-speed blocks with 20-byte headers");
    }
    else if (has_di && big && big->len >= 16384) {
        fam = "Digital Integration loader"; id->confidence = 3;
        ev(id, "the 994-byte BASIC that decodes its loader at 65300-65535, then turbo blocks (%zu bytes, bits %u/%u T-states) "
               "each after a long pilot, a short higher tone and one sync pulse: Digital Integration's turbo loader",
           big->len, big->zero, big->one);
    }
    else if (po && po_bytes >= 8192 && (has_owens || (po >= 3 && po_head && po_scr))) {
        fam = "Paul Owens Protection System"; id->confidence = has_owens ? 3 : 2;
        ev(id, "%zu turbo blocks with flag 98 (%zu bytes), sync %u/%u, bits %u/%u T-states%s%s: Paul Owens' Ocean loader",
           po, po_bytes, pob->s1, pob->s2, pob->zero, pob->one, pob->one > 2 * pob->zero + 40 ? " (a 1 bit longer than two 0 bits)" : "",
           has_owens ? ", BASIC with \"CHEBICHEV\"" : "");
    }
    else if (has_owens && po_rom >= 8192) {
        fam = "Paul Owens Protection System"; id->confidence = 3;
        ev(id, "the BASIC with \"CHEBICHEV\" and %zu bytes of flag-98 blocks, recorded at ROM speed: Paul Owens' Ocean loader "
               "(a re-recorded release)", po_rom);
    }
    else if (uni) {
        fam = "Elite Uni-Loader"; id->confidence = 3;
        ev(id, "a 6912-byte screen block with flag 80 followed by %zu ROM-speed 4K blocks numbered 81, 82, ... in their flag byte "
               "(the Uni-Loader cycles the border through all colours while loading)", uni_n);
    }
    else if (has_pl) { fam = "Power-Load"; id->confidence = 3; ev(id, "the text POWER-LOAD%s was found in a ROM-speed block", pl48 ? "48" : ""); }
    else if (has_zydro && nturbo) {
        fam = "Zydroload"; id->confidence = 3;
        ev(id, "Zydro's LD-EDGE that sets the border colour from the R register, in a ROM-speed block, with turbo blocks");
    }
    else if (has_spl && nturbo) {
        fam = "Software Projects loader"; id->confidence = 3;
        ev(id, "Software Projects' loader code (moved to FF03, loads 4000-FFFB in one turbo block) in the BASIC program");
    }
    else if (has_rqf && nturbo) {
        fam = "Really-quite-fast loader"; id->confidence = 3;
        ev(id, "the text \"Really-quite-fast loader. Written by Mark Incley 1988\" in a ROM-speed CODE block");
    }
    else if (mg_delay == 0x16 || ((mg_delay == 0x0D || mg_delay == 0x08) && nturbo)) {   /* (a fast loader cannot read a ROM-speed .tap copy) */
        fam = "Mikro-Gen loader"; id->confidence = 3;
        ev(id, "Mikro-Gen's copy of LD-BYTES (delay LD A,%02X) that resets the machine on a load error%s", mg_delay,
           mg_delay == 0x08 ? "" : ": its Hyper-Loading version");
    }
    else if (has_msph && nturbo) {
        fam = "Microsphere loader"; id->confidence = 3;
        ev(id, "Microsphere's loader: its decrypter in the BASIC, then the game in one 82109-byte block");
    }
    else if (has_haxpoc && nturbo) {
        fam = "Haxpoc-Lock"; id->confidence = 3;
        ev(id, "the text HAXPOC-LOCK (C. Smith, J. Bean, D. Austin, 1987) in the BASIC loader");
    }
    else if (has_flash && nturbo) {
        fam = "Flash Load"; id->confidence = 3;
        ev(id, "New Generation Software's Flash Load: its own LD-BYTES hidden in the BASIC (PUSH AF; XOR A; OUT (FE),A; LD A,7F; IN A,(FE); RRA; IM 1; EI ...)");
    }
    else if (has_cyber) {
        fam = "Cyberload"; id->confidence = 3;
        ev(id, "the text \"Cyberlode\" in a ROM-speed CODE block: Adrian Singh's Cyberload (Silverbird re-releases)");
    }
    else if (has_soft2) {
        fam = "Softlock"; id->confidence = 3;
        ev(id, "a 511-byte self-decrypting CODE block \"SOFTLOCK\" at 5B00, a 38-byte turbo block, then ROM-speed blocks: the later Softlock");
    }
    else if (has_soft) {
        fam = "Softlock"; id->confidence = 3;
        ev(id, "a BASIC block whose machine code sums the screen to get the key of its own decrypter, then builds a faster copy of "
               "the ROM loader at FF00: Softlock (Firebird, 1984)");
    }
    else if (has_bleep) { fam = "Bleepload"; id->confidence = 3; ev(id, "the text BLEEPLOAD was found in a ROM-speed block"); }
    else if (nturbo == 0 && nstd) {
        fam = "Standard ROM loader"; id->confidence = 2;
        ev(id, "every block is ROM-speed; no turbo or custom-timed blocks");
    } else if (nturbo && speedlike_bits && (seq_leadin || id11_leadin) && last_pause0) {
        fam = "Speedlock-style loader"; id->confidence = 2;
        ev(id, "no Speedlock text found, but the layout matches one (bits %u/%u, %s lead-in, last block pause 0)",
           big->zero, big->one, seq_leadin ? "pulse-sequence" : "turbo");
    } else if (nturbo >= 30 && bleep_like) {
        fam = "Bleepload"; id->confidence = 2;
        ev(id, "%zu of %zu turbo blocks are short, near-equal-length blocks (%u/%u bit timings): the Firebird Bleepload pattern "
               "(the loader counts the blocks in hex)", bleep_like, nturbo, big ? big->zero : 0, big ? big->one : 0);
    } else if (nturbo) {
        fam = "Custom turbo loader"; id->confidence = 1;
        ev(id, "turbo blocks with their own timings, no known loader text found");
    }
    if (!fam) fam = "Unknown";
    snprintf(id->family, sizeof id->family, "%s", fam);

    char why[160]; int slt = (has_alk || has_alk2 || (has_sla && nturbo) || has_uni || (n_uniq >= 2 && n_unih >= 1 && (size_t)n_uniq == nturbo && !nstd) || (has_mmega && n_mmega >= 2) || (has_edge && nturbo) || has_inject || has_excel || (has_jet && nturbo)) ? 0 : speedlock_type(t, why, sizeof why);
    if (slt) {
        if (strcmp(fam, "Speedlock")) { fam = "Speedlock"; snprintf(id->family, sizeof id->family, "%s", fam); id->nev = 0; }
        id->confidence = 3; ev(id, "%.138s", why);
    }
    if (id->year) ev(id, "stub is dated %d%s", id->year, tel ? " and carries a phone number" : "");
    if (has_pl && big && nturbo) ev(id, "turbo bit lengths %u/%u T-states (zero/one), about twice ROM speed", big->zero, big->one);
    if (has_sl || has_alk || has_alk2 || late_sl || speedlike_bits) {
        if (big && nturbo) ev(id, "turbo bit lengths %u/%u T-states (zero/one)", big->zero, big->one);
        if (seq_leadin) ev(id, "lead-in sent as %zu tone+sync pulse-sequence pairs (TZX ID12/ID13) before ID14 data", nseq);
        else if (id11_leadin) ev(id, "lead-in sent as TZX ID11 turbo blocks: pilot %u, sync %u/%u", first_turbo->pilot, first_turbo->s1, first_turbo->s2);
        if (nsync_stub) ev(id, "%zu one-byte sync stub block(s) before the stages", nsync_stub);
        if (last_pause0) ev(id, "last block has pause 0 (a closing edge is added when loading)");
        if (pure_stages) ev(id, "%zu data stage(s) after the ROM-speed stub", pure_stages);
    }

    /* ---- version ---- */
    id->version[0] = 0;
    if (id->year && db && lookup_db(db, fam, id->year, tel, id->version, sizeof id->version)) {}
    else if (slt > 0) snprintf(id->version, sizeof id->version, "type %d", slt);
    else if (slt < 0) snprintf(id->version, sizeof id->version, "type 3 or 4");
    else if (id->year) {
        for (size_t i = 0; i < sizeof builtin / sizeof *builtin; i++)
            if (!strcmp(builtin[i].family, fam) && builtin[i].year == id->year && (builtin[i].tel == tel || builtin[i].tel == 0 || id->year != 1984)) {
                snprintf(id->version, sizeof id->version, "%s", builtin[i].name); break;
            }
        if (!id->version[0]) snprintf(id->version, sizeof id->version, "stub dated %d", id->year);
    }
    if (ftl && ftl_bytes >= 16384 && !uni && !id->version[0]) snprintf(id->version, sizeof id->version, "flag 99 blocks, bits %u/%u", ftlb->zero, ftlb->one);
    if (!id->version[0] && (!strcmp(fam, "Gremlin Turbo") || !strcmp(fam, "Gremlin 2") || !strcmp(fam, "Gremlin Multiload") || !strcmp(fam, "Search Loader")))
    {
        if (!strcmp(fam, "Gremlin Multiload") && year_cooke) snprintf(id->version, sizeof id->version, "D. G. Cooke %d", year_cooke);
        else snprintf(id->version, sizeof id->version, "%s", !strcmp(fam, "Gremlin Turbo") ? "double speed" : !strcmp(fam, "Gremlin 2") ? "no flag byte, short pilot" : "D. G. Cooke");
    }
    if (uni && !id->version[0]) snprintf(id->version, sizeof id->version, "rainbow border");
    if (!id->version[0] && !strcmp(fam, "Dinaload")) snprintf(id->version, sizeof id->version, "%zu blocks of 131 bytes", dina);
    if (!id->version[0] && !strcmp(fam, "Poliload")) snprintf(id->version, sizeof id->version, "%zu blocks of 36-37 bytes", poli);
    if (!id->version[0] && (!strcmp(fam, "Players 1") || !strcmp(fam, "Players 2")))
        snprintf(id->version, sizeof id->version, has_ply1b && !has_ply1 && !has_ply2 ? "LD-BYTES variant, bits %u/%u" : "bits %u/%u",
                 big->zero, big->one);
    if (!id->version[0] && (!strcmp(fam, "Novaload 48") || !strcmp(fam, "LazerLoad 48"))) snprintf(id->version, sizeof id->version, "bits %u/%u", big->zero, big->one);
    if (!id->version[0] && !strcmp(fam, "Hewson Slowload")) snprintf(id->version, sizeof id->version, "FC00 loader, ROM-speed blocks");
    if (!id->version[0] && !strcmp(fam, "Hewson Chip Factory loader")) snprintf(id->version, sizeof id->version, "walking men, ROM-speed blocks");
    if (!id->version[0] && !strcmp(fam, "Busy soft loader")) snprintf(id->version, sizeof id->version, "R-register decrypter, ROM-speed blocks");
    if (!strcmp(fam, "Cyberload")) { if (cyber_ver) snprintf(id->version, sizeof id->version, "version %d.%d", cyber_ver / 10, cyber_ver % 10); }
    else if (has_soft2 && !strcmp(fam, "Softlock")) snprintf(id->version, sizeof id->version, "type 2");
    else if (!id->version[0] && !strcmp(fam, "Softlock")) {
        if (big) snprintf(id->version, sizeof id->version, "type 1, bits %u/%u", big->zero, big->one); else snprintf(id->version, sizeof id->version, "type 1"); }
    if (!strcmp(fam, "Alkatraz") && has_alk2 && !has_alk) snprintf(id->version, sizeof id->version, "version 2 (Alkatraz 2, encrypted stub)");
    else if (!strcmp(fam, "Alkatraz") && strncmp(id->version, "version 1", 9)) {     /* any text stub is version 1 (4x4 Off-Road Racing (Erbe): dated 1988) */
        char v[sizeof id->version]; snprintf(v, sizeof v, "%s", id->version);
        if (id->year) snprintf(id->version, sizeof id->version, "version 1 (Alkatraz, %d stub)", id->year);
        else if (v[0]) snprintf(id->version, sizeof id->version, "version 1 (%.60s)", v);
        else snprintf(id->version, sizeof id->version, "version 1");
    }
    if (!strcmp(fam, "Zydroload")) { if (big) snprintf(id->version, sizeof id->version, "bits %u/%u", big->zero, big->one); }
    if (!strcmp(fam, "Software Projects loader")) { if (big) snprintf(id->version, sizeof id->version, "bits %u/%u", big->zero, big->one); }
    if (!strcmp(fam, "Really-quite-fast loader")) { if (big) snprintf(id->version, sizeof id->version, "bits %u/%u", big->zero, big->one); }
    if (!strcmp(fam, "Mikro-Gen loader")) {
        const char *hl = mg_delay == 0x08 ? "" : "Hyper-Loading, ";
        if (mg_delay == 0x16 && !nturbo) snprintf(id->version, sizeof id->version, "%srecorded at ROM speed", hl);
        else if (big) snprintf(id->version, sizeof id->version, "%sbits %u/%u", hl, big->zero, big->one); }
    if (!strcmp(fam, "Microsphere loader")) { if (big) snprintf(id->version, sizeof id->version, "bits %u/%u", big->zero, big->one); }
    if (!strcmp(fam, "Haxpoc-Lock")) { if (big) snprintf(id->version, sizeof id->version, "bits %u/%u", big->zero, big->one); }
    if (!strcmp(fam, "Flash Load")) { if (big) snprintf(id->version, sizeof id->version, "bits %u/%u", big->zero, big->one); }
    if (!id->version[0] && !strcmp(fam, "Digital Integration loader")) snprintf(id->version, sizeof id->version, "bits %u/%u", big->zero, big->one);
    if (!id->version[0] && !strcmp(fam, "Paul Owens Protection System")) {
        if (pob) snprintf(id->version, sizeof id->version, "bits %u/%u", pob->zero, pob->one);
        else snprintf(id->version, sizeof id->version, "ROM-speed recording");
    }
    if (!id->version[0] && !strcmp(fam, "UnilODE")) {
        if (has_uni) snprintf(id->version, sizeof id->version, "main program");
        else snprintf(id->version, sizeof id->version, "question tape, %d set%s", n_unih, n_unih == 1 ? "" : "s");
    }
    if (!id->version[0] && !strcmp(fam, "Speedlock Associates") && big) snprintf(id->version, sizeof id->version, "bits %u/%u", big->zero, big->one);
    if (!id->version[0] && !strcmp(fam, "The Edge") && big) snprintf(id->version, sizeof id->version, "bits %u/%u", big->zero, big->one);
    if (!id->version[0] && !strcmp(fam, "Micromega")) snprintf(id->version, sizeof id->version, "%d blocks of 3510 bytes", n_mmega);
    if (!id->version[0] && !strcmp(fam, "Jet-Load") && big) snprintf(id->version, sizeof id->version, "bits %u/%u", big->zero, big->one);
    if (!id->version[0] && !strcmp(fam, "Injectaload / Excelerator")) snprintf(id->version, sizeof id->version, "%s", has_excel ? "Excelerator" : "Injectaload");
    if (has_pl && !id->version[0]) snprintf(id->version, sizeof id->version, "%s", pl48 ? "Power-Load 48" : "version not determinable");
    if (late_sl && !id->version[0]) {
        snprintf(id->version, sizeof id->version, "later series, no date in stub%s", big ? "" : "");
        if (big) snprintf(id->version + strlen(id->version), sizeof id->version - strlen(id->version), " (bits %u/%u)", big->zero, big->one);
    }
    if (!id->version[0] && id->confidence >= 1 && strcmp(fam, "Standard ROM loader") && strcmp(fam, "Unknown"))
        snprintf(id->version, sizeof id->version, "version not determinable (no date in stub)");
}

void ident_print(const Ident *id, FILE *fp, int detail)
{
    fprintf(fp, "Loader: %s", id->family);
    if (id->version[0]) fprintf(fp, " - %s", id->version);
    static const char *conf[] = { "unknown", "low confidence", "medium confidence", "high confidence" };
    fprintf(fp, " [%s]\n", conf[id->confidence & 3]);
    if (detail) {
        for (int i = 0; i < id->nev; i++) fprintf(fp, "  - %s\n", id->ev[i]);
        if (id->layout[0]) fprintf(fp, "  layout: %s\n", id->layout);
    }
}
