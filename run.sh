#!/bin/sh
# badapple launcher for Bidhata Menu (Hiby R1 Pro)
#
# Place in Apps/badapple/:
#   run.sh          this script
#   badapple_r1     player binary
#   badapple.vid    video file
#   badapple.pcm    audio file, same basename as .vid
#
# Stops stock player/menu, plays the clip, restarts menu on exit.

log() {
    echo "badapple: $*" > /dev/console 2>/dev/null
}

# HWVOL: hardware/analog volume, 0..100, 100 = max. Main control.
# VOLUME: software volume, 0..100. Keep it high; use HWVOL to lower level.
HWVOL=50
VOLUME=100

SCRIPT_DIR=$(dirname "$0")

if ! cd "$SCRIPT_DIR"; then
    log "cannot cd to $SCRIPT_DIR"
    bidhata-launcher.sh
    exit 1
fi

# Approximate attenuation in dB for logging.
case "$HWVOL" in
    ''|*[!0-9]*)
        HWDB="?"
        ;;
    *)
        HWDB=$(( (100 - HWVOL) * 1275 / 1000 ))
        ;;
esac

log "Starting badapple_r1 (hwvol=$HWVOL ~ -${HWDB} dB, volume=$VOLUME)"

# Free screen and audio device.
killall    hiby_player >/dev/null 2>&1
killall -9 hiby_player >/dev/null 2>&1
killall    bidhata-menu >/dev/null 2>&1
killall -9 bidhata-menu >/dev/null 2>&1
killall    bidhata-launcher.sh >/dev/null 2>&1
killall -9 bidhata-launcher.sh >/dev/null 2>&1

chmod +x badapple_r1 2>/dev/null

# Choose clip: argument > badapple.vid > testclip.vid > first *.vid.
# The matching .pcm is selected automatically by basename.
VID="$1"

if [ -z "$VID" ]; then
    for f in badapple.vid testclip.vid; do
        if [ -f "$f" ]; then
            VID="$f"
            break
        fi
    done
fi

if [ -z "$VID" ]; then
    for f in *.vid; do
        if [ -f "$f" ]; then
            VID="$f"
            break
        fi
    done
fi

if [ -z "$VID" ] || [ ! -f "$VID" ]; then
    log "no .vid file found in $SCRIPT_DIR"
    bidhata-launcher.sh
    exit 1
fi

if [ -x "./badapple_r1" ]; then
    ./badapple_r1 "$VID" --hwvol "$HWVOL" --volume "$VOLUME" > badapple.log 2>&1
    RC=$?
else
    log "badapple_r1 not found/executable in $SCRIPT_DIR"
    RC=1
fi

log "badapple_r1 exited (rc=$RC), log: $SCRIPT_DIR/badapple.log"

bidhata-launcher.sh
