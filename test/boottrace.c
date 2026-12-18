/* Debug aid: boot the ROM, play a tape exactly like the converter, and dump memory+registers at given times.
   usage: boottrace rom tape out_prefix t1 t2 ... (seconds of emulated time) */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "../machine.h"
static Machine M; static Tape T;
int main(int argc, char **argv) {
    char err[200];
    if (argc < 5) return 2;
    if (machine_init(&M, argv[1], err, sizeof err) || tape_load(&T, argv[2], err, sizeof err)) { puts(err); return 1; }
    machine_boot_and_load(&M, &T);
    for (int k = 4; k < argc; k++) {
        uint64_t until = (uint64_t)(atof(argv[k]) * 3500000);
        while (M.cpu.t < until) machine_step(&M);
        char fn[300]; snprintf(fn, sizeof fn, "%s_%s.bin", argv[3], argv[k]);
        FILE *f = fopen(fn, "wb"); fwrite(M.mem, 1, 65536, f); fclose(f);
        Z80 *z = &M.cpu;
        printf("%s: t=%.2f PC=%04X SP=%04X AF=%02X%02X BC=%02X%02X DE=%02X%02X HL=%02X%02X IX=%04X IY=%04X IM%d iff%d I=%02X R=%02X tidx=%zu/%zu trapped=%llu\n",
               argv[k], z->t / 3.5e6, z->pc, z->sp, z->a, z->f, z->b, z->c, z->d, z->e, z->h, z->l, z->ixh << 8 | z->ixl, z->iyh << 8 | z->iyl,
               z->im, z->iff1, z->i, z->r, M.tidx, T.nseg, (unsigned long long)M.trapped_blocks);
    }
    return 0;
}
