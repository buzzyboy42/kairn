"""Generates an original test music loop for the audio system (streamed music, a radio prop).

An algorithmic piece: plucked arpeggios (Karplus-Strong), a soft pad, a bass line and brushed hats over a
four-chord loop in A minor, 96 bpm, 8 bars. Writes WAV, then FLAC with macOS afconvert.

Needs numpy; Blender's bundled Python has it:
  /Applications/Blender.app/Contents/Resources/<ver>/python/bin/python3.13 tools/audio/make_test_music.py projects/openworld/sounds
"""
import os, subprocess, sys, wave
import numpy as np

SR = 44100
BPM = 96
BEAT = 60 / BPM
BARS = 8
LEN = int(BARS * 4 * BEAT * SR)
rng = np.random.default_rng(7)

def hz(midi): return 440.0 * 2 ** ((midi - 69) / 12)

# A minor, F, C, G (two bars each... one bar each, twice)
CHORDS = [[57, 60, 64], [53, 57, 60], [48, 52, 55], [55, 59, 62]] * 2

def pluck(f, dur, bright=0.5):
    n = int(dur * SR); p = max(2, int(SR / f))
    buf = rng.uniform(-1, 1, p) * bright + rng.uniform(-1, 1, p) * (1 - bright) * 0.3
    out = np.zeros(n)
    for i in range(n):
        out[i] = buf[i % p]
        buf[i % p] = 0.5 * (buf[i % p] + buf[(i + 1) % p]) * 0.996
    return out

def onepole(x, fc):
    a = 1 - np.exp(-2 * np.pi * fc / SR); y = np.zeros_like(x); s = 0.0
    for i in range(len(x)):
        s += a * (x[i] - s); y[i] = s
    return y

L = np.zeros(LEN); R = np.zeros(LEN)
def add(sig, start, pan, gain):
    s = int(start * SR); e = min(LEN, s + len(sig)); seg = sig[:e - s] * gain
    L[s:e] += seg * np.sqrt(1 - pan) ; R[s:e] += seg * np.sqrt(pan)

t = np.arange(LEN) / SR
for bar, chord in enumerate(CHORDS):
    t0 = bar * 4 * BEAT
    # arpeggio: eighth notes up and down the chord, an octave up
    notes = [chord[0] + 12, chord[1] + 12, chord[2] + 12, chord[1] + 24, chord[2] + 12, chord[1] + 12, chord[0] + 24, chord[2] + 12]
    for k, m in enumerate(notes):
        add(pluck(hz(m), 1.2, 0.6), t0 + k * BEAT / 2, 0.15 + 0.7 * (k % 2), 0.26)
    # bass: root on 1 and 3
    for b in (0, 2):
        n = int(1.8 * BEAT * SR); tt = np.arange(n) / SR
        f = hz(chord[0] - 12)
        bass = (np.sin(2 * np.pi * f * tt) + 0.3 * np.sin(4 * np.pi * f * tt)) * np.exp(-tt * 1.5) * np.minimum(1, tt * 200)
        add(bass, t0 + b * BEAT, 0.5, 0.16)
    # pad: detuned saws, low passed, swelling over the bar
    n = int(4 * BEAT * SR); tt = np.arange(n) / SR; pad = np.zeros(n)
    for m in chord:
        for d in (-0.08, 0.08):
            f = hz(m) * 2 ** (d / 12)
            pad += 2 * ((tt * f) % 1) - 1
    pad = onepole(pad, 900) * np.sin(np.pi * tt / (4 * BEAT)) ** 0.7
    add(pad, t0, 0.5, 0.05)
    # brushed hats on the off beats
    for k in range(8):
        n = int(0.08 * SR); tt = np.arange(n) / SR
        hat = rng.uniform(-1, 1, n); hat = hat - onepole(hat, 6000); hat *= np.exp(-tt * 60)
        add(hat, t0 + k * BEAT / 2 + BEAT / 4, 0.65, 0.08 if k % 2 else 0.05)

mix = np.stack([L, R], 1)
mix /= np.abs(mix).max() / 0.8
out = sys.argv[1] if len(sys.argv) > 1 else "."
os.makedirs(out, exist_ok=True)
wav = os.path.join(out, "test_music.wav")
with wave.open(wav, "wb") as w:
    w.setnchannels(2); w.setsampwidth(2); w.setframerate(SR)
    w.writeframes((mix * 32767).astype(np.int16).tobytes())
flac = os.path.join(out, "test_music.flac")
subprocess.run(["afconvert", "-f", "flac", "-d", "flac", wav, flac], check=True)
os.remove(wav)
print(f"wrote {flac} ({os.path.getsize(flac) / 1e6:.1f} MB, {LEN / SR:.1f} s)")
