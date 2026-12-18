#include "tapwrite.h"
#include <stdlib.h>
#include <string.h>

void tap_block(FILE *fp, uint8_t flag, const uint8_t *data, size_t n)
{
    size_t len = n + 2;
    uint8_t cs = flag;
    fputc(len & 0xff, fp); fputc(len >> 8, fp);
    fputc(flag, fp);
    for (size_t i = 0; i < n; i++) { fputc(data[i], fp); cs ^= data[i]; }
    fputc(cs, fp);
}

void tap_header(FILE *fp, uint8_t type, const char *name, uint16_t length, uint16_t p1, uint16_t p2)
{
    uint8_t h[17];
    h[0] = type;
    memset(h + 1, ' ', 10);
    for (int i = 0; i < 10 && name[i]; i++) h[1 + i] = (uint8_t)name[i];
    h[11] = length & 0xff; h[12] = length >> 8;
    h[13] = p1 & 0xff;     h[14] = p1 >> 8;
    h[15] = p2 & 0xff;     h[16] = p2 >> 8;
    tap_block(fp, 0x00, h, sizeof h);
}

void basic_free(Basic *b) { free(b->buf); memset(b, 0, sizeof *b); }

static void ensure(Basic *b, size_t extra)
{
    if (b->len + extra <= b->cap) return;
    b->cap = (b->len + extra) * 2 + 64;
    b->buf = realloc(b->buf, b->cap);
    if (!b->buf) { fputs("out of memory\n", stderr); exit(1); }
}
void basic_raw(Basic *b, const void *p, size_t n)
{
    ensure(b, n); memcpy(b->buf + b->len, p, n); b->len += n;
}
void basic_byte(Basic *b, uint8_t v) { basic_raw(b, &v, 1); }
void basic_str(Basic *b, const char *s) { basic_raw(b, s, strlen(s)); }

size_t basic_begin_line(Basic *b, uint16_t lineno)
{
    basic_byte(b, lineno >> 8); basic_byte(b, lineno & 0xff);   /* line numbers are big-endian */
    size_t mark = b->len;
    basic_byte(b, 0); basic_byte(b, 0);                         /* length, patched later */
    return mark;
}
void basic_end_line(Basic *b, size_t mark)
{
    basic_byte(b, 0x0d);
    size_t n = b->len - mark - 2;
    b->buf[mark] = n & 0xff; b->buf[mark + 1] = (uint8_t)(n >> 8);
}
void basic_num(Basic *b, unsigned v)
{
    char s[12];
    snprintf(s, sizeof s, "%u", v);
    basic_str(b, s);
    uint8_t f[6] = { 0x0e, 0, 0, (uint8_t)(v & 0xff), (uint8_t)(v >> 8), 0 };
    basic_raw(b, f, 6);                                         /* small integer form */
}
