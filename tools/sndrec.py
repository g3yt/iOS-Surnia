#!/usr/bin/env python3
"""Reads /private/var/surnia-sound.raw (kext/msmaudio/sndrec.c, `make SNDREC=1`).

    sndrec.py surnia-sound.raw OUT.wav

OUT.wav is what the speaker's DMA was given; the text says where in the ring iOS
wrote in each 20 ms round, in frames ahead of the DMA (negative: behind it)."""
import struct
import sys
import wave

RING, PIECE = 16384, 64
HEAD, LINE = struct.Struct("<4I"), struct.Struct("<4I8I")


def parse(data):
    magic, rate, nframes, nlines = HEAD.unpack_from(data, 0)
    if magic != 0x31444E53:
        raise SystemExit("not a sound recording")
    end = HEAD.size + nframes * 4
    if len(data) < end + nlines * LINE.size:
        raise SystemExit("the recording is cut short")
    return rate, data[HEAD.size:end], [LINE.unpack_from(data, end + i * LINE.size) for i in range(nlines)]


def spans(words, pos):
    """The written pieces as (first, last) frames relative to the DMA's position."""
    n = RING // PIECE
    hit = [b for b in range(n) if words[b // 32] >> (b % 32) & 1]
    rel = sorted((b * PIECE - pos + RING // 2) % RING - RING // 2 for b in hit)
    out = []
    for r in rel:
        if out and r - out[-1][1] <= PIECE:
            out[-1][1] = r + PIECE
        else:
            out.append([r, r + PIECE])
    return out


def silences(pcm, rate):
    """Runs of all-zero frames between sounds, as (start ms, length in frames)."""
    out, start, heard = [], None, False
    for i in range(len(pcm) // 4):
        if pcm[4 * i:4 * i + 4] == b"\0\0\0\0":
            if start is None:
                start = i
        else:
            if heard and start is not None and i - start >= 16:
                out.append((start * 1000 // rate, i - start))
            start, heard = None, True
    return out


def main():
    rate, pcm, lines = parse(open(sys.argv[1], "rb").read())
    with wave.open(sys.argv[2], "wb") as w:
        w.setnchannels(2)
        w.setsampwidth(2)
        w.setframerate(rate)
        w.writeframes(pcm)
    print(f"{len(pcm) // 4} frames, {len(lines)} rounds")
    for ms, pos, gen, at, *words in lines:
        print(f"{ms:9} ms io {gen} dma {pos:5} rec {at:7}: "
              + (", ".join(f"{a:+}..{b:+}" for a, b in spans(words, pos)) or "-"))
    gaps = silences(pcm, rate)
    print(f"{len(gaps)} silences inside sound:", ", ".join(f"{t} ms: {n}" for t, n in gaps[:60]))


if __name__ == "__main__":
    main()
