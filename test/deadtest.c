/* Runs the generated "dead stack" loader on the bare Z80 core.
   usage: deadtest out.tap out.sna stub_entry_hex entry_hex d0_hex dend_hex */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "../z80.h"
static uint8_t mem[65536];
static uint8_t rd(void*c,uint16_t a){(void)c;return mem[a];}
static void wr(void*c,uint16_t a,uint8_t v){(void)c;if(a>=0x4000)mem[a]=v;}
static uint8_t in(void*c,uint16_t p){(void)c;(void)p;return 0xff;}
static void out(void*c,uint16_t p,uint8_t v){(void)c;(void)p;(void)v;}
int main(int argc,char**argv){
  if(argc<7) return 2;
  static uint8_t t[200000]; FILE*f=fopen(argv[1],"rb"); size_t n=fread(t,1,sizeof t,f); fclose(f);
  static uint8_t sna[49179]; f=fopen(argv[2],"rb"); if(fread(sna,1,sizeof sna,f)!=sizeof sna) return 2; fclose(f);
  unsigned stub=strtoul(argv[3],0,16), entry=strtoul(argv[4],0,16), d0=strtoul(argv[5],0,16), dend=strtoul(argv[6],0,16);
  const uint8_t *q[4]; size_t ql[4]; int nq=0, hdr_sys=0; size_t p=0; int nblk=0; unsigned start=0; int pend_hdr=0;
  while(p+2<=n){ size_t len=t[p]|(t[p+1]<<8); const uint8_t*b=t+p+2; p+=2+len; nblk++;
    if(b[0]==0 && len==19){ pend_hdr=1; start=b[1]==3?(b[14]|(b[15]<<8)):0xFFFFFFFF;
      if(start==0x5C00 && !memcmp(b+2,"sysvars",7)){ q[nq]=b; ql[nq++]=len; hdr_sys=1; } continue; }
    if(pend_hdr){ pend_hdr=0; if(hdr_sys){ q[nq]=b; ql[nq++]=len; hdr_sys=0; } else if(start!=0xFFFFFFFF) memcpy(mem+start,b+1,len-2); } }
  if(nq!=2){ printf("expected a headered sysvars block (header+data) at the end of the tape\n"); return 1; }
  int qi=0;
  Z80 z; memset(&z,0,sizeof z); z.rd=rd;z.wr=wr;z.in=in;z.out=out; z80_reset(&z);
  z.pc=stub; z.sp=0x5DF0; z.iff1=z.iff2=1; z.im=1; z.i=0x3f;
  long steps=0; int loads=0;
  while(z.pc!=entry && steps<2000000){
    if(z.pc==0x0556){                               /* ROM LD-BYTES fast load */
      unsigned ix=z.ixh<<8|z.ixl, de=z.d<<8|z.e;
      if(qi>=nq){ printf("unexpected extra LD-BYTES call\n"); return 1; }
      const uint8_t*tailp=q[qi]; size_t taill=ql[qi++];
      if(z.a!=tailp[0]||de+2!=taill){ printf("LD-BYTES called with A=%02X DE=%04X, block has flag %02X len %zu\n",z.a,de,tailp[0],taill-2); return 1; }
      for(unsigned i=0;i<de;i++) wr(0,(uint16_t)(ix+i),tailp[1+i]);
      z.ixh=((ix+de)>>8)&0xff; z.ixl=(ix+de)&0xff; z.d=z.e=0; z.f|=1; z.iff1=z.iff2=1;   /* ROM leaves EI */
      z.pc=mem[z.sp]|(mem[z.sp+1]<<8); z.sp+=2; loads++; steps++; continue; }
    z80_step(&z); steps++; }
  printf("reached %04X after %ld steps, %d LD-BYTES call(s)\n",z.pc,steps,loads);
  int bad=0;
  unsigned sp0=sna[23]|(sna[24]<<8);
  for(unsigned a=0x4000;a<0x10000;a++){
    if(a>=d0&&a<=dend) continue; if(a==sp0||a==sp0+1u) continue;     /* PC pushed by the SNA format */
    if(mem[a]!=sna[27+a-0x4000]){ if(bad<5) printf("  mem[%04X]=%02X expected %02X\n",a,mem[a],sna[27+a-0x4000]); bad++; } }
  struct{const char*nm;unsigned got,exp;} r[]={
    {"A",z.a,sna[22]},{"F",z.f,sna[21]},{"B",z.b,sna[14]},{"C",z.c,sna[13]},{"D",z.d,sna[12]},{"E",z.e,sna[11]},
    {"H",z.h,sna[10]},{"L",z.l,sna[9]},{"A'",z.a2,sna[8]},{"F'",z.f2,sna[7]},{"B'",z.b2,sna[6]},{"C'",z.c2,sna[5]},
    {"D'",z.d2,sna[4]},{"E'",z.e2,sna[3]},{"H'",z.h2,sna[2]},{"L'",z.l2,sna[1]},{"IXH",z.ixh,sna[18]},{"IXL",z.ixl,sna[17]},
    {"IYH",z.iyh,sna[16]},{"IYL",z.iyl,sna[15]},{"I",z.i,sna[0]},{"IM",z.im,sna[25]},{"SP",z.sp,sp0+2u},{"IFF",z.iff1?4:0,sna[19]&4}};
  for(size_t i=0;i<sizeof r/sizeof *r;i++) if(r[i].got!=r[i].exp){ printf("  reg %s=%02X expected %02X\n",r[i].nm,r[i].got,r[i].exp); bad++; }
  printf(bad?"FAIL: %d difference(s)\n":"PASS: memory (outside the loader's own %u bytes) and all registers match the capture\n",bad?bad:dend-d0+1);
  return bad!=0; }
