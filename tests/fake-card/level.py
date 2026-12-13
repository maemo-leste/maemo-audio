#!/usr/bin/env python3
"""What would be audible, from what reaches the card and what the card holds.

The capture is the sink's monitor: the mixer's output after the software gain and
before the device. The control timeline is the element the module writes. The
product of the two is the level at the speaker, which is the only number that
says what a person would hear -- neither the log nor the control alone says it.

Usage: level.py SEGMENT.wav... AMP_LOG MARKS

The segments are recorded one per device, because a switch destroys the sink the
monitor is recording; the gap at a switch is expected. Each segment's start is
noted in MARKS against the control log's own clock, so the control values are
matched to it rather than assumed.

The control log is pollctl output: "<monotonic us>  +<delta>  value <n>", the
first line carrying the start.
"""
import array, math, sys, wave

WIN_MS = 250
STEP_DB = 0.30
MIN_DB = -45.0
MIN_VALUE = -50

amp_path, marks_path = sys.argv[-2], sys.argv[-1]
segments = sys.argv[1:-2]

ctl = []
for line in open(amp_path):
	line = line.strip()
	if line.startswith('#'):
		continue
	parts = line.split()
	if len(parts) >= 4:
		ctl.append((int(parts[0]), int(parts[3])))

starts = []
for line in open(marks_path):
	parts = line.split()
	if len(parts) == 3 and parts[0] == 'seg':
		starts.append((parts[1], int(parts[2])))

def amp_at(t_us):
	v = MIN_VALUE
	for at, val in ctl:
		if at > t_us:
			break
		v = val
	db = (v - MIN_VALUE) * STEP_DB + MIN_DB
	return v, 10.0 ** (db / 20.0)

print("%-22s %9s %9s %9s %9s" % ("segment t(s)", "monitor", "element", "audible", "element"))
print("%-22s %9s %9s %9s %9s" % ("", "dBFS", "dB", "dBFS", "range"))

for seg_path, seg_start in starts:
	w = wave.open(seg_path)
	sr, ch = w.getframerate(), w.getnchannels()
	a = array.array('h')
	a.frombytes(w.readframes(w.getnframes()))
	frames = len(a) // ch
	win = sr * WIN_MS // 1000
	lo = hi = None
	for i in range(0, frames - win, win):
		seg = a[i * ch:(i + win) * ch]
		r = (sum(x * x for x in seg) / len(seg)) ** 0.5
		db = 20 * math.log10(r / 32768.0) if r > 1 else -120.0
		v, amp = amp_at(seg_start + int(i * 1e6 / sr))
		edb = (v - MIN_VALUE) * STEP_DB + MIN_DB
		lo = edb if lo is None else min(lo, edb)
		hi = edb if hi is None else max(hi, edb)
		print("%-22s %9.1f %9.1f %9.1f" % ("%s %.2f" % (seg_path.split('/')[-1], i / sr),
				db, edb, db + 20 * math.log10(amp)))
	print("%-22s %9s %9s %9s %6.1f .. %.1f" % ("", "", "", "", lo, hi))
