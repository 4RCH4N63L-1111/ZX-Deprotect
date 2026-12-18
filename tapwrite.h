#ifndef TAPWRITE_H
#define TAPWRITE_H
#include <stdint.h>
#include <stdio.h>

/* Append one TAP block (flag + payload + XOR checksum) to fp. */
void tap_block(FILE *fp, uint8_t flag, const uint8_t *data, size_t n);

/* Header block (flag 0x00) for type 0 Program, 3 Code. name is padded/truncated to 10 chars. */
void tap_header(FILE *fp, uint8_t type, const char *name, uint16_t length, uint16_t p1, uint16_t p2);

/* BASIC program builder (tokenised lines appended to a growable buffer). */
typedef struct { uint8_t *buf; size_t len, cap; } Basic;
void basic_free(Basic *b);
/* Starts a line; returns offset where the line's 2-byte length lives, to be closed by basic_end_line. */
size_t basic_begin_line(Basic *b, uint16_t lineno);
void   basic_end_line(Basic *b, size_t mark);
void   basic_raw(Basic *b, const void *p, size_t n);
void   basic_byte(Basic *b, uint8_t v);
void   basic_str(Basic *b, const char *s);            /* literal text, tokens passed as bytes */
void   basic_num(Basic *b, unsigned v);               /* number with hidden 5-byte form */

#define TK_REM      0xEA
#define TK_LOAD     0xEF
#define TK_CODE     0xAF
#define TK_SCREEN   0xAA
#define TK_CLEAR    0xFD
#define TK_RANDOM   0xF9
#define TK_USR      0xC0
#define TK_BORDER   0xE7
#define TK_PAPER    0xDA
#define TK_INK      0xD9
#define TK_CLS      0xFB
#define TK_PRINT    0xF5
#define TK_PAUSE    0xF2
#define TK_POKE     0xF4
#define TK_IF       0xFA
#define TK_THEN     0xCB
#define TK_OUT      0xDF
#define TK_FOR      0xEB
#define TK_TO       0xCC
#define TK_NEXT     0xF3
#define TK_LET      0xF1
#define TK_VAL      0xB0

#endif
