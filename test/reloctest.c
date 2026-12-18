#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "../z80.h"
static uint8_t mem[65536];
static uint8_t rd(void*c,uint16_t a){(void)c;return mem[a];}
static void wr(void*c,uint16_t a,uint8_t v){(void)c;mem[a]=v;}
static uint8_t in(void*c,uint16_t p){(void)c;(void)p;return 0xff;}
static void out(void*c,uint16_t p,uint8_t v){(void)c;(void)p;(void)v;}
int main(int argc,char**argv){
  /* usage: reloctest out.tap reloc_addr entry dumpfile */
  FILE*f=fopen(argv[1],"rb"); uint8_t t[200000]; size_t n=fread(t,1,sizeof t,f); fclose(f);
  unsigned reloc=strtoul(argv[2],0,16), entry=strtoul(argv[3],0,16);
  size_t p=0; int blk=0; unsigned start=0;
  while(p+2<=n){ size_t len=t[p]|(t[p+1]<<8); const uint8_t*b=t+p+2; p+=2+len;
    if(blk==2*0+0 && b[0]==0 && b[1]==3){ start=b[14]|(b[15]<<8); }   /* last code header wins */
    else if(b[0]==0 && b[1]==3){ start=b[14]|(b[15]<<8); }
    else if(b[0]==0xff && start && blk>1){ memcpy(mem+start,b+1,len-2); }
    blk++; }
  Z80 z; memset(&z,0,sizeof z); z.rd=rd;z.wr=wr;z.in=in;z.out=out; z80_reset(&z); z.pc=reloc; z.sp=0x5DFE; z.iff1=1; z.im=1;
  long steps=0; while(z.pc!=entry && steps<2000000){ z80_step(&z); steps++; }
  printf("reached %04X after %ld steps; IM=%d I=%02X SP=%04X iff1=%d\n",z.pc,steps,z.im,z.i,z.sp,z.iff1);
  printf("regs: AF=%02X%02X BC=%02X%02X DE=%02X%02X HL=%02X%02X | AF'=%02X%02X BC'=%02X%02X DE'=%02X%02X HL'=%02X%02X | IX=%02X%02X IY=%02X%02X R=%02X\n",
    z.a,z.f,z.b,z.c,z.d,z.e,z.h,z.l,z.a2,z.f2,z.b2,z.c2,z.d2,z.e2,z.h2,z.l2,z.ixh,z.ixl,z.iyh,z.iyl,z.r);
  f=fopen(argv[4],"wb"); fwrite(mem,1,65536,f); fclose(f); return z.pc!=entry; }
