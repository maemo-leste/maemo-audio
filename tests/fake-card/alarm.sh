#!/bin/bash
# Arm an alarm on the VM the way the phone arms one, without alarmd or the
# systemui: the alarm dialog plugin's notification, sent straight at the
# notification daemon.
#
#   ./alarm.sh [FILE]     arm it with FILE (default /tmp/long.wav), print the id
#   ./alarm.sh stop ID    close it
#
# The category and the alarm-type hint pick the alarm-clock plugin, which
# repeats the file until the notification is closed and ramps the volume, and
# nsv-playback marks the stream absolute. That is the stream the phone plays, so
# this is the one worth testing against -- not a plain player.
export XDG_RUNTIME_DIR=/run/user/$(id -u)

if [ "$1" = "stop" ]; then
	if [ -z "$2" ]; then
		echo "usage: $0 stop ID"
		exit 1
	fi
	dbus-send --session --print-reply --dest=org.freedesktop.Notifications \
		/org/freedesktop/Notifications \
		org.freedesktop.Notifications.CloseNotification "uint32:$2" >/dev/null 2>&1
	echo "closed $2"
	exit 0
fi

SOUND=${1:-/home/user/maemo-testrig/fixtures/long.wav}
if [ ! -f "$SOUND" ]; then
	echo "no such file: $SOUND"
	exit 1
fi

ID=$(notify-send -p -t 60000 -c alarm-event \
	-h string:alarm-type:clock \
	-h int:volume:100 \
	-h string:sound-file:"$SOUND" \
	-h string:vibra:PatternIncomingCall \
	"alarm" "alarm") || { echo "could not arm"; exit 1; }

echo "$ID" > /tmp/alarm.id
echo "armed as $ID with $SOUND; stop with: $0 stop $ID"
