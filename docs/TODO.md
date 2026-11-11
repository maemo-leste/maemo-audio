# Open items

The voice call path has been walked end to end and looks right. What follows
is what has not been exercised since the per-output rewrite, in the order I
would take it.

## A second card

The per-card adoption, the per-state codec arm and the substituted absolute
element all exist for this case and none of it has ever run with a second
playable card: Bluetooth, HDMI, a USB dock. What to watch for is a stream
that takes the absolute claim on one card while the other is the announced
output, and a codec thread that belongs to the wrong output.

## A stream destroyed while it is running

The absolute claim has to come down with the stream that raised it, or the
codec sits at MAX until some other stream's release corrects it. The port
release hands the module a NULL association, which is the right shape, but
the case has not been proved end to end.

## A longer cold-start soak

The session item race was ours, a `-ENOTSUP` answer to a param the factory
declared readable, and six restarts came out clean after the fix. The bug
used to show up within four, so twenty is the number I would trust.

## The slider during startup

Fast clicks while the stack is still coming up. This is the case the
per-state arm was partly written for and it has not been run since.

## Does the published word need the absolute bit at all

Two sources claim "an absolute stream is playing", the `abs_active` bit in
the published word, computed by the module from the running flags of streams
marked absolute, and the mixer's own `abs_data`, which says absolute samples
were in this cycle. The gate currently treats the samples as the trigger for
the raise and the word as the trigger for the release.

The comment at the gate justifies the samples by saying a raise armed a cycle
late would arrive after the click, and that is false, the ALSA buffer and the
DMA period put the graph a buffer-depth ahead of the speaker, which is what
the `behind` and `clock.delay` arithmetic exists to express, so a cycle of
slack is absorbed by design. The narrower and defensible reason is that the
word's arrival is bounded by nothing, it travels through the control loop, a
metadata write and a node info event, while the samples arrive in the cycle
they describe.

Worth checking, once the Bluetooth arming is understood: whether the word
still needs the absolute bit, or whether the release can be driven from the
same per-output fact that already knows the window is open, leaving the word
carrying only the gain and the generation. If the bit goes, `abs_peers` and
the running-count in `duck_publish()` should be re-examined with it rather
than left behind.

**Answered on the phone, and the bit stays.** Driving the duck from the
mixer's own latch instead was tried and reverted: the mix handles carrying
the music never saw the latch open, the click's own ports were marked and
the raise was armed, yet no music port changed gain during the window. The
instances that would need the mixer's fact are not the instances receiving
it. Two things did come of it, the release edge still needs the word because
"the samples stopped" is not "the stretch ended", a burst of clicks has
silent cycles between them, and the direction of an armed edge must come
from the samples as much as the trigger does, because a cycle carrying
absolute samples with the bit already cleared armed a release and left the
codec at the bottom while the click played through it.
