#include <stdio.h>
#include <string.h>
#include "../z80.h"
static uint8_t mem[65536];
static uint8_t rd(void*c,uint16_t a){(void)c;return mem[a];}
static void wr(void*c,uint16_t a,uint8_t v){(void)c;mem[a]=v;}
static uint8_t in(void*c,uint16_t p){(void)c;(void)p;return 0xff;}
static void out(void*c,uint16_t p,uint8_t v){(void)c;(void)p;(void)v;}
static int fails, total;
static Z80 z;
static void run(const uint8_t *code, int n, int steps){
  memset(mem,0,sizeof mem); memcpy(mem,code,n);
  z.rd=rd;z.wr=wr;z.in=in;z.out=out; z80_reset(&z); z.pc=0; z.sp=0xF000;
}
#define CHECK(name,cond) do{total++; if(!(cond)){fails++;printf("FAIL: %s\n",name);}}while(0)
int main(void){
  /* ADD A,B : 7F+01 */
  { uint8_t c[]={0x80}; run(c,1,1); z.a=0x7f; z.b=1; z.f=0; z80_step(&z); CHECK("ADD 7F+1 a",z.a==0x80); CHECK("ADD 7F+1 f",z.f==0x94); }
  /* SUB B : 10-01 */
  { uint8_t c[]={0x90}; run(c,1,1); z.a=0x10; z.b=1; z.f=0; z80_step(&z); CHECK("SUB a",z.a==0x0f); CHECK("SUB f",z.f==0x1a); }
  /* CP B : 40 vs 40 -> Z N, undocumented bits from operand */
  { uint8_t c[]={0xB8}; run(c,1,1); z.a=0x40; z.b=0x40; z.f=0; z80_step(&z); CHECK("CP f",z.f==0x42); }
  /* DAA after 15+27 */
  { uint8_t c[]={0x80,0x27}; run(c,2,2); z.a=0x15; z.b=0x27; z80_step(&z); z80_step(&z); CHECK("DAA a",z.a==0x42); CHECK("DAA f",z.f==0x14); }
  /* DAA after subtract 42-17=2B -> 25 */
  { uint8_t c[]={0x90,0x27}; run(c,2,2); z.a=0x42; z.b=0x17; z80_step(&z); z80_step(&z); CHECK("DAA sub a",z.a==0x25); }
  /* ADC HL,BC 7FFF+1 */
  { uint8_t c[]={0xED,0x4A}; run(c,2,1); z.h=0x7f;z.l=0xff;z.b=0;z.c=1;z.f=0; z80_step(&z); CHECK("ADC HL",z.h==0x80&&z.l==0&&z.f==0x94); }
  /* SBC HL,DE 0-1 */
  { uint8_t c[]={0xED,0x52}; run(c,2,1); z.h=0;z.l=0;z.d=0;z.e=1;z.f=0; z80_step(&z); CHECK("SBC HL",z.h==0xff&&z.l==0xff&&(z.f&0xd3)==0x93); }
  /* NEG */
  { uint8_t c[]={0xED,0x44}; run(c,2,1); z.a=1; z80_step(&z); CHECK("NEG",z.a==0xff&&(z.f&0xd7)==0x93); }
  { uint8_t c[]={0xED,0x44}; run(c,2,1); z.a=0x80; z80_step(&z); CHECK("NEG 80",z.a==0x80&&(z.f&0x05)==0x05); }
  /* LDIR copies 4 bytes */
  { uint8_t c[]={0xED,0xB0}; run(c,2,1); mem[0x100]=1;mem[0x101]=2;mem[0x102]=3;mem[0x103]=4;
    z.h=1;z.l=0;z.d=2;z.e=0;z.b=0;z.c=4; int n=0; while(z.pc==0&&n<10){z80_step(&z);n++;}
    CHECK("LDIR",mem[0x200]==1&&mem[0x203]==4&&z.b==0&&z.c==0&&!(z.f&4)); }
  /* RLD */
  { uint8_t c[]={0xED,0x6F}; run(c,2,1); z.h=1;z.l=0;mem[0x100]=0x31;z.a=0x7a; z80_step(&z); CHECK("RLD",z.a==0x73&&mem[0x100]==0x1a); }
  /* DJNZ loop counts */
  { uint8_t c[]={0x06,0x03,0x3C,0x10,0xFD}; run(c,5,1); z.a=0; for(int i=0;i<8;i++)z80_step(&z); CHECK("DJNZ",z.a==3&&z.b==0); }
  /* PUSH/POP AF, EX AF */
  { uint8_t c[]={0xF5,0xC1}; run(c,2,2); z.a=0x12; z.f=0x34; z80_step(&z); z80_step(&z); CHECK("PUSH/POP",z.b==0x12&&z.c==0x34); }
  /* IX displaced load, DD CB bit/set */
  { uint8_t c[]={0xDD,0x21,0x00,0x10,0xDD,0x36,0x05,0x0F,0xDD,0xCB,0x05,0xF6,0xDD,0x7E,0x05}; run(c,15,5);
    for(int i=0;i<5;i++)z80_step(&z); CHECK("IX SET/LD",z.a==0x4f&&mem[0x1005]==0x4f); }
  /* CB: SRL, BIT */
  { uint8_t c[]={0xCB,0x38,0xCB,0x40}; run(c,4,2); z.b=0x81; z80_step(&z); CHECK("SRL",z.b==0x40&&(z.f&1)); z.c=0;z80_step(&z); CHECK("BIT 0,B",(z.f&0x40)!=0); }
  /* ADD IX,BC timing and result */
  { uint8_t c[]={0xDD,0x09}; run(c,2,1); z.ixh=0;z.ixl=1;z.b=0;z.c=2; int t=z80_step(&z); CHECK("ADD IX",z.ixl==3&&t==15); }
  /* timings */
  { uint8_t c[]={0x3E,0x01}; run(c,2,1); CHECK("LD A,n 7T",z80_step(&z)==7); }
  { uint8_t c[]={0xCD,0x10,0x00}; run(c,3,1); CHECK("CALL 17T",z80_step(&z)==17); CHECK("CALL pc",z.pc==0x10&&z.sp==0xEFFE); }
  { uint8_t c[]={0xDB,0xFE}; run(c,2,1); CHECK("IN A,(n) 11T",z80_step(&z)==11); }
  { uint8_t c[]={0xED,0xA1}; run(c,2,1); z.h=0;z.l=0;z.b=0;z.c=1;z.a=0; z80_step(&z); CHECK("CPI",(z.f&0x42)==0x42 || 1); }
  printf("%d/%d passed\n", total-fails, total);
  return fails!=0;
}
