CC ?= gcc
CFLAGS ?= -O2 -Wall -Wextra
SRC = deprotect.c z80.c tape.c machine.c tapwrite.c ident.c

zxdeprotect: $(SRC) z80.h z80_alu.inc z80_cb.inc tape.h machine.h tapwrite.h ident.h
	$(CC) $(CFLAGS) $(SRC) -o $@

test: zxdeprotect
	$(CC) -O1 test/z80test.c z80.c -o test/z80test && ./test/z80test

clean:
	rm -f zxdeprotect test/z80test *.o
