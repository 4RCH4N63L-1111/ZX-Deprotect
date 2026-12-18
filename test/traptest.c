#include <stdio.h>
#include "../machine.h"
static Machine M; static Tape T;
int main(int argc,char**argv){ char e[160];
  if(tape_load(&T,argv[2],e,160)||machine_init(&M,argv[1],e,160)){puts(e);return 2;}
  machine_tape_play(&M,&T); machine_run_frames(&M,100);   /* ~2 s: plenty for the delay + two traps */
  printf("result marker=%02X (42=ok, 99=trap miss)  trapped blocks=%llu  data[8000]=%02X %02X\n",M.mem[0x9100],(unsigned long long)M.trapped_blocks,M.mem[0x8000],M.mem[0x8001]);
  return M.mem[0x9100]!=0x42; }
