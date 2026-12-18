#ifndef IDENT_H
#define IDENT_H
#include <stdio.h>
#include "tape.h"

typedef struct {
    char family[48];        /* "Speedlock", "Alkatraz", "Bleepload", "Custom turbo loader", "Standard ROM loader" */
    char version[96];       /* version / generation, or "" when it cannot be told */
    int  confidence;        /* 0 unknown, 1 structure only, 2 structure + typical layout, 3 the loader's own text found */
    char ev[12][140];       /* evidence lines */
    int  nev;
    char layout[240];       /* one-line description of the stage layout */
    int  year;              /* copyright year found in the loader stub, or 0 */
} Ident;

/* Analyse the tape structure and the ROM-speed stub blocks.  db (optional) is a text file of lines
   "family|year|tel 0 or 1 or star|version name" that names versions; see README. */
void ident_tape(const Tape *t, Ident *id, const char *db);
void ident_print(const Ident *id, FILE *fp, int detail);
#endif
