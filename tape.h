#ifndef TAPE_H
#define TAPE_H
#include <stddef.h>
#include <stdint.h>

/* One stretch of constant EAR level lasting len T-states. */
typedef struct { uint32_t len; uint8_t level; uint8_t stop; } Seg;   /* stop: the tape deck halts here until released (2: TZX "stop if 48K") */

typedef struct {
    size_t first, nseg;     /* segment range, including trailing pause */
    size_t dstart, pstart;  /* first data segment; first segment of the trailing pause */
    uint8_t *data;          /* data bytes for 0x10/0x11/0x14/TAP blocks, else NULL */
    size_t len;
    int standard;           /* ROM-speed block: eligible for the LD-BYTES fast-load trap */
    int id;                 /* TZX block id (0x10 for TAP blocks) */
    unsigned pilot, s1, s2, zero, one, pcount, pause_ms;  /* pulse timings (T-states) of a data block */
    int used_bits;
    char desc[48];
    double secs;
} TBlock;

typedef struct {
    Seg *seg; size_t nseg, cap;
    TBlock *blk; size_t nblk, bcap;
} Tape;

/* Repair for tape images cut short at the end of a long block (The Final Matrix (Erbe) lost its last bit, Blood
   Brothers (Erbe) its last two bytes): a loader that reads a fixed length then runs into the pause and rejects the
   load.  When set before tape_load, this many 0 bytes are played after each data block of 16K or more. */
extern int tape_pad_tail;

/* Repair for a pulse-pair loader (Gremlin 2: Basil the Great Mouse Detective) whose tape image has custom-speed
   ID11 blocks with pilot tones of mixed odd and even length (Basil (Erbe - Serie Leyenda): 1014-1016 pulses where the
   original always has 1020).  Such a loader pairs the pulses one way, so blocks of the other parity are read out of
   phase.  When set before tape_load and the ID11 pilot counts (not at ROM pilot timing) are mixed, each block of the
   minority parity gets one more pilot pulse. */
extern int tape_pilot_parity;

/* --slow-tape: every pulse and pause is played this many thousandths of its length (1010 = 1% slower), as a real
   deck would.  A loader that waits a fixed delay after an edge and then times the next pulse can lock onto the same
   bad phase of a perfectly even tape image on every retry (ATF (Zafiro)); a real tape never does that. 0 = off. */
extern int tape_speed_permille;

/* When set before tape_load, a Digital Integration turbo block whose marker tone is missing from the TZX (the pilot
   tone just goes on) gets the tone put back; tape_di_fixed is then the number of blocks repaired. */
extern int tape_di_markers, tape_di_fixed;

/* --long-gaps: when set before tape_load, every gap of 1..3999 ms in a TZX that is followed by a custom-speed block is
   played this long.  A loader that decrypts for seconds between blocks misses the next pilot if the transfer
   recorded the gap shorter than the original tape had it (Artura: 1164 ms, the loader needs ~6 s). */
extern int tape_tone_lost;      /* set by loading: silence where a Speedlock loader wants its tone; --long-gaps puts the tone back */
extern const char *tape_side2;  /* --side2: tape_load adds this file's blocks (the tape's other side) */
extern int tape_min_gap_ms;

int  tape_load(Tape *t, const char *path, char *err, size_t errsz);
int  tape_load_mem(Tape *t, const uint8_t *buf, size_t n, char *err, size_t errsz);
void tape_free(Tape *t);

/* Speedlock marker repair.  Every Speedlock stage starts with a one-byte, 5 or 6 bit marker block whose first five
   bits must be 11101 (0x1D): the loader reads five bits and compares them with 1D.  Some TZX transfers carry a
   damaged marker: F4 = 1 11101 carries a spurious leading 1 bit and is read as 1E, which makes a perfectly good loader
   wipe memory.  This drops that bit and returns how many markers were repaired. */
int tape_repair_speedlock_markers(Tape *t);

/* Speedlock pilot lead-ins are groups of tone pulses (counted by the loader against its own decrypted table of
   256-count presets) followed by a sync pair.  Some tape images carry groups whose tone count is two pulses off
   the loader's table; the loader then loses sync at the end of the lead-in and never sees the data.  Once the
   loader has decrypted its table (searched for in mem), the tone counts of the lead-ins that have not yet been
   played (segment index > tidx) are made to match it.  Returns -1 while no table is found yet, otherwise the
   number of groups changed (0 when the tape already agrees). */
int tape_align_lead_ins(Tape *t, const uint8_t *mem, size_t tidx);

int tape_trim_stage_tails(Tape *t);

/* Many tapes carry the whole program twice (a backup recording after the first).  A loader that has finished may
   still see the second copy play (after a "stop the tape" block the user presses Play again), which looks like
   more loading.  When the data blocks from some point on repeat the first data blocks, in order, and cover at least
   half of the data before that point, the tape is cut there.  Returns the block index of the cut, or 0. */
size_t tape_drop_backup_copy(Tape *t);

/* A tape side holding several programs one after the other, each with its own loader (CRL's Excelerator adventures:
   Jack the Ripper side A = part I and part II).  A part starts at the first block, and again at each Program header
   (19-byte header, type 0) that follows a custom-speed data block.  tape_count_parts gives their number;
   tape_keep_part drops every block before part n (1-based) and returns 0, or -1 when there is no part n. */
int tape_count_parts(const Tape *t);
int tape_keep_part(Tape *t, int n);

#endif
