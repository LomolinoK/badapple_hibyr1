#!/usr/bin/env python3
"""
pack.py — convert a video (Bad Apple or anything else) for the HiBy R1
(Ingenic X1600E) badapple_r1 player.

What it does:
  1. Video: mp4/avi/... -> frames, scaled to 480x360 (4:3), 1 bit per
     pixel, compressed with a packbits-like RLE (per row, 0x00 escape
     byte for long runs).
  2. Audio: -> raw 16-bit little-endian PCM, stereo, 48000 Hz
     (configurable). If the source has no audio track, a warning is
     printed and no .pcm is written (the player will continue silent).
  3. Writes <prefix>.vid (v2 format: header + index + RLE frames) and
     <prefix>.pcm next to it.

.vid v2 format:
  bytes 0..3    magic "V2D\\0"
  bytes 4..7    width  (uint32 LE)
  bytes 8..11   height (uint32 LE)
  bytes 12..15  fps    (uint32 LE)
  bytes 16..19  frames (uint32 LE)
  bytes 20..    (frames+1) frame offsets (uint32 LE, from file start);
                offset[i] is the start of frame i's RLE block,
                offset[frames] is the end of the last one
  then the frames, back to back. Each frame is a chain of RLE packets
  covering the whole frame:
     [count][value]  count=1..255, value is a bitmask byte (1=white)
     long run:       [0x00][n_hi][n_lo][value]  (up to 65535 bytes)
  A frame always decodes to exactly height*stride bytes
  (stride = (w+7)/8). (The index-less v1 format is still read by the
  player, but starts slower.)

Requires: python3 + ffmpeg in PATH + numpy (for dithering).

Usage:
  python3 pack.py input.mp4 out_prefix [--fps 30] [--width 480] [--height 360]
                  [--sr 48000] [--mono] [--thresh 128] [--dither] [--no-verify]
"""
import argparse
import os
import struct
import subprocess
import sys

import numpy as np

MAGIC_V2 = b"V2D\x00"


def rle_encode_row(row_bytes):
    """RLE-encode one row (stride bytes), row_bytes non-empty.
    Packets: [count][value], count 1..255; long: [0x00][hi][lo][value]."""
    out = bytearray()
    n = len(row_bytes)
    i = 0
    while i < n:
        v = row_bytes[i]
        j = i + 1
        while j < n and row_bytes[j] == v and (j - i) < 65535:
            j += 1
        run = j - i
        while run > 0:
            if run >= 256:
                chunk = min(run, 65535)
                out += bytes((0x00, (chunk >> 8) & 0xFF, chunk & 0xFF, v))
                run -= chunk
            else:
                out += bytes((run & 0xFF, v))
                run = 0
        i = j
    return bytes(out)


def rle_decode_row(buf, pos, stride):
    """Decoder for the round-trip check. Returns (bytes, new_pos)."""
    out = bytearray()
    while len(out) < stride:
        c = buf[pos]; pos += 1
        if c == 0x00:
            hi = buf[pos]; lo = buf[pos + 1]; pos += 2
            cnt = (hi << 8) | lo
            v = buf[pos]; pos += 1
            out += bytes([v]) * cnt
        else:
            v = buf[pos]; pos += 1
            out += bytes([v]) * c
    if len(out) != stride:
        raise ValueError("row overflow while decoding")
    return bytes(out), pos


def load_frames(args):
    """Read frames through an ffmpeg rawvideo pipe; returns (H, W) uint8 gray."""
    vf = f"scale={args.width}:{args.height}:flags=bicubic,format=gray"
    cmd = [
        "ffmpeg", "-hide_banner", "-loglevel", "error",
        "-i", args.input,
        "-vf", vf,
        "-pix_fmt", "gray", "-f", "rawvideo", "-",
    ]
    proc = subprocess.Popen(cmd, stdout=subprocess.PIPE)
    fw, fh = args.width, args.height
    frames = []
    nw = fw * fh
    while True:
        buf = proc.stdout.read(nw)
        if not buf or len(buf) < nw:
            break
        frames.append(np.frombuffer(buf, dtype=np.uint8).reshape(fh, fw))
    proc.stdout.close()
    rc = proc.wait()
    if rc != 0 and not frames:
        raise RuntimeError(f"ffmpeg exited with {rc}")
    return frames


def frames_to_bitmaps(frames, thresh=128, dither=False):
    """(H, W) gray frames -> (H, stride) uint8, 1bpp MSB first, 1=white."""
    bitmaps = []
    for fr in frames:
        if dither:
            b = np.array(
                [[15, 135, 45, 165], [195, 75, 225, 105],
                 [60, 180, 30, 150], [240, 120, 210, 90]],
                dtype=np.float32,
            ) * (1.0 / 255.0)
            th, tw = b.shape
            bayer = np.tile(b, (fr.shape[0] // th + 1, fr.shape[1] // tw + 1))[: fr.shape[0], : fr.shape[1]]
            mask = (fr.astype(np.float32) / 255.0) > bayer
        else:
            mask = fr > thresh
        bits = np.packbits(mask, axis=1)  # MSB first
        bitmaps.append(bits)
    return bitmaps


def build_vid(bitmaps, w, h, fps, path):
    """Write the .vid v2 (header + index + RLE frames).
    Returns the number of RLE data bytes."""
    n = len(bitmaps)
    offsets = [20 + 4 * (n + 1)]          # start of the first frame
    chunks = []
    for bits in bitmaps:
        enc = bytearray()
        for row in bits:
            enc += rle_encode_row(row.tobytes())
        chunks.append(bytes(enc))
        offsets.append(offsets[-1] + len(enc))
    with open(path, "wb") as f:
        f.write(MAGIC_V2)
        f.write(struct.pack("<IIII", w, h, fps, n))
        f.write(struct.pack("<%dI" % (n + 1), *offsets))
        for c in chunks:
            f.write(c)
    return offsets[-1] - offsets[0]


def build_pcm(args, outpath):
    """Audio -> raw s16le PCM, stereo (or mono), at the given rate.
    Returns True if the file was created (an audio track existed)."""
    ac = "1" if args.mono else "2"
    cmd = [
        "ffmpeg", "-hide_banner", "-loglevel", "error",
        "-i", args.input,
        "-vn",
        "-ar", str(args.sr),
        "-ac", ac,
        "-f", "s16le",
        "-c:a", "pcm_s16le",
        "-y", outpath,
    ]
    # ffmpeg exit 234/1 with "does not contain any stream" = no audio
    r = subprocess.run(cmd, capture_output=True, text=True)
    if r.returncode != 0:
        err = (r.stderr or "").strip().splitlines()
        tail = err[-1] if err else ""
        if "any stream" in (r.stderr or "") or "Output file" in tail:
            print("[pack] warning: the source has no audio track —")
            print("[pack]   no .pcm written, the player will continue "
                  "without sound")
            return False
        raise RuntimeError(f"ffmpeg (audio): {tail}")
    return True


def verify_roundtrip(path, bitmaps, w, h, fps):
    """Read the .vid v2 back and compare every frame byte-for-byte."""
    with open(path, "rb") as f:
        data = f.read()
    assert data[:4] == MAGIC_V2, "magic v2"
    W, H, FPS, N = struct.unpack_from("<IIII", data, 4)
    assert (W, H, FPS, N) == (w, h, fps, len(bitmaps)), (W, H, FPS, N)
    offs = struct.unpack_from("<%dI" % (N + 1), data, 20)
    stride = (w + 7) // 8
    for i, bits in enumerate(bitmaps):
        flat = bits.tobytes()
        dec = bytearray()
        pos = offs[i]
        for _ in range(h):
            row_bytes, pos = rle_decode_row(data, pos, stride)
            dec += row_bytes
        if bytes(dec) != flat:
            for k, (a, b) in enumerate(zip(dec, flat)):
                if a != b:
                    print(f"    frame {i}: first diff at byte {k}")
                    break
            raise AssertionError(f"frame {i}: roundtrip mismatch")
        assert pos == offs[i + 1], f"frame {i}: index does not match RLE"
    return True


def main():
    ap = argparse.ArgumentParser(description="Bad Apple packer for the HiBy R1")
    ap.add_argument("input", help="source video (mp4/avi/mkv...)")
    ap.add_argument("prefix", help="output file prefix: <prefix>.vid + <prefix>.pcm")
    ap.add_argument("--fps", type=int, default=30, help="fps (default 30, native for Bad Apple)")
    ap.add_argument("--sr", type=int, default=48000,
                    help="audio sample rate, Hz (default 48000, the native "
                         "rate of the X1600E codec; 44100 also works — "
                         "the player resamples)")
    ap.add_argument("--mono", action="store_true", help="mono audio instead of stereo")
    ap.add_argument("--width", type=int, default=480, help="frame width (default 480)")
    ap.add_argument("--height", type=int, default=360, help="frame height (default 360 = 4:3)")
    ap.add_argument("--thresh", type=int, default=128, help="black/white threshold (default 128)")
    ap.add_argument("--dither", action="store_true", help="4x4 Bayer dithering instead of a threshold")
    ap.add_argument("--no-verify", action="store_true", help="skip the round-trip check")
    args = ap.parse_args()

    print(f"[pack] input: {args.input}")
    if not os.path.exists(args.input):
        sys.exit(f"no such file: {args.input}")

    print(f"[pack] reading frames {args.width}x{args.height} ...")
    frames = load_frames(args)
    if not frames:
        sys.exit("no frames read")
    print(f"[pack] frames: {len(frames)}")
    if len(frames) < args.fps * 2:
        print(f"[pack] note: less than 2 seconds of material ({len(frames)} frames)")

    print("[pack] binarizing (1 bit per pixel) ...")
    bitmaps = frames_to_bitmaps(frames, thresh=args.thresh, dither=args.dither)
    del frames

    vid_path = args.prefix + ".vid"
    pcm_path = args.prefix + ".pcm"
    print(f"[pack] RLE compression, writing {vid_path} (v2 format, indexed) ...")
    rle_bytes = build_vid(bitmaps, args.width, args.height, args.fps, vid_path)
    print(f"[pack] .vid done: {os.path.getsize(vid_path)} bytes "
          f"({rle_bytes} bytes of RLE data)")

    if args.no_verify:
        print("[pack] round-trip check skipped")
    else:
        print("[pack] round-trip check (decoding and comparing frame by frame) ...")
        verify_roundtrip(vid_path, bitmaps, args.width, args.height, args.fps)
        print(f"[pack] round-trip OK: all {len(bitmaps)} frames match")

    print(f"[pack] extracting audio -> {pcm_path} ...")
    if build_pcm(args, pcm_path):
        sz = os.path.getsize(pcm_path)
        sec = sz / (args.sr * 2 * (1 if args.mono else 2))
        print(f"[pack] .pcm done: {sz} bytes = {sec:.2f} s")
        print("[pack] all done. Copy both files to the SD card: "
              f"{os.path.basename(vid_path)} + {os.path.basename(pcm_path)}")
    else:
        print(f"[pack] all done. Copy to the SD card: "
              f"{os.path.basename(vid_path)} (no sound)")


if __name__ == "__main__":
    main()
