#!/bin/bash
# The ironic SD harness: boot the real d2x cIOS in ironic, read and write files on a
# FAT32 SD image through d2x's FAT module, compare the image. Prints PASS or FAIL.
#
#     wsl bash tests/ironic/run.sh        (from Git Bash: wsl bash tests/ironic/run.sh < /dev/null)
#
# Needs tools/build.sh to have run (build/d2x-v*/*.app). Everything private comes from
# the environment (nothing of one workstation is written into the project):
#   IRONIC_BIN      the ironic-tui binary, built from the sd-hardening branch   [$HOME/ironic/target/release/ironic-tui]
#   IRONIC_PYRONIC  ironic's pyronic folder (the Python client)                [$HOME/ironic/pyronic]
#   IRONIC_DATA     folder with boot0.bin otp.bin seeprom.bin (a Wii's own dumps, private)  [$HOME/ironic-data]
#   IRONIC_NAND     a NAND image with the base IOS installed (a dump, private); never modified [$IRONIC_DATA/nand.bin]
#   D2X_BASES       folder of IOSnn-vVVVV/{title.tmd,*.app} extracted from that NAND (private) [required]
# Optional: SLOT (249) BASE_IOS (56) BASE_VER (5661) CIOS_VER (21011) PORT (55031)
#   TIMEOUT (seconds for the whole test phase, 3000) KEEP=1 (keep the run folder) WORK=DIR (run folder)
#   FAT_SIZE_MB (100) FAT_SPC (1)   IRONIC_ARGS="..." extra ironic arguments   IRONIC_SD_LOG_BASE=file (SD model log, ".install" and ".test" are added; default WORK/sd.log); IRONIC_SD_FULLLOG=1 logs every register access
#   NO_BUILD=1 reuse the cIOS built in the last run of this WORK folder
# Exit status: 0 PASS, 1 FAIL (a check failed), 2 setup error, 3 timeout.
set -u
here=$(cd "$(dirname "$0")" && pwd)
root=$(cd "$here/../.." && pwd)
SLOT=${SLOT:-249}; BASE_IOS=${BASE_IOS:-56}; BASE_VER=${BASE_VER:-5661}; CIOS_VER=${CIOS_VER:-21011}
PORT=${PORT:-55031}; TIMEOUT=${TIMEOUT:-3000}
IRONIC_BIN=${IRONIC_BIN:-$HOME/ironic/target/release/ironic-tui}
IRONIC_PYRONIC=${IRONIC_PYRONIC:-$HOME/ironic/pyronic}
IRONIC_DATA=${IRONIC_DATA:-$HOME/ironic-data}
IRONIC_NAND=${IRONIC_NAND:-$IRONIC_DATA/nand.bin}
die() { echo "setup error: $*" >&2; exit 2; }
[ -x "$IRONIC_BIN" ] || die "IRONIC_BIN $IRONIC_BIN is not an executable"
[ -d "$IRONIC_PYRONIC/pyronic" ] || die "IRONIC_PYRONIC $IRONIC_PYRONIC has no pyronic package"
for f in boot0.bin otp.bin seeprom.bin; do [ -e "$IRONIC_DATA/$f" ] || die "$IRONIC_DATA/$f missing"; done
[ -e "$IRONIC_NAND" ] || die "IRONIC_NAND $IRONIC_NAND missing"
[ -d "${D2X_BASES:-/nonexistent}/IOS${BASE_IOS}-v${BASE_VER}" ] || die "D2X_BASES must hold IOS${BASE_IOS}-v${BASE_VER}/ (title.tmd and the .app files)"
mods=$(ls -d "$root"/build/d2x-v*/ 2>/dev/null | tail -1)
[ -e "${mods}MLOAD.app" ] || die "no build/d2x-v*/MLOAD.app: run tools/build.sh first"
python3 -c "import sys; assert sys.version_info >= (3, 9)" || die "Python 3.9 or newer needed"
command -v mkfs.fat >/dev/null && command -v fsck.fat >/dev/null || die "dosfstools (mkfs.fat, fsck.fat) needed"

work=${WORK:-$(mktemp -d /tmp/d2x-ironic.XXXXXX)}
mkdir -p "$work"; work=$(cd "$work" && pwd)
echo "run folder: $work"
export PYTHONPATH=$IRONIC_PYRONIC:$here/stubs
SOCK=/tmp/ironic-ppc.sock     # pyronic's default; one harness at a time

# --- ironic start/stop (the TUI wants a terminal, so it runs under script) -----
ironic_start() {      # DIR LABEL
    local dir=$1
    cd "$dir" || exit 2
    for f in boot0 otp seeprom; do [ -e $f.bin ] || ln -s "$IRONIC_DATA/$f.bin" $f.bin; done
    [ -e nand.bin ] || ln -s "$IRONIC_NAND" nand.bin     # the NAND writes go to saved-writes here
    rm -f "$SOCK"
    export IRONIC_SD_WRITEBACK=1                  # SD writes go to sd.img (needs the sd-hardening ironic)
    export IRONIC_SD_LOG=${IRONIC_SD_LOG_BASE:-$work/sd.log}.$2      # one SD model log per phase
    script -qfc "$IRONIC_BIN --logging info -u $PORT --ppc-hle ${IRONIC_ARGS:-}" typescript.$2 >/dev/null 2>&1 </dev/null &
    spid=$!
    for i in $(seq 1 150); do [ -S "$SOCK" ] && break; sleep 1; done
    [ -S "$SOCK" ] || { echo "ironic did not open $SOCK"; ironic_stop "$dir"; exit 2; }
    sleep 8
}
ironic_stop() {       # DIR : SIGINT makes ironic save the NAND writes
    local dir=$1 p
    mine() { for p in $(pgrep -f ironic-tui); do [ "$(readlink /proc/$p/cwd)" = "$dir" ] && echo $p; done; }
    for p in $(mine); do kill -INT $p; done
    for i in $(seq 1 100); do [ -z "$(mine)" ] && break; sleep 0.1; done
    for p in $(mine); do kill -KILL $p; done
    wait 2>/dev/null
}
trap 'ironic_stop "$work"' EXIT

# --- 1. build the cIOS slot from the release modules ---------------------------
if [ -z "${NO_BUILD:-}" ] || [ ! -e "$work/slot/title.tmd" ]; then
    python3 "$here/build_cios.py" "$BASE_IOS" "$BASE_VER" "$SLOT" "$CIOS_VER" "$root/build/ciosmaps.xml" "$mods" \
        "$D2X_BASES" "$work/slot" || die "build_cios.py failed"
fi

# --- 2. the SD image and the inputs --------------------------------------------
python3 "$here/mkwork.py" "$work" || die "mkwork.py failed"
cp "$work/sd.img" "$work/sd.img.orig"

# --- 3. install the slot into a copy of the NAND (ironic's saved-writes) -------
echo "== install slot $SLOT"
ironic_start "$work" install
timeout 900 python3 "$here/inst.py" "$SLOT" "$work/slot" 2>&1 | grep -a 'MISMATCH\|Error\|assert\|final\|applied\|Traceback' | tee "$work/install.txt"
ironic_stop "$work"
grep -q "MISMATCH\|Traceback" "$work/install.txt" && die "install failed (see $work/install.txt)"
grep -q "^final" "$work/install.txt" || die "install did not finish"

# --- 4. boot again (the NAND now has the cIOS), load it, run the PPC side -------
echo "== boot slot $SLOT and test"
ironic_start "$work" test
timeout 120 python3 "$IRONIC_PYRONIC/load_ios.py" "$SLOT" 2>&1 | grep -a 'fd=\|returned' | tail -2
timeout "$TIMEOUT" python3 "$here/sdtest.py" "$work" 2>&1 | tee "$work/sdtest.txt" | grep -a '^PASS\|^FAIL\|^SDTEST\|Traceback\|Error'
rc=${PIPESTATUS[0]}
ironic_stop "$work"      # the image is written back when ironic exits
[ "$rc" = 124 ] && { echo "RESULT: TIMEOUT"; exit 3; }

# --- 5. compare the image on the host ------------------------------------------
echo "== image"
python3 "$here/check_image.py" "$work" "$work/sd.img"; irc=$?
if [ "$rc" = 0 ] && [ "$irc" = 0 ]; then echo "RESULT: PASS"; res=0; else echo "RESULT: FAIL (PPC side rc=$rc, image rc=$irc; logs in $work)"; res=1; fi
trap - EXIT
[ -z "${KEEP:-}" ] && [ "$res" = 0 ] && [ -z "${WORK:-}" ] && rm -rf "$work"
exit $res
