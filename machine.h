#ifndef MACHINE_H
#define MACHINE_H
#include "z80.h"
#include "tape.h"

#define FRAME_T 69888u

typedef struct { uint64_t t; uint16_t pc, src; uint32_t epoch; } Xfer;

typedef struct Machine {
    Z80 cpu;
    uint8_t mem[65536];
    uint8_t rom[16384];         /* the 48K ROM (ROM 1 on a 128K machine) */
    uint8_t rom0[16384];        /* 128K machines: ROM 0 (the 128 editor and start-up menu) */
    uint8_t romw[16384];        /* what code wrote into the ROM area while the 48K ROM (ROM 1) was paged: such writes are lost */
    uint8_t romw_set[16384];    /* 1 where romw holds a write */
    int rom_writable;           /* --tape-rom: writes to the 48K ROM (ROM 1) stick, as if it were the copy the loader loads over it */
    int rom128;                 /* 1 = emulate a 128K/+2 machine with two ROMs (port 7FFD bit 4 selects) */
    int rom_sel;                /* ROM currently paged at 0000 */
    int plus3;                  /* 1 = a +2A/+3: four ROMs (0 editor, 1 syntax, 2 +3DOS, 3 48 BASIC), bit 2 of port 1FFD is the high bit */
    int joy_ff;                 /* the Kempston (1F) and Fuller (7F) ports read FF, as on a +3 with nothing attached (run check only) */
    uint8_t p3rom[2][16384];    /* +3 ROMs 1 and 2 (rom0 is ROM 0, rom is ROM 3) */
    uint8_t p3_reg;             /* last value written to 1FFD */
    uint8_t fdc_cmd[9], fdc_res[7]; int fdc_nc, fdc_need, fdc_nr, fdc_ri, fdc_int; uint8_t fdc_st0;   /* +3 disk controller, no drive ready */
    uint8_t keys[8];            /* keyboard rows, bit set = key up */
    uint8_t border;
    unsigned long bord_ram[8];     /* OUTs to the border from code in RAM while the tape runs, per colour */

    /* tape playback */
    Tape *tape;
    int tape_on;
    size_t tidx;                /* current segment */
    uint64_t tt0;               /* CPU time at which segment tidx began */
    int hold;                   /* tape deck is stopped at a stop marker, waiting for Play */
    uint64_t hold_t;            /* CPU time the deck stopped */
    size_t hold_done;           /* index of the stop marker most recently released, plus 1 */
    unsigned nholds;            /* how many times the deck has stopped */
    int contention;             /* model 48K memory/port contention */
    int trap_enabled;           /* fast-load standard blocks through ROM LD-BYTES */
    int ear_last;
    int ear_invert;       /* --invert-ear: the EAR bit reads the other way up (Basil the Great Mouse Detective) */
    uint32_t epoch;             /* bumped whenever the CPU sees a tape edge or a trapped block */
    uint64_t t_lastedge;

    /* frame timing */
    uint64_t frame_start;
    int int_pending;
    uint64_t frames;

    /* instrumentation */
    int track;                  /* enable page/transfer tracking */
    uint8_t page_hit[256];      /* pages executed since last clear (RAM only) */
    uint64_t page_last[256];    /* frame number a page was last executed in */
    uint8_t page_ever[256];
    uint32_t xfer_epoch[256];
    Xfer *xfers; size_t nx, cx;
    uint64_t trapped_blocks;
    uint8_t first_ram_seen;     /* set when execution first reaches RAM after LOAD */
    uint16_t sv_prog, sv_vars, sv_eline, sv_stkend, sv_ramtop;
    uint8_t first_ram_mem[65536];
    uint16_t first_ram_pc;
    uint64_t heavy_t;           /* time of last heavy tape activity (>=8 edges in a frame, or a trapped block) */
    uint64_t edge_frame;        /* frame number edges_in_frame refers to */
    unsigned edges_in_frame;
    uint64_t page_wt[256];      /* time of last CPU write to each page */
    uint8_t page_wfrom[256];    /* page of the code that did that write */
    /* address watchpoints: first time pc lands on watch_pc[i], note it and snapshot memory */
    int watch_en[2]; uint16_t watch_pc[2]; int watch_hit[2]; uint8_t watch_mem[2][65536];
    uint8_t watch_sig[2][16]; int watch_siglen[2];   /* if set: a hit counts only when these bytes are at watch_pc */
    uint8_t boot_mem[65536];   /* RAM image after ROM start-up, before LOAD "" is typed */

    /* 128K RAM paging (port 7FFD).  mem[C000..FFFF] always shows the bank selected in pg_cur, and the other banks
       wait in banks[].  Banks 5 and 2 are the fixed RAM at 4000 and 8000: they live in mem and are never stored in
       banks[] (while one of them is paged at C000, writes to either window are mirrored). */
    uint8_t banks[8][16384];
    uint8_t pg_cur;             /* bank paged at C000 */
    uint8_t pg_reg;             /* last value written to 7FFD (bit 4: ROM 1, bit 3: shadow screen, bit 5: lock) */
    uint8_t pg_lock, pg_mir;
    unsigned pg_writes;         /* number of writes to 7FFD */
    unsigned pg_seen;           /* bit mask of the banks that were ever selected */
    uint8_t watch_banks[2][8][16384]; uint8_t watch_cur[2], watch_reg[2]; uint16_t watch_sp[2]; uint16_t rst8_ret, rst8_sp; unsigned rst8_n; uint8_t errdbg_prev, errdbg_stk[12]; uint16_t ring[64], ringcp[64]; unsigned ringi; uint16_t errdbg_stkend, errdbg_pc, errdbg_sp;   /* paging state at each watchpoint */
} Machine;

/* Pointer to the 16K contents of bank b, given a memory image, the other banks and the bank paged at C000. */
#define BANK_PTR(mem, banks, cur, b) ((b) == 5 ? (mem) + 0x4000 : (b) == 2 ? (mem) + 0x8000 : (b) == (cur) ? (mem) + 0xC000 : (banks)[b])

extern unsigned machine_trap_delay;
int  machine_init(Machine *m, const char *rom_path, char *err, size_t errsz);
int machine_use_rom0(Machine *m, const char *path, char *err, size_t errsz);
void machine_repage_rom(Machine *m);   /* page in the ROM that 7FFD (and 1FFD) select, after they were set directly */
int machine_use_plus3(Machine *m, const char *prefix, char *err, size_t errsz);   /* PREFIX0.rom..PREFIX3.rom, or one 64K file */
/* the ROM paged at 0000 is the one with 48 BASIC and the tape routines (always on a 48K) */
#define BASIC_ROM_PAGED(m) (!(m)->rom128 || (m)->rom_sel == ((m)->plus3 ? 3 : 1))
void machine_free(Machine *m);
int  machine_step(Machine *m);                   /* one instruction (+ interrupt/trap handling) */
void machine_run_frames(Machine *m, unsigned n);
void machine_tape_play(Machine *m, Tape *t);
int  machine_tape_done(Machine *m);
void machine_tape_release(Machine *m);          /* press Play after a stop marker */
void machine_press_key(Machine *m, char key);   /* hold one key (0-9, A-Z, ' ' = space, '\n' = enter); 0 releases all */
/* boot the ROM, type LOAD "" and start the tape; returns 0 on success */
int  machine_boot_and_load(Machine *m, Tape *t);

#endif
