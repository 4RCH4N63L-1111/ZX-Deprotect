#!/usr/bin/env bash
# wos_archive_scan.sh - walk a local copy of the World of Spectrum archive, and for every game zip that holds a
# tape with one of the supported loaders: unzip it, convert it with zxdeprotect, check the result on a 48K, a 128K +2 and
# a +3, and - only when the conversion verified on all three - DELETE the zip (and the unzipped tape) and move on.
#
#   ./wos_archive_scan.sh [options] ARCHIVE_DIR
#
#   -b BIN     zxdeprotect binary            (default ./zxdeprotect/zxdeprotect-linux-x86_64, else next to this script)
#   -r ROM     48.rom                        (default ./48.rom)
#   -0 ROM0    +2 ROM 0 (the 128 editor/menu, 16 KB, e.g. roms/plus2-0.rom)  \  all three are needed before any zip is
#   -1 ROM1    +2 ROM 1 (the 48 BASIC ROM, e.g. roms/plus2-1.rom)            |  deleted: without them nothing is deleted
#   -3 PREFIX  +3 ROMs PREFIX0.rom..PREFIX3.rom (e.g. roms/plus3-41-)        /   (as with -n); see below
#   -o DIR     output folder                 (default ./wos_converted; must be outside ARCHIVE_DIR)
#   -L REGEX   loaders to work on            (default: every supported loader, see LOADRE below)
#   -t SECS    time limit per tape           (default 900)
#   -K KEYS    keys the emulator may press at a menu (default 1)
#   -n         dry run: do everything except delete anything
#   -s         also delete after a "verified with a note" result (fallback snapshot); default keeps those zips
#   -R         retry zips that failed or were kept on an earlier run (default: skip everything already processed)
#   -y         do not ask for confirmation before the first deletion
#
# THE CHECKS (the same as the test runs): every tape is converted on the 48K ROM; the TAP must load and verify there, then
# load and run in 128 mode on the +2 (-0/-1) and on the +3 (-3).  A tape that fails in 48K mode is converted again on the
# +2 ROMs (a 128K game) and that TAP must verify on the +2 and the +3 ("128K ROM" in the notes; it is not expected to run on
# a 48K).  A TAP that works in 48K mode but not on the +2 or +3 is a FAIL.  Without all of -0, -1 and -3 the tapes are
# still converted and checked as far as the ROMs given allow, but no zip is deleted.
#
# WHAT GETS DELETED: a game zip is deleted only when it contained at least one tape with a supported loader,
# EVERY tape in it was one of those, EVERY one of them converted and verified, and the converted TAP is safely in the
# output folder.  A zip that also holds anything else (another loader, a snapshot, a manual), or that has any failure,
# is KEPT.  Zips with no matching tape are never touched.  Verified means: the generated TAP reloads through the real
# ROM and reaches the game start with identical code - it is NOT a play test.  Deleted files cannot be recovered, so
# keep a copy of the archive (or run with -n first) if you may still want the originals.
#
# Disk use: only ONE game is ever unpacked at a time; its unpacked files (tape, logs, snapshot) are deleted as soon as
# it has been tested, whatever the result.  Only the small converted TAPs/SNAs (and the tape + log of any failure) stay in OUT.
#
# Output: OUT/tap/<same folders as the archive>/<zip>__<tape>.tap (+ .sna), OUT/results.csv, OUT/failures/ (tape + log,
# for sending back so the converter can be fixed), OUT/failures.tar.gz.  Safe to stop (Ctrl-C) and run again.
set -u
HERE=$(cd "$(dirname "$0")" && pwd)
BIN=; ROM=./48.rom; ROM0=; ROM1=; P3=; OUT=./wos_converted; TMO=900; KEYS=1
# the supported loaders, as zxdeprotect --identify names them (Standard ROM tapes and custom turbo loaders are not converted)
LOADRE='^(Speedlock|Alkatraz|Bleepload|Power-Load|Elite Uni-Loader|Gargoyle/FTL|Gremlin|Search Loader|Paul Owens|Digital Integration|Dinaload|Poliload|Hewson|Players [12]|Novaload|LazerLoad|Busy soft|Softlock|Cyberload|Flash Load|Haxpoc-Lock|Mikro-Gen|Hyper-Loading|Microsphere|Really-quite-fast|Software Projects|Zydroload|Injectaload|Jet-Load|Micromega|The Edge|UnilODE|Speedlock Associates)'
DRY=0; DELPN=0; RETRY=0; YES=0
while getopts "b:r:0:1:3:o:L:t:K:nsRy" o; do case $o in
  b) BIN=$OPTARG;; r) ROM=$OPTARG;; 0) ROM0=$OPTARG;; 1) ROM1=$OPTARG;; 3) P3=$OPTARG;; o) OUT=$OPTARG;; L) LOADRE=$OPTARG;; t) TMO=$OPTARG;; K) KEYS=$OPTARG;;
  n) DRY=1;; s) DELPN=1;; R) RETRY=1;; y) YES=1;; *) sed -n '2,38p' "$0"; exit 2;; esac; done
shift $((OPTIND-1)); ARC=${1:-}
[ -n "$ARC" ] && [ -d "$ARC" ] || { echo "usage: $0 [options] ARCHIVE_DIR   (see the top of this file)"; exit 2; }
ARC=$(cd "$ARC" && pwd -P); [ "$ARC" != "/" ] || { echo "refusing to scan /"; exit 2; }
[ -n "$BIN" ] || for c in ./zxdeprotect/zxdeprotect-linux-x86_64 ./zxdeprotect-linux-x86_64 "$HERE/zxdeprotect-linux-x86_64"; do [ -x "$c" ] && BIN=$c && break; done
[ -x "${BIN:-/nonexistent}" ] || { echo "cannot find the zxdeprotect binary (use -b)"; exit 2; }
[ -f "$ROM" ] || { echo "48.rom not found at $ROM (use -r)"; exit 2; }
[ -z "$ROM0" ] || [ -f "$ROM0" ] || { echo "ROM 0 not found at $ROM0"; exit 2; }
[ -z "$ROM1" ] || [ -f "$ROM1" ] || { echo "ROM 1 not found at $ROM1"; exit 2; }
if [ -n "$ROM0$ROM1" ] && { [ -z "$ROM0" ] || [ -z "$ROM1" ]; }; then echo "give both -0 (ROM 0) and -1 (ROM 1) for the +2 check"; exit 2; fi
if [ -n "$P3" ]; then for i in 0 1 2 3; do [ -f "$P3$i.rom" ] || { echo "+3 ROM not found: $P3$i.rom (-3)"; exit 2; }; done; fi
if [ -z "$ROM0" ] || [ -z "$P3" ]; then
  echo "note: without -0, -1 and -3 the +2 / +3 checks are not made, so no zip will be deleted (as with -n)"; DRY=1
fi
for t in unzip find sort grep sed timeout mktemp; do command -v $t >/dev/null || { echo "need $t installed"; exit 2; }; done
mkdir -p "$OUT" || exit 2; OUT=$(cd "$OUT" && pwd -P)
case "$OUT/" in "$ARC"/*) echo "the output folder must not be inside the archive folder"; exit 2;; esac
mkdir -p "$OUT/tap" "$OUT/failures" "$OUT/work" "$OUT/state"; touch "$OUT/state/done" "$OUT/state/kept"
[ -f "$OUT/results.csv" ] || echo 'zip,tape,loader,result,notes' > "$OUT/results.csv"
rm -rf "$OUT/work"/* 2>/dev/null          # leftovers of an interrupted run
# the unpacked files of one game are deleted as soon as that game has been tested, so the work folder never holds more than one
# game; refuse to start (or stop) if the disk holding the output folder is nearly full
MINFREE_MB=${MINFREE_MB:-300}
free_ok() { local kb; kb=$(df -Pk "$OUT" | awk 'NR==2{print $4}'); [ "${kb:-0}" -ge $((MINFREE_MB*1024)) ]; }
free_ok || { echo "less than ${MINFREE_MB} MB free on the disk holding $OUT - make space first"; exit 2; }
csv() { printf '"%s","%s","%s","%s","%s"\n' "$1" "$2" "$3" "$4" "$5" >> "$OUT/results.csv"; }

if [ $DRY -eq 0 ] && [ $YES -eq 0 ]; then
  echo "This will DELETE each game zip under $ARC once its conversion has verified."
  echo "(Deleted files cannot be recovered.  Use -n for a dry run, or -y to skip this question.)"
  read -r -p "Type YES to continue: " a; [ "$a" = YES ] || { echo "stopped"; exit 1; }
fi

key() { stat -c '%n|%s|%Y' "$1" 2>/dev/null; }
seen()  { grep -qxF -- "$(key "$1")" "$OUT/state/done"; }
nfound=0; nconv=0; ndel=0; nkept=0; nfail=0; nskip=0; nz=0
trap 'echo; echo "interrupted - run again to resume"; rm -rf "$OUT/work"/*; exit 130' INT TERM

while IFS= read -r -d '' zip; do
  nz=$((nz+1))
  if [ $RETRY -eq 0 ] && seen "$zip"; then continue; fi
  rel=${zip#"$ARC"/}; reldir=$(dirname "$rel"); zb=$(basename "$zip"); zb=${zb%.*}; zb=${zb%.[Tt][Zz][Xx]}; zb=${zb%.[Tt][Aa][Pp]}
  free_ok || { echo "stopping: less than ${MINFREE_MB} MB free on the output disk"; break; }
  w=$(mktemp -d "$OUT/work/z.XXXXXX") || continue
  if ! unzip -qo "$zip" -d "$w" 2>/dev/null; then
    echo "[bad zip ] $rel"; csv "$rel" "-" "-" "SKIP" "not a readable zip"; echo "$(key "$zip")" >> "$OUT/state/done"; rm -rf "$w"; continue
  fi
  # every file inside; tapes are what we convert
  ntapes=0; nmatch=0; nok=0; nother=0; allfiles=0; notes_zip=""
  while IFS= read -r -d '' f; do allfiles=$((allfiles+1)); done < <(find "$w" -type f -print0)
  while IFS= read -r -d '' f; do
    ntapes=$((ntapes+1)); tb=$(basename "$f"); tn=${tb%.*}
    id="$w/.id.$ntapes"; "$BIN" --identify "$f" > "$id" 2>&1
    loader=$(sed -n 's/^Loader: //p' "$id" | head -1 | sed 's/ \[.*//')
    if ! echo "$loader" | grep -qE -- "$LOADRE"; then
      nother=$((nother+1)); csv "$rel" "$tb" "${loader:-?}" "SKIP" "loader does not match"; continue
    fi
    nmatch=$((nmatch+1)); nfound=$((nfound+1))
    outdir="$OUT/tap/$reldir"; mkdir -p "$outdir"
    safe=$(printf '%s__%s' "$zb" "$tn" | tr -c 'A-Za-z0-9._()+,&\n-' '_')
    final="$outdir/$safe.tap"; out="$w/out.$ntapes.tap"; log="$w/.log.$ntapes"
    # 48K ROM; with -0/-1 the TAP is also loaded and run in 128 mode on the +2, with -3 on the +3 (exit status 4 = it works
    # in 48K mode only: FAIL).  With -0/-1 zxdeprotect itself converts a tape that fails on the 48K ROM again on the +2
    # ROMs (a 128K game) and says so with a "trying again on the +2 ROMs" line.
    timeout "$TMO" "$BIN" -r "$ROM" ${ROM1:+--xr "$ROM1"} ${ROM0:+--xrom0 "$ROM0"} ${P3:+--p3 "$P3"} -v -K "$KEYS" -o "$out" "$f" > "$log" 2>&1; rc=$?
    res=PASS; notes=""; r128=0
    { [ $rc -eq 0 ] && grep -q 'Verify: OK' "$log" && [ -s "$out" ]; } || res=FAIL
    [ $res = PASS ] && grep -q '^--- .* trying again on the +2 ROMs' "$log" && r128=1
    if grep -q '^level-data side:\|^skip: this tape does not start with a ROM-speed header' "$log"; then
      res=DATA; notes="second side / level data: nothing to convert on its own"
    elif [ $res = PASS ]; then
      grep -q 'no clean game-start' "$log" && { res="PASS*"; notes="fallback-snapshot"; }
      grep -q 'NOT saved' "$log" && { res=FAIL; notes="low memory not saved"; }
      [ $r128 = 1 ] && notes="128K ROM${notes:+, $notes}"
    elif [ $rc -eq 124 ]; then notes="timed out after ${TMO}s"
    elif [ $rc -eq 4 ]; then
      notes="works in 48K mode but not in 128 mode on the +2 or +3: $(grep -m1 '^Cross-check FAILED\|^Cross-check: loader reached\|^+3 check FAILED\|^+3 check: loader reached\|^Run check FAILED' "$log" | cut -c1-100)"
    else notes=$(grep -m1 '^error:\|^skip:\|Verify FAILED' "$log" | cut -c1-120); fi
    if [ "$res" != FAIL ]; then   # keep the result: move it into place, and only count it once it is really there
      if mv -f -- "$out" "$final" && [ -s "$final" ]; then
        [ -f "${out%.tap}.sna" ] && mv -f -- "${out%.tap}.sna" "${final%.tap}.sna"
      else res=FAIL; notes="could not store the converted TAP"; fi
    fi
    case $res in
      PASS)  nconv=$((nconv+1)); nok=$((nok+1));;
      "PASS*") nconv=$((nconv+1)); [ $DELPN -eq 1 ] && nok=$((nok+1));;
      FAIL)  nfail=$((nfail+1)); fd="$OUT/failures/$(echo "$rel/$tn" | tr '/ ' '__')"; mkdir -p "$fd"; cp "$f" "$fd/" ; cp "$id" "$fd/identify.txt"
             cp "$log" "$fd/zxdeprotect-v.log";;
    esac
    printf '  %-6s %-46.46s %-40.40s %s\n' "$res" "$rel" "$tb" "$notes"
    csv "$rel" "$tb" "$loader" "$res" "$notes"
  done < <(find "$w" -type f \( -iname '*.tzx' -o -iname '*.tap' \) -print0 | sort -z)
  # decide about the zip
  if [ $nmatch -eq 0 ]; then nskip=$((nskip+1)); echo "$(key "$zip")" >> "$OUT/state/done"; rm -rf "$w"; continue; fi
  if [ $nok -eq $nmatch ] && [ $nother -eq 0 ] && [ $allfiles -eq $ntapes ] && [ "$(find "$OUT/tap/$reldir" -name "$(printf '%s' "$zb" | tr -c 'A-Za-z0-9._()+,&\n-' '_')__*.tap" -size +0 2>/dev/null | wc -l)" -ge $nmatch ]; then
    if [ $DRY -eq 1 ]; then echo "  (dry run) would delete $rel"; nkept=$((nkept+1))
    elif rm -f -- "$zip"; then ndel=$((ndel+1)); echo "  deleted $rel"
    else echo "  could not delete $rel"; nkept=$((nkept+1)); fi
  else
    nkept=$((nkept+1)); echo "  kept    $rel  (not every file converted and verified)"; echo "$rel" >> "$OUT/state/kept"
  fi
  [ -e "$zip" ] && echo "$(key "$zip")" >> "$OUT/state/done"
  rm -rf "$w"
done < <(find "$ARC" -type f -iname '*.zip' -print0 | sort -z)

echo
echo "== summary: $nz zips looked at; $nfound tapes with a supported loader found; $nconv converted and verified;"
echo "   $nfail failed; $ndel zips deleted; $nkept kept; $nskip zips had nothing to convert."
echo "   converted TAPs: $OUT/tap     results: $OUT/results.csv"
if [ "$nfail" -gt 0 ] || [ -n "$(ls -A "$OUT/failures" 2>/dev/null)" ]; then
  tar czf "$OUT/failures.tar.gz" -C "$OUT" failures && echo "   failures bundled: $OUT/failures.tar.gz  <- send this file back so the converter can be fixed"
fi
rmdir "$OUT/work" 2>/dev/null; exit 0
