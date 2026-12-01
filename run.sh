#!/bin/sh
# badapple — launcher for the Bidhata Menu firmware (freakmonk/Hiby-r1-pro)
#
# Install on the player's SD card:
#   Apps/badapple/run.sh        <- this script
#   Apps/badapple/badapple_r1   <- player binary
#   Apps/badapple/badapple.vid  <- video (pack.py), badapple.pcm next to it
#
# When the menu entry runs, the screen and the sound device are freed
# (the stock hiby_player and the menu get killed), the clip plays, and
# the menu is restored on exit.

# VOLUME SETTINGS (edit here, no rebuild needed).
#
# HWVOL is the MAIN control: analog attenuation in the CS43131 mixer,
# clean at any level (no quantization noise). 100 = maximum (0 dB).
# The control scale is ~0.5 dB per raw unit; one HWVOL unit is ~1.3 dB:
#     90 ~ -13 dB   80 ~ -25   70 ~ -38   60 ~ -51
#     55 ~ -57 dB   50 ~ -64   40 ~ -76   30 ~ -89
# The applied value shows up in the log: mixer: "Left" -> N/255
# (attenuation in dB ~ -N/2). The default 55 ~ -57 dB is comfortably
# quiet even on sensitive headphones.
#
# VOLUME is the software volume, 0..100. Keep it at 100 so the signal
# reaches the DAC at full level; do not go below ~10 (16-bit
# quantization noise becomes audible). Use HWVOL for attenuation.
HWVOL=55
VOLUME=70

SCRIPT_DIR=$(dirname "$0")
cd "$SCRIPT_DIR" || exit 1

log() {
    echo "badapple: $*" > /dev/console 2>/dev/null
}

# rough dB estimate for the log (1 HWVOL unit ~ 1.275 dB)
case "$HWVOL" in
    ''|*[!0-9]*) HWDB="?" ;;
    *) HWDB=$(( (100 - HWVOL) * 1275 / 1000 )) ;;
esac
log "Starting badapple_r1 (hwvol=$HWVOL ~ -${HWDB} dB, volume=$VOLUME)"

# free the screen and the sound device: the stock player is in the way
killall    hiby_player >/dev/null 2>&1
killall -9 hiby_player >/dev/null 2>&1
killall    bidhata-menu >/dev/null 2>&1
killall -9 bidhata-menu >/dev/null 2>&1
killall    bidhata-launcher.sh >/dev/null 2>&1
killall -9 bidhata-launcher.sh >/dev/null 2>&1

chmod +x badapple_r1 2>/dev/null

# which clip to play: argument > badapple.vid > testclip.vid > first *.vid
# (the .pcm is picked up automatically: same basename as the .vid)
VID="$1"
if [ -z "$VID" ]; then
    for f in badapple.vid testclip.vid; do
        if [ -f "$f" ]; then VID="$f"; break; fi
    done
fi
if [ -z "$VID" ]; then
    VID=$(ls *.vid 2>/dev/null | head -n 1)
fi

if [ -z "$VID" ] || [ ! -f "$VID" ]; then
    log "no .vid file found in $SCRIPT_DIR"
    bidhata-launcher.sh
    exit 1
fi

# each run's log goes to the card — read it from a PC if something is off
# --hwvol  : analog attenuation (main control, see HWVOL above)
# --volume : software volume (see VOLUME; the [ba] log line
#            "software volume N%" confirms it was applied)
if [ -x "./badapple_r1" ]; then
    ./badapple_r1 "$VID" --hwvol "$HWVOL" --volume "$VOLUME" > badapple.log 2>&1
    RC=$?
else
    log "badapple_r1 not found/executable in $SCRIPT_DIR"
    RC=1
fi

log "badapple_r1 exited (rc=$RC), log: $SCRIPT_DIR/badapple.log"

bidhata-launcher.sh
