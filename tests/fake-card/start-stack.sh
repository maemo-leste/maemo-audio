#!/bin/bash
# Bring the fake-card rig up after a reboot.
#
#   sudo ./start-stack.sh      (sudo for the module and the UCM files)
#
# Creates the fake card, puts the use-case file where alsa-lib looks for it, and
# starts the stack. The pipewire module carries a DT_NEEDED on the spa library,
# which lives in the spa plugin directory rather than on the loader path, so the
# loader path has to name it -- without that the module will not load at all and
# the daemon exits with "could not load mandatory module".
#
# Debug 4 because the codec lines (`codec raise`, `rt step`) are debug; at 3 a
# run that looks like it never raised the codec did raise it.
set -e
cd "$(dirname "$0")"

dummy_card() {
	local c
	for c in /proc/asound/card*/id; do
		[ "$(cat "$c" 2>/dev/null)" = Dummy ] && basename "$(dirname "$c")" | sed 's/card//'
	done
}

if [ -z "$(dummy_card)" ]; then
	modprobe snd_dummy pcm_devs=3 fake_volume=1
	sleep 1
	if [ -z "$(dummy_card)" ]; then
		echo "no fake card came up"
		exit 1
	fi
fi
echo "fake card is card $(dummy_card)"

mkdir -p /usr/share/alsa/ucm2/Dummy
cp Dummy/*.conf /usr/share/alsa/ucm2/Dummy/

pkill -x pipewire 2>/dev/null || true
pkill -x pipewire-pulse 2>/dev/null || true
pkill -x wireplumber 2>/dev/null || true
sleep 3

# The daemons belong to the desktop user, not to root: started as root they do
# not get a socket in the user's runtime directory. sudo is only for the module
# and the UCM files.
RUNAS=${SUDO_USER:-$(id -un)}
RUNDIR=/run/user/$(id -u "$RUNAS")
# The notification stream is pinned to whatever mixer it last played on. Point
# that pin at the fake card's mixer, or the alarm never reaches the card we are
# testing (and a raise to the other mixer is refused as "no usable control").
# WirePlumber rewrites the file when it stops, so this has to happen after the
# old instance is gone and before the new one reads it.
HOME_DIR=$(getent passwd "$RUNAS" | cut -d: -f6)
STATE=$HOME_DIR/.local/state/wireplumber/stream-properties
if [ -f "$STATE" ]; then
	python3 - "$STATE" <<'PY' || true
import re, sys
p = sys.argv[1]
s = open(p).read()
s = re.sub(r'(Output/Audio:application.id:hildon-plugins-notify-sv=\{[^}]*"target":")([^"]+)"',
           r'\g<1>maemo_mixer.dummy"', s)
open(p, 'w').write(s)
PY
fi

export PIPEWIRE_DEBUG=${PIPEWIRE_DEBUG:-4}
export WIREPLUMBER_DEBUG=${WIREPLUMBER_DEBUG:-4}
export LD_LIBRARY_PATH=/usr/lib/x86_64-linux-gnu/spa-0.2/maemo-flat-volume
export XDG_RUNTIME_DIR=$RUNDIR
rm -f "$RUNDIR"/pipewire-0.lock

start() {
	local out=$1; shift
	if [ "$(id -u)" = 0 ]; then
		runuser -u "$RUNAS" -- setsid env XDG_RUNTIME_DIR="$RUNDIR" \
			LD_LIBRARY_PATH="$LD_LIBRARY_PATH" PIPEWIRE_DEBUG="$PIPEWIRE_DEBUG" \
			WIREPLUMBER_DEBUG="$WIREPLUMBER_DEBUG" "$@" >"$out" 2>&1 &
	else
		setsid env XDG_RUNTIME_DIR="$RUNDIR" \
			LD_LIBRARY_PATH="$LD_LIBRARY_PATH" PIPEWIRE_DEBUG="$PIPEWIRE_DEBUG" \
			WIREPLUMBER_DEBUG="$WIREPLUMBER_DEBUG" "$@" >"$out" 2>&1 &
	fi
}

: > /tmp/pw.out
: > /tmp/wp.out
start /tmp/pw.out /usr/bin/pipewire
sleep 1
start /dev/null pipewire-pulse
start /tmp/wp.out wireplumber
sleep 8

# The relay is built once the graph settles, and the policy takes the mixer of
# the real sink's device -- but when the relay is built before this card's mixer
# exists it falls back to whatever mixer does exist, and then never revisits it
# because the target has not changed. Nudging the default across two sinks
# rebuilds the relay now that the mixer is there.
if [ "$(ls /proc/asound/card*/id | wc -l)" -gt 1 ]; then
	OTHER_SINK=$(pactl list short sinks | awk '/alsa_output/ && !/snd_dummy/{print $2; exit}')
	if [ -n "$OTHER_SINK" ]; then
		pactl set-default-sink "$OTHER_SINK"
		sleep 1
		pactl set-default-sink maemo_mixer.dummy
		sleep 2
	fi
fi

echo "procs: pw=$(pgrep -x pipewire | wc -l) pulse=$(pgrep -x pipewire-pulse | wc -l) wp=$(pgrep -x wireplumber | wc -l)"
grep -iE "error|could not" /tmp/pw.out | head -3 || true
wpctl status 2>&1 | sed -n '/Sinks:/,/Sources:/p'
