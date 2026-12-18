#include <stdio.h>
#include <string.h>
#include "../machine.h"
static Machine M; static Tape T;
int main(int argc,char**argv){ char e[160];
  if(tape_load(&T,argv[2],e,160)||machine_init(&M,argv[1],e,160)){puts(e);return 2;}
  M.watch_en[0]=1; M.watch_pc[0]=0x0556;          /* LD-BYTES entry: called twice by the test ROM */
  M.watch_en[1]=1; M.watch_pc[1]=0x7777;          /* never executed */
  machine_tape_play(&M,&T);
  /* run in ONE big call, like the boot sequence does: the hit must still be noticed */
  machine_run_frames(&M,100);
  int ok = M.watch_hit[0] && !M.watch_hit[1] && M.watch_mem[0][0x9100]==0;   /* snapshot is from before the data was loaded/marker set */
  printf("watch[0] hit=%d (expect 1)  watch[1] hit=%d (expect 0)  snapshot taken before marker: %d\n",M.watch_hit[0],M.watch_hit[1],M.watch_mem[0][0x9100]==0);
  return !ok; }
