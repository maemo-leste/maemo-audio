#!/bin/bash
# Switch the fake card to one of its output devices.
#
#   ./switch.sh Speaker | Headphones | Earpiece
#   ./switch.sh              (no argument: show what is available and current)
#
# The devices are separate profiles on this card -- ACP turns devices that share
# a PCM into one profile each -- so this is a profile switch, not a route
# switch. The sink is destroyed and built again under the new device name, which
# is the sequence the phone produces when a route changes.
export XDG_RUNTIME_DIR=/run/user/$(id -u)

DEV=$(pw-dump | python3 -c "
import json,sys
for o in json.load(sys.stdin):
    p=o.get('info',{}).get('props',{})
    if p.get('alsa.card_name')=='Dummy': print(o['id'])
" | head -1)

if [ -z "$DEV" ]; then
	echo "no fake card: sudo modprobe snd_dummy pcm_devs=3 fake_volume=1"
	exit 1
fi

# Profile list: index -> name. The names carry the devices, e.g. "HiFi (Mic, Speaker)".
LIST=$(pw-cli enum-params "$DEV" 8 2>/dev/null | python3 -c "
import re,sys
txt = sys.stdin.read()
for b in re.split(r'\n  Object: size', txt)[1:]:
    idx = re.search(r'Profile:index.*?Int (-?\d+)', b, re.S)
    name = re.search(r'Profile:name.*?String \"([^\"]*)\"', b, re.S)
    if idx and name: print(idx.group(1), name.group(1))
")

if [ $# -eq 0 ]; then
	echo "fake card is device $DEV"
	echo "current: $(pw-cli enum-params "$DEV" 9 2>/dev/null | grep -A1 'Profile:name' | grep -oE '\"[^\"]*\"' | head -1)"
	echo "available:"
	echo "$LIST" | sed 's/^/  /'
	exit 0
fi

WANT="$1"
IDX=$(echo "$LIST" | awk -v w="$WANT" 'index($0, w)' | head -1 | cut -d' ' -f1)
if [ -z "$IDX" ]; then
	echo "no profile with device '$WANT'; try: $(echo "$LIST" | cut -d' ' -f2- | tr '\n' ' ')"
	exit 1
fi

pw-cli set-param "$DEV" 9 "{\"index\": $IDX}" >/dev/null 2>&1 || {
	echo "switch to $WANT failed"
	exit 1
}
echo "switched to $(echo "$LIST" | awk -v w="$WANT" 'index($0, w)' | head -1 | cut -d' ' -f2-) (profile $IDX)"
