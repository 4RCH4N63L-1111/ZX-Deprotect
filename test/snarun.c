/* Debug aid: resume a .sna snapshot with a TZX/TAP playing from block N and log what the start-of-game
   detector would see.  usage: snarun rom snap tape startblock [seconds] */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "../machine.h"
static Machine M; static Tape T;
int main(int argc, char **argv) {
    char err[200];
    if (argc < 5) return 2;
    if (machine_init(&M, argv[1], err, sizeof err)) { puts(err); return 1; }
    if (tape_load(&T, argv[3], err, sizeof err)) { puts(err); return 1; }
    FILE *f = fopen(argv[2], "rb"); uint8_t h[27]; if (!f || fread(h, 1, 27, f) != 27) return 1;
    if (fread(M.mem + 0x4000, 1, 49152, f) != 49152) return 1; fclose(f);
    Z80 *z = &M.cpu;
    z->i = h[0]; z->l2 = h[1]; z->h2 = h[2]; z->e2 = h[3]; z->d2 = h[4]; z->c2 = h[5]; z->b2 = h[6]; z->f2 = h[7]; z->a2 = h[8];
    z->l = h[9]; z->h = h[10]; z->e = h[11]; z->d = h[12]; z->c = h[13]; z->b = h[14]; z->iyl = h[15]; z->iyh = h[16];
    z->ixl = h[17]; z->ixh = h[18]; z->iff1 = z->iff2 = (h[19] >> 2) & 1; z->r = h[20]; z->f = h[21]; z->a = h[22];
    unsigned sp = h[23] | h[24] << 8; z->im = h[25];
    z->pc = M.mem[sp] | M.mem[sp + 1] << 8; z->sp = (uint16_t)(sp + 2);
    size_t sb = (size_t)atoi(argv[4]); double secs = argc > 5 ? atof(argv[5]) : 300;
    M.tape = &T; M.tape_on = 1; M.tidx = T.blk[sb].first; M.tt0 = z->t; M.track = 1; M.first_ram_seen = 1;
    printf("start PC=%04X SP=%04X IM%d iff=%d, tape block %zu of %zu, %.0f segs\n", z->pc, z->sp, z->im, z->iff1, sb, T.nblk, (double)T.nseg);
    uint64_t lim = z->t + (uint64_t)(secs * 3500000), nextlog = 0; uint8_t seen[256] = {0}; int ended = 0;
    uint64_t lastheavy = 0;
    while (z->t < lim) {
        unsigned pg = z->pc >> 8;
        if (z->pc >= 0x4000 && !seen[pg]) { seen[pg] = 1;
            printf("%7.2fs first exec of page %02X at PC=%04X (last written by page %02X at %.2fs, heavy_t=%.2fs) tidx %zu/%zu\n",
                   z->t / 3.5e6, pg, z->pc, M.page_wfrom[pg], M.page_wt[pg] / 3.5e6, M.heavy_t / 3.5e6, M.tidx, T.nseg); }
        machine_step(&M);
        if (M.heavy_t != lastheavy && z->t > nextlog) { nextlog = z->t + 3500000 * 20; lastheavy = M.heavy_t;
            printf("%7.2fs tape reading, tidx %zu/%zu PC=%04X\n", z->t / 3.5e6, M.tidx, T.nseg, z->pc); }
        if (!ended && machine_tape_done(&M)) { ended = 1; printf("%7.2fs TAPE END, PC=%04X SP=%04X\n", z->t / 3.5e6, z->pc, z->sp); }
        if (ended && z->t > lim - 1) break;
        if (ended && z->t / 3500000 > 0 && M.cpu.t > nextlog + 3500000 * 10) { nextlog = z->t; printf("%7.2fs PC=%04X\n", z->t / 3.5e6, z->pc); if (secs > 1000) break; }
    }
    printf("final PC=%04X SP=%04X IM%d iff=%d t=%.1fs\n", z->pc, z->sp, z->im, z->iff1, z->t / 3.5e6);
    return 0;
}
