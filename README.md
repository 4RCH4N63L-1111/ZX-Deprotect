# ZX-Deprotect

ZX-Deprotect is a terminal program that turns protected ZX Spectrum tapes into plain, unprotected TAP files.

Many Spectrum games were sold on tapes with copy-protected loaders (Speedlock, Alkatraz, Bleepload and many more):
turbo-speed blocks, encrypted loaders, odd pulse timings.  Such tapes can only be loaded from tape (or a tape image),
so the games cannot simply be copied to a +3 disk, a DivMMC card or any other modern storage.

ZX-Deprotect loads the tape in a built-in Spectrum emulator, lets the game's own loader load and decrypt it exactly as on
a real machine, finds the moment the game starts, and writes a new TAP with an ordinary BASIC loader (`LOAD ""`) that
puts the game in memory and starts it.  It then checks its own work: the new TAP is loaded again through the real
Spectrum ROM and must reach the game's start with identical code, and (with the +2 and +3 ROMs given) it must also load
and run in 128 mode on a +2 and on a +3.  A snapshot (`.sna`) of the running game is written too.

## Building

Any Linux (or other Unix) system with a C compiler:

    make

builds `zxdeprotect`.  A ready-made static Linux x86_64 binary, `zxdeprotect-linux-x86_64`, is included.
`make test` runs the Z80 self-tests.

## ROMs

The Spectrum ROMs are not included (they are Amstrad copyright); supply your own:

| File | What it is | Needed for |
|---|---|---|
| `48.rom` | the 48K ROM (16384 bytes) | always (`-r`) |
| `plus2-0.rom`, `plus2-1.rom` | the +2 ROMs 0 and 1 (16384 bytes each) | the check in 128 mode on a +2, and 128K games (`--xr`, `--xrom0`) |
| `plus3-41-0.rom` ... `plus3-41-3.rom` | the four English +3 v4.1 ROMs | the check on a +3 (`--p3 plus3-41-`) |

The examples below assume they are in a `roms/` folder.

## How to use it

Convert one tape (the TAP is written next to it as `game_deprotected.tap`):

    ./zxdeprotect -r roms/48.rom game.tzx

Convert one tape and check it on all three machines (recommended):

    ./zxdeprotect -r roms/48.rom --xr roms/plus2-1.rom --xrom0 roms/plus2-0.rom --p3 roms/plus3-41- game.tzx

Convert every tape in a folder - give a wildcard; each tape is converted in turn and a table follows:

    ./zxdeprotect -r roms/48.rom --xr roms/plus2-1.rom --xrom0 roms/plus2-0.rom --p3 roms/plus3-41- *.tzx

    === results
      Alien Highway.tzx                            PASS
      Human Killing Machine - 128k.tzx             PASS (128K game, +2 ROMs)
      Road Blasters - 128k (Kixx).tzx              FAIL (fails in 128 mode on the +2 or +3)
    2 of 3 converted.

Name the loader of each tape without converting anything:

    ./zxdeprotect --identify *.tzx

Show every option:

    ./zxdeprotect --help

### What the results mean

- **PASS** - the TAP loads and reaches the game's start with identical code; with the +2/+3 ROMs given, it also loads
  and runs in 48K mode and in 128 mode on a +2 and a +3.
- **PASS\*** - as PASS, with a note (for example a fallback snapshot: no clean start point was found).
- **PASS (128K game, +2 ROMs)** - the tape did not convert on the 48K ROM, so it was converted on the +2 ROMs as a 128K
  game; it works on the +2 and +3 (it is not expected to run on a 48K).
- **SKIP** - a multi-load game (it goes back to the tape while running), or a second side / level data that cannot be
  started on its own.
- **FAIL** - it did not convert, or the TAP failed a check.  When several tapes are converted, the TAP of a failed tape
  is removed, so only working TAPs are left.  Run that tape again with `-v` to see why.

Exit status for one tape: 0 converted and passed, 1 failed, 2 wrong command line, 3 skipped, 4 works in 48K mode but
fails on the +2 or +3.  For several tapes: 0 if every tape converted, else 1.

### Main options

| Option | Meaning |
|---|---|
| `-r FILE` | main ROM: the 48K ROM (or +2 ROM 1 for a 128K game, with `--rom0`) |
| `--xr FILE`, `--xrom0 FILE` | the +2 ROMs 1 and 0: also check in 128 mode on a +2, and retry a failed tape as a 128K game |
| `--p3 PREFIX` | the +3 ROMs `PREFIX0.rom`..`PREFIX3.rom`: also check on a +3 |
| `-o FILE`, `-n NAME` | output file and the name in its header (one tape only) |
| `-v` | show every step (use it when a tape fails) |
| `-K KEYS` | keys to press when a loader waits at a menu (default `1`) |
| `--identify` | name the loader only |
| `-h`, `--help` | every option, including the ones for difficult tapes |

### Converting a whole archive of zips

`wos_archive_scan.sh` works through a folder tree of game zips (for example a local copy of the World of Spectrum
archive): it unpacks one game at a time, converts every tape that uses a supported loader, and puts the TAPs in an
output folder.  Given `-0`, `-1` and `-3` (the +2 and +3 ROMs) it can also delete each zip whose tapes all converted
and passed every check - keep a copy of the archive, or use `-n` (dry run) first.  See the top of the script for its
options.

## Supported loaders

| Loader | Used by (examples) |
|---|---|
| Speedlock (types 1-7) | Ocean, Imagine, US Gold, Erbe and many others |
| Alkatraz | US Gold and others |
| Bleepload | Firebird |
| Power-Load | Incentive, Mirrorsoft |
| Elite Uni-Loader | Elite |
| Gargoyle / FTL loader | Gargoyle Games, Faster Than Light |
| Gremlin Turbo, Gremlin 2, Gremlin Multiload, Search Loader | Gremlin Graphics, Hewson and others |
| Paul Owens Protection System | Ocean, Imagine |
| Digital Integration loader | Tomahawk, TT Racer, ATF |
| Dinaload, Poliload | Dinamic |
| Hewson Slowload, Hewson Chip Factory loader | Hewson |
| Players 1 / Players 2 | Players |
| Novaload 48, LazerLoad 48 | Macadam Bumper, PSS |
| Busy soft | Ultrasoft |
| Softlock | Firebird |
| Cyberload | |
| Flash Load | |
| Haxpoc-Lock | |
| Mikro-Gen loader, Hyper-Loading | Mikro-Gen |
| Microsphere loader | Microsphere |
| Really-quite-fast loader | |
| Software Projects loader | Software Projects |
| Zydroload | |
| Injectaload / Excelerator | CRL |
| Jet-Load | |
| Micromega | Micromega |
| The Edge | The Edge |
| UnilODE | Trivial Pursuit question tapes |
| Speedlock Associates | Dan Dare II |

Tapes with the standard ROM loader are not protected and need no converting.  One-off custom turbo loaders are not
supported, and neither are multi-load games (games that load more data from the tape while they run).

## Limitations

- Results come from the built-in emulator: every TAP is checked by loading it again through the real ROMs, but that is
  not the same as playing the game, and the TAPs have not been tried on real hardware.
- Tested on about 2,600 tapes from World of Spectrum.  A tape that uses a loader not listed above usually fails.
- Multi-load games are skipped.  A game that is a multi-load on a 48K but loads in one go on a 128K may convert as a
  128K game.
- When the game needs no relocator, only IM, I, SP and the interrupt state are restored at start-up (with the
  relocator, every CPU register is; see "How it works" below).

# Technical notes

The rest of this file describes how the converter works and what it does for particular loaders and games.

### How it works
1. The tape is turned into a stream of EAR pulses (TAP, TZX ids 10-15, 19, 20, 23-27, 2B and
   the informational blocks; CSW 0x18 is not supported).
2. A Z80 emulator boots the 48K ROM, types `LOAD ""` and plays the tape in real time with
   48K memory/port contention and floating-bus reads. Standard ROM-speed blocks are loaded
   through the ROM LD-BYTES entry for speed; everything else (Speedlock, Alcatraz, Bleepload
   and any other custom loader) runs its own code and reads the EAR line exactly as on a real
   machine, including its own decryption.
3. The game start is detected as the first never-executed RAM page entered after the last
   burst of tape activity, preferring pages written by other RAM code after the tape stopped
   (i.e. decrypted code). The state must then stay free of tape activity for 4 emulated seconds.
4. The changed RAM is clustered into the game's code range (system variables are excluded). Game memory
   in 5B00-5BFF and 5CCB-5DFF cannot be loaded by `LOAD "" CODE` safely, so it is stored after the main code
   with a small relocator that copies it into place, clears the staging area, restores every CPU register and starts the game.
   Changed bytes within 2K above the main cluster (e.g. loader remnants the game may call) are included in the range.
5. Output: BASIC header+program (`CLEAR`, optional `LOAD ""SCREEN$`, `LOAD ""CODE`,
   `RANDOMIZE USR`), an optional screen block and the code block. If the game started with
   IM 0/2 or I != 3F, a small stub in a REM line restores IM, I, SP and interrupt state.

### Snapshot
Every run also writes `<output>.sna`: the exact captured game-start state (RAM, registers, IM, border). Load it in
any emulator to check the capture itself independently of the generated TAP loader.

### Games that fill RAM to the top (dead-stack loader)

Some games use every byte from 5B00 to FFFF, including the system-variable area, so there is nowhere to
append the usual relocator.  In that case the converter:

1. loads the main block, the printer buffer (5B00-5BFF) and a small loader with ordinary `LOAD "" CODE`;
2. puts that loader in the unused stack space just *below* the game's stack pointer (the game starts with
   SP pointing above it, so those bytes are dead);
3. the loader reads the system-variable area 5C00-5DFF (an ordinary headered CODE block named `sysvars`, so every block
   on the tape has a header) with the ROM routine at 0556 (this destroys the BASIC session, which is fine), restores every CPU register and starts the game.

Hypersports (entry 5BCC, code 5E00-FFFE, SP=5BC9, IM 2) is the example that needed this.  If there is no
room below SP either, a warning is printed and the low memory is not saved.

`test/full.tap` + `test/fake48g.rom` reproduce this situation; `test/deadtest.c` runs the generated loader on
the Z80 core and compares memory and all registers with the captured `.sna`.

### Long pauses between blocks

Speedlock tapes pause about 4 s after the BASIC loader.  "Quiet" time (used to decide that the game has
started) is only counted while the tape is playing signal, and a much longer wait is used while a lot of
tape data is still ahead.  `test/slow.tzx` (15 s pause) reproduces the old premature-capture failure that
produced a black screen on Batman and Buck Rogers.

### When no clean start point is found

If the game never jumps into a fresh page of loaded code (for example it re-enters a page its loader already
used), the converter takes a snapshot of the running game 5 s after the tape ends and writes a TAP that restarts
from exactly that state (all registers and memory are restored).  `test/reentry.tap` + `test/fake48h.rom`
reproduce this.  `test/snarun.c` replays a snapshot against a tape for debugging.

### Names with control codes, and stuck loaders

Header names are reduced to plain printable text (Cobra's tape names the program `AT 1,0 " COBRA" ,`, and a
name that ends in an AT code makes the ROM report "Integer out of range" when it prints `Program: name`).
`test/ctrlname.tap` covers it.  If the tape finishes but almost none of its data reached memory, the loader got
stuck; the converter then stops with an error instead of writing a useless TAP.  `-v` prints a progress line
every 10 s of emulated time (tape block, PC, SP) showing where a loader stalls.

### Closing edge at the end of the tape

A TZX whose last block has no pause ends on its final pulse, whereas a real cassette always has one more
transition.  Speedlock loaders wait for the edge that closes the last bit and otherwise time out, wipe memory
and beep (Cobra, Batman and Buck Rogers all end this way).  The tape now gets a short closing edge.
`test/nopause.tzx` reproduces it.  `test/boottrace.c` dumps memory and registers at chosen times with a real ROM
(a handy way to find out why a loader stalls).

### Identifying the loader (`--identify`, and automatically at the start of every run)

    zxdeprotect --identify game.tzx            (no ROM needed, nothing is converted)

Every run now starts with a `Loader:` line; `-v` or `--identify` adds the evidence. It uses only the tape:

* **Text in the ROM-speed stub.** Speedlock tapes carry "SPEEDLOCK Protection System / Software by David Aubrey Jones
  1984|1985 ..." and Alkatraz tapes "ALKATRAZ PROTECTION SYSTEM ... JANUARY 1986". Text found = high confidence, and the
  year in it is the version evidence (Speedlock 1984 stubs also carry a phone number).
* **Layout.** Turbo bit lengths, lead-in kind (ID11 turbo block, or ID12/ID13 pulse pairs + ID14 data), one-byte sync
  stubs, number of stages, last-block pause. Without text this gives only "Speedlock-style loader" (medium) or
  "Custom turbo loader" (low).
* **Bleepload** is recognised only by its own text; there is no layout rule for it yet, so an unlabelled Bleepload tape
  shows as a custom turbo loader. Send such a tape and a rule can be added.

Speedlock versions are numbered 1 to 7 as on World of Spectrum / ZXDB ("Speedlock - type 4"). The type comes from the tape's
own stub, parameter block, speed and, for types 3 and 4, the loader's tape loop. Some magazine articles number them
differently (Jon North's "Speedlock 2" is type 4 here). `speedlock_versions.csv` lists the type of each tape examined.
For your own names, give a database file with `-I versions.db`, one line per version (only for tapes with a dated stub):

    # family|year|phone number present (0, 1 or *)|name
    Speedlock|1984|1|Speedlock 1
    Speedlock|1985|*|Speedlock 2

### Multi-load tapes, skips and keys

Some tapes stop at a TZX "stop the tape" command and wait for a key (the loader prints a menu or "press a key"). The
converter now notices the CPU idle in a ROM key wait, presses a key (`-K KEYS`, default `1`) and restarts the tape.
A tape that is the second side or level data of another game (it does not start with a ROM-speed header), or a
game that goes back to tape while running (multi-load) or needs 128K, is skipped with a `skip:` message and exit
status 3 rather than producing a TAP that cannot work.

### 128K games

Some Speedlock titles (Hydra, Cisco Heat, Space Gun, Total Recall, Rod-Land, ...) are 128K games: their tape holds
blocks named BANK0, BANK1 ... which the loader pages into C000 through port 7FFD.  The emulator now models the
128K RAM banks.  When a game uses them the output TAP contains one CODE block per extra bank ("BANKn"), the BASIC
loader pages each one in (`OUT 32765,16+n`) before loading it, and the start stub restores the final 7FFD value.
A 128K .sna of the captured state is written next to the TAP.  The self-check compares every bank.

Known limit: when the BASIC loader has almost no free memory (code from 5E00 to FFFF and no room for a
dead-stack loader) the ROM stops with "4 Out of memory"; the self-check reports this as FAILED rather than
writing a TAP that looks fine.  When the loader cannot go anywhere else it is placed in the printer buffer (5B00-5BFF), whose game data is then not saved; this is how Rod-Land converts.

Set ZXD_DBG=1 to get extra diagnostics when the self-check fails.

### +3 check (`--p3`)

    zxdeprotect -r roms/48.rom --xr roms/plus2-1.rom --xrom0 roms/plus2-0.rom --p3 roms/plus3-41- -o out.tap in.tzx

`--p3 PREFIX` loads the finished TAP a third time on an emulated +3: the four English v4.1 ROMs `PREFIX0.rom` (editor and
menu) to `PREFIX3.rom` (48 BASIC), or one 64 KB file holding all four.  The +3 boots to its menu, Loader is chosen, the TAP
loads in 128 mode and must reach the game start with identical code and banks, then runs for 20 s like the other two.
The emulator models what a tape game meets on a +3: the four ROMs (port 1FFD bit 2), a disk controller with no disk drive
ready (+3DOS starts up and shows "Drives A: and M: available"), and no floating bus (unattached ports read FF).  Not
modelled: the +3's all-RAM paging modes, its different contention, and a real disk drive.

On a +3, 128 BASIC's interrupt routine counts down the disk motor timer at E600 in bank 7, so a 128K game whose bank 7 is
loaded from tape would start with that byte changed.  The code that starts such a game now writes the byte back first.

Every game must run on the +3, 48K games included, even when the original tape would not.  When the TAP's game does worse
on the +3, the captured original is also run there and the log says whether it does the same (then the game itself must be
made to work), but the run check fails either way.

A 48K game in interrupt mode 2 whose vector is read from the ROM (I below 40) gets the ROM's bytes at I*256+FF; the +3's ROM
holds its own code where the 48K ROM has spare FF bytes (Tomahawk: I=39, FF FF on the 48K and +2, 00 21 on the +3, so the game
jumps into BASIC).  With `--p3` the converter gives such a game an I whose bytes are the same on every model: a ROM page where
all the ROMs agree (Tomahawk: 3B), else a RAM page holding the same bytes that the game never writes.
`wos_archive_scan.sh -3 PREFIX` adds `--p3`.

### Speedlock Associates (Dan Dare II)

Virgin's Dan Dare II: Mekon's Revenge (1988) starts its loader from a short form of the Speedlock type 7 BASIC stub; the loader
decrypts the text "(c) 1987 Speedlock Associates" (which Speedlock type 4 tapes also carry).  It is reported as
"Speedlock Associates" and converts like any Speedlock tape.

### UnilODE (Trivial Pursuit)

UnilODE (Oxford Digital Enterprises, 1986) is the question-tape loader inside Domark's Trivial Pursuit.  The main programs
load at ROM speed and convert as usual; they are reported as "UnilODE - main program".  The question tapes are data the
game loads from its menu (Load Questions): they are reported as "UnilODE - question tape, N sets" and are not converted
(use the original question tapes with the converted game).

### The Edge

The Edge's loader (1984-86: Starbike, Psytraxx, Brian Bloodaxe) is reported as "The Edge" with the bit timings of its turbo
blocks.  Its BASIC copies a small loader to FF00, which reads the screen and the game as turbo blocks with no flag byte.

### Micromega

Micromega's loading scheme (1984-85: Jasper, also its demo on the Personal Computer Games issue 13 cover tape, Braxx Bluff, Kentilla, A Day in the Life) is reported as "Micromega" with the
number of 3510-byte blocks the game loads in.  A short ROM-speed-like loader block checks its own sum, then reads a
header and the game in blocks of 3510 bytes, printing "Loading: NAME nn" as it goes.

### LazerLoad 48 (PSS)

LazerLoad 48 is the name the loader of Macadam Bumper (ERE Informatique, published by PSS, 1985) gives itself: "Protected
By LazerLoad 48 ... Written By Jedi Of Pss".  It is Novaload 48 under another name (the same 22-byte loader block).
Tapes that say so are reported as "LazerLoad 48" with the bit timings of their turbo blocks; the others stay "Novaload 48".

### Jet-Load

Sigmasoft's Jet-Load (1985, Central Solutions: Dungeon Dare, Classroom Chaos, Prelude, Just Imagine) is reported as
"Jet-Load" with the bit timings of its turbo blocks.

### Injectaload / Excelerator (CRL)

CRL's loaders of 1987-88 are reported as "Injectaload / Excelerator" with the version named in the loader.  Some
Excelerator adventure sides hold two parts, each with its own loader: the converter writes the later ones as
"NAME (part 2).tap" (or converts one with --part N).

### MultiLoad (D. G. Cooke)

D. G. Cooke's MultiLoad is reported as "Gremlin Multiload" with the year of its loader: 1987 (Deflektor) or 1988 (Blood Brothers,
and Pac-Land, the "Activision (MultiLoad)" version).  Pac-Land converts on the 128K ROMs.

### Alkatraz versions

Alkatraz is reported by version: version 1 is the stub with the "ALKATRAZ PROTECTION SYSTEM" text (720 Degrees, Artura, Legend of
Kage ...); version 2 is Alkatraz 2, whose BASIC stub is XOR-encrypted and has no text (Outrun Europa, Gauntlet 3, Shadow Dancer).
The Alkatraz 2 games are multi-loads that load their levels from tape, and are not supported.

### Zydroload

Zydro's loader for New Frontier (The Light Corridor, Magic Johnson's Basketball) is recognised by its loader code.  The
Zydroload multi-loads Hostages, North & South and Time Out, which load their stages from tape during play, are not supported.  A TZX that jumps back for ever (Magic Johnson's repeated menu) is played with the
jump repeated 4 times.

### Software Projects loader

Software Projects' loader (BC's Quest for Tires, Learning with Leeper, Lode Runner) is recognised by its loader code.  These games
decrypt themselves with bytes read from the 48K ROM, before and again after the code-book question, so the originals fail on a
+2/+3.  With `--xr` the converter answers the question and starts the game after both decryptions, so the TAPs work in 48K and
128 mode without the code book.

### Really-quite-fast loader

Mark Incley's Really-quite-fast loader (Gremlin's Gary Lineker's Superskills) is recognised by its text.

### Mikro-Gen and Microsphere

Mikro-Gen's loader is recognised by its code: the Hyper-Loading version (Laserwarp, Air Traffic Control, including Laserwarp's
ROM-speed recording) and the later one (Pyjamarama, Automania, Stainless Steel, Three Weeks in Paradise).  Microsphere's loader
(Skool Daze, Back to Skool, Sky Ranger) is recognised by its decrypter.

### Haxpoc-Lock

Haxpoc-Lock (Domark's Star Wars, both releases) is recognised by its text.

### Flash Load

New Generation Software's Flash Load (Cliff Hanger, and The Great Fire of London from Rabbit) is recognised by its loader code.

### Cyberload

Cyberload 1.1 (Silverbird re-releases of Cauldron, Cauldron II and The Sacred Armour of Antiriad) is recognised by its text.

### Softlock (Firebird) and Elite's Lenslok

Both versions of Softlock are recognised: type 1 (Elite 48K, Rasputin, Chimera, Skyfox ...) and type 2 (PHM Pegasus).
Elite, Tomahawk and TT Racer also ask for a code read through the Lenslok plastic lens; their converted TAPs start after that
check, so no lens is needed.  ATF and Bobsleigh ask for a security code from a card; their converted TAPs start after that check too.

### Bleepload (Firebird) and printer-buffer code

Bleepload tapes (I, Ball; Bubble Bobble ...) are recognised by their many short, near-equal-length turbo blocks
(the loader counts the blocks in hex).  They are run in the emulator like any other loader.  When the game keeps
code or data in the printer buffer (5B00-5BFF) and there is no free RAM for a relocator, that part is written as
its own `lowmem` CODE block and loaded by the BASIC loader; changed system-variable bytes (5CCB-5DFF, normally
leftovers of the original BASIC loader) are then not restored, and the tool says so.

Some games finish loading from the other side of the tape (Chase HQ, Portuguese release).  When "... Side 1 ..." does not start
by itself and "... Side 2 ..." (or Side A / Side B) is in the same directory, the tool adds its blocks and tries again; `--side2`
does that at once.

When no clean game start is found (a game that keeps loading while it runs, e.g. Bubble Bobble), the tool snapshots
the running game a few seconds after the tape ends, at a moment when the CPU is in RAM, so the output never restarts
inside a ROM routine. The screen block is loaded last so the ROM's "Bytes:" messages do not stay on the title screen.

"128K only" BASIC loaders (Earthlight 128, Brainstorm side B) PEEK the FLAGS system variable (5C3B) and stop with
"THIS PROGRAM WILL ONLY RUN ON A 128K SPECTRUM" unless bit 4 is set, as it is in 128 BASIC; the emulator sets that
bit after start-up (it is unused on a 48K machine).

#### Testing on a real 128K ROM

`zxdeprotect -r plus2-1.rom --rom0 plus2-0.rom tape.tzx` emulates a 128K/+2 (ROM 0 + ROM 1, start-up menu, Tape Loader).
Findings from it: 128 BASIC pages ROMs from BANKM (5B5C), so the generated BASIC POKEs 23388 together with each OUT 32765;
and nothing may be loaded into 5B00-5BFF while 128 BASIC runs, so the loader reads that area itself.  A few games
whose own code/loader lives in the printer buffer still only verify on the 48K ROM.

## Licence

ZX-Deprotect is free software: you can redistribute it and/or modify it under the terms of the GNU General Public
License as published by the Free Software Foundation, either version 3 of the License, or (at your option) any later
version.  It is distributed in the hope that it will be useful, but WITHOUT ANY WARRANTY; without even the implied
warranty of MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See [LICENSE](LICENSE) for the full text.
