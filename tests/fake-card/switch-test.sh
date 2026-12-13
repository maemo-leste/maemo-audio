#!/bin/bash
# Arm a real alarm on the fake card and change the output device under it.
#
# The alarm-clock plugin of the notification daemon repeats the tone and
# nsv-playback marks it absolute. The device changes stand in for the phone's
# routes -- see README.md for what that does and what it does not reproduce.
#
# Two things are measured: what reaches the card, from the sink's monitor, and
# what the card holds, from the element. The element is the decisive one and is
# sampled continuously; the monitor has to be restarted at each switch because
# the switch destroys the very sink it is recording, so it is measured in
# segments and the gap at a switch is expected.
export XDG_RUNTIME_DIR=/run/user/$(id -u)
cd "$(dirname "$0")"

CARD=$(for c in /proc/asound/card*/id; do
	[ "$(cat "$c" 2>/dev/null)" = Dummy ] && basename "$(dirname "$c")" | sed 's/card//'
done)
if [ -z "$CARD" ]; then
	echo "no fake card -- run start-stack.sh"
	exit 1
fi
NUMID=$(amixer -c "$CARD" controls 2>/dev/null | grep -m1 "name='Master Volume'" | sed 's/numid=\([0-9]*\).*/\1/')

: > /tmp/marks.txt
rm -f /tmp/seg*.wav /tmp/amp.log
pactl set-default-sink maemo_mixer.dummy
./switch.sh Speaker
sleep 2

/home/user/maemo-testrig/pollctl "$CARD" "$NUMID" 20000 > /tmp/amp.log &
POLL=$!
sleep 1

ID=$(./alarm.sh | grep -oE '[0-9]+$')
echo "start $(date +%H:%M:%S) id=$ID" >> /tmp/marks.txt

# One segment per device, recorded from that device's sink.
seg() {
	local file=$1 sink
	sink=$(./switch.sh >/dev/null && pactl list short sinks |
		awk '/snd_dummy/{print $1; exit}')
	tail -1 /tmp/amp.log | awk -v f="$file" '{print "seg", f, $1}' >> /tmp/marks.txt
	pw-record --target "$sink" --rate 48000 --channels 2 "$file" &
	local pid=$!
	sleep "$2"
	kill $pid 2>/dev/null
	wait $pid 2>/dev/null
}

seg /tmp/seg-playing.wav 6
echo "plug-headphones $(date +%H:%M:%S)" >> /tmp/marks.txt
./switch.sh Headphones
seg /tmp/seg-headphones.wav 7
echo "unplug-back-speaker $(date +%H:%M:%S)" >> /tmp/marks.txt
./switch.sh Speaker
seg /tmp/seg-back.wav 6
echo "end $(date +%H:%M:%S)" >> /tmp/marks.txt

./alarm.sh stop "$ID"
kill $POLL 2>/dev/null
wait 2>/dev/null

cat /tmp/marks.txt
echo
python3 level.py /tmp/seg-playing.wav /tmp/seg-headphones.wav /tmp/seg-back.wav /tmp/amp.log /tmp/marks.txt
