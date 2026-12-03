#!/usr/bin/env python3
"""Makes the sounds for finishing a move on the scale (see SoundScaleFinishTick
and SoundScaleFinished in lc.cfg): scale_finish_tick.wav, a single tick when
the move stops to wait for the scale and as each of its own moves starts, and scale_finished.wav, a double tick at the end.

They're like tick.wav (a 45 ms burst of a full-scale sine wave, 48 kHz mono,
16 bit), so they're as loud from the monitor's speakers, but lower (about
1040 Hz, where tick.wav is about 1390), so they can be told apart from the
ticks of winding Y or Z by hand to a memory slot. Each burst fades in and
out over 1 ms, so it doesn't click.

Run it from this folder: python3 make_scale_finish_sounds.py
"""

import math
import struct
import wave

RATE = 48_000
FREQUENCY = 1040.0
TICK_MS = 45
GAP_MS = 70  # Between the two ticks of the double tick
FADE_MS = 1


def tick():
    n = RATE * TICK_MS // 1000
    fade = RATE * FADE_MS // 1000
    samples = []
    for i in range(n):
        gain = min(1.0, i / fade, (n - 1 - i) / fade)
        samples.append(round(32_767 * gain * math.sin(2 * math.pi * FREQUENCY * i / RATE)))
    return samples


def silence(ms):
    return [0] * (RATE * ms // 1000)


def write(name, samples):
    with wave.open(name, "wb") as w:
        w.setnchannels(1)
        w.setsampwidth(2)
        w.setframerate(RATE)
        w.writeframes(struct.pack(f"<{len(samples)}h", *samples))


write("scale_finish_tick.wav", tick())
write("scale_finished.wav", tick() + silence(GAP_MS) + tick())
