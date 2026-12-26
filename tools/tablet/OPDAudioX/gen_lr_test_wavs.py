#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Copyright (c) 2026, OPPO Pad Mini (OPD2515) Native macOS Port contributors.
#
# Generate human-friendly 48 kHz 16-bit stereo Left-only and Right-only bell-chime
# WAV files (opposite channel = exact digital 0) for verifying dual TFA9866 stereo
# separation, 4-way auto-rotation channel swap, and OplusAudioX scene processing.

from __future__ import annotations

import argparse
import math
import pathlib
import struct
import wave


def gen_chime(channel: int, freqs: tuple[float, float, float], seconds: float, out_path: pathlib.Path) -> None:
    sr = 48000
    total_frames = int(sr * seconds)
    buf = bytearray(total_frames * 4)
    for i in range(total_frames):
        t = i / sr
        phase = t % 1.0
        if phase < 0.015:
            env = phase / 0.015
        elif phase < 0.75:
            env = math.exp(-4.5 * (phase - 0.015))
        else:
            env = 0.0
        sig = 0.0
        if env > 0.0:
            sig = (
                0.55 * math.sin(2.0 * math.pi * freqs[0] * t)
                + 0.30 * math.sin(2.0 * math.pi * freqs[1] * t)
                + 0.15 * math.sin(2.0 * math.pi * freqs[2] * t)
            ) * env * 0.35
        sample = max(-32767, min(32767, int(round(sig * 32767.0))))
        if channel == 0:
            struct.pack_into("<hh", buf, i * 4, sample, 0)
        else:
            struct.pack_into("<hh", buf, i * 4, 0, sample)

    out_path.parent.mkdir(parents=True, exist_ok=True)
    with wave.open(str(out_path), "wb") as wf:
        wf.setnchannels(2)
        wf.setsampwidth(2)
        wf.setframerate(sr)
        wf.writeframes(buf)


def main() -> int:
    ap = argparse.ArgumentParser(description="Generate Left-only and Right-only 48 kHz stereo test WAVs")
    ap.add_argument("--out-dir", default=".", help="Destination directory (default: current directory)")
    ap.add_argument("--seconds", type=float, default=30.0, help="Clip duration in seconds (default: 30)")
    args = ap.parse_args()

    out_dir = pathlib.Path(args.out_dir)
    left_wav = out_dir / "左声道测试_LeftOnly.wav"
    right_wav = out_dir / "右声道测试_RightOnly.wav"
    gen_chime(0, (440.0, 659.25, 880.0), args.seconds, left_wav)
    gen_chime(1, (523.25, 659.25, 1046.5), args.seconds, right_wav)
    print(f"Generated:\n  {left_wav}\n  {right_wav}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
