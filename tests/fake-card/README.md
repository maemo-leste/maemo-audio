# A fake ALSA card, so route changes can be tested without the phone

`snd-dummy` plus a UCM config gives the VM a second sound card with a real
mixer element and several output devices, which is enough to drive the module
through a device change while an absolutely played stream is running.

## Set up

    sudo modprobe snd_dummy pcm_devs=3 fake_volume=1
    sudo cp Dummy/*.conf /usr/share/alsa/ucm2/Dummy/

The card must not be card 0. ACP refuses the use cases of card 0 and falls back
to a generic profile, so the module never binds a control; with the card at
index 1 everything is normal. If another card is attached first, load this one
with `index=1`.

`fake_volume=1` is what gives the card a `Master Volume` element, an integer
control from -50 to 100 with a dB scale, and that element is what the module
binds as the codec. The card shows up as `alsa_card.platform-snd_dummy.0`, and
the module gives it a mixer of its own, `maemo_mixer.dummy`.

The three output devices -- Speaker, Headphones, Earpiece -- share one PCM and
one volume element, exactly like the phone. ACP turns devices that cannot be
live at the same time into one profile each, so the card ends up with

    HiFi (Mic, Speaker)   HiFi (Headphones, Mic)   HiFi (Earpiece, Mic)

and moving between them destroys the sink and builds it again under the new
device name. That is the sequence that loses a codec edge on the phone, and
profiles stand in for the phone's routes.

Announced element, same shape as the phone's `HiFi,0`:

    codec control: 'Master,0' on 'hw:1', range -50..100

## Running the switch

    ./switch-test.sh

It arms a real alarm through the notification daemon's own alarm plugin and
moves Speaker -> Headphones -> Speaker under it, leaving the marks in
`/tmp/marks.txt` to line up against the log.

    ./alarm.sh /home/user/maemo-testrig/fixtures/long.wav        arm an alarm, prints its id
    ./alarm.sh stop ID              stop it
    ./switch.sh                     show the devices and the current one
    ./switch.sh Headphones          switch to one

`alarm.sh` sends the notification the alarm dialog plugin sends -- category
`alarm-event`, `alarm-type` clock, `sound-file` -- so the alarm-clock plugin
repeats the tone and nsv-playback marks the stream absolute. That is the stream
the phone plays; a plain test player is not.

Use one card only. With a second card present the policy builds its relay
against whichever mixer exists when the graph settles, and it does not revisit
it, so the stream's mixer can end up with no sink at all (no format, no cycles,
no edges). start-stack.sh nudges the default sink to force a rebuild, but the
single-card case is the reliable one.

Nothing else has to be taken out of service as long as the fake card is the
only card. With another card present, do `pw-cli set-param <device> 9
'{"index": 0}'` on it first, or the mixer is moved onto it in the moment the
fake card's sink is being rebuilt and becomes a foreign one.

Run PipeWire with `PIPEWIRE_DEBUG=4`. At 3 the codec lines are not printed, and
a run that looks like it never raised the codec did raise it.

## What the rig does reproduce

The whole mechanical sequence, and it is the phone's:

    sink 'alsa_output.platform-snd_dummy.0.HiFi__Speaker__sink' went away
    the sink for maemo_mixer.dummy is gone; retiring its mixer
    route announced: sink=83 device=55 devidx=5 ...
    adopted 0.0631 from 'alsa_output.platform-snd_dummy.0.HiFi__Headphones__sink'

Whether the mixer survives that, and whether the level gets re-stated after it,
shows up here the same way it does on the phone.

Watch for `codec raise -> 1.0000 armed` after each device change, and for the
element in the level table staying at 0 dB. That is the whole point of the run.
The monitor is recorded in one segment per device, because the switch destroys
the sink a continuous monitor would be recording.

## What it does not reproduce

The failure. On the VM the stream goes idle when the sink is destroyed and
running again when the replacement appears, and the running edge produces a
fresh absolute cycle, so a raise is armed after the switch even with nothing
changed:

    15.005 sink gone; retiring its mixer
    15.019 stream alarm-test idle      gate down
    15.053 route announced, adopted
    15.088 stream alarm-test running   gate up
    15.090 codec raise -> 1.0000 armed for +70.841 ms

On the phone the stream did not come back: it stayed idle while the alarm went
on playing, so there was no absolute cycle, no raise, and nothing to arm. The
rig cannot show that until something pauses a stream the way the phone does and
leaves it audible -- which is the thing worth finding, because it is the
difference between the two behaviours.

## Traps found on the way

- `snd-dummy` will not open most of its own PCM devices with interleaved access:
  with `pcm_devs=6`, only 0 and 2 opened. `plughw` opens everything but ACP then
  drops the use case entirely, so the PCMs have to stay `hw:` and there are only
  as many outputs as there are openable devices.
- Devices that name the same PCM are merged by ACP into one route. Giving them
  separate PCMs produces separate routes but one profile each with a single
  output, which is a different test -- and one where switching the route does
  nothing at all, because each device is already its own node.
- `wpctl set-route` fails on this card with "Property 'card.profile.device' not
  found". `pw-cli set-param <device> 9 '{"index": N}'` is the way in.
- Do not write marks into the daemon's log file. PipeWire holds the fd at its own
  offset and overwrites them; keep marks in a separate file.
