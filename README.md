# Bad Apple for the HiBy R1

Video: https://youtu.be/hDhHqV29q3o?si=C8X3hpejEqv1a2zQ

Plays the Bad Apple video (or any clip packed with `pack.py`) with sound
on the HiBy R1 (Ingenic X1600E, 480x800 display) running the
[Bidhata Menu firmware](https://github.com/freakmonk/Hiby-r1-pro).

## Files

| File | Purpose |
| --- | --- |
| `badapple_r1` | **prebuilt player binary** — static MIPS32, ready to run |
| `badapple_r1.c` | player source (no external libraries) |
| `Makefile` | cross build |
| `run.sh` | launcher for the player (Bidhata menu) |
| `pack.py` | video converter: mp4 → `.vid` + `.pcm` |
| `badapple.mp4` | the original clip, input for `pack.py` |

## Get the player

### Option 1: download the prebuilt binary (recommended)

`badapple_r1` in this repository is already compiled — no toolchain
needed. Download it directly:

**[badapple_r1 (raw)](https://github.com/LomolinoK/badapple_hibyr1/raw/main/badapple_r1)**
### Option 2: build from source

Use the Bootlin mips32el glibc toolchain, release **2024.05-1**.

```
wget https://toolchains.bootlin.com/downloads/releases/toolchains/mips32el/tarballs/mips32el--glibc--stable-2024.05-1.tar.xz
tar -xf mips32el--glibc--stable-2024.05-1.tar.xz
make TOOLCHAIN_DIR=./mips32el--glibc--stable-2024.05-1/
```

The result is the same `badapple_r1` — a static MIPS32 binary, ~830 KB,
no runtime dependencies.

## Prepare the video

Requires `python3`, `ffmpeg` in PATH and `numpy`. The original
`badapple.mp4` is included in the repository.

```
python3 pack.py badapple.mp4 badapple
```

This produces `badapple.vid` (1-bit RLE video) and `badapple.pcm`
(raw s16le stereo audio). Useful options:

```
--fps 30        # frame rate (default 30, native for Bad Apple)
--dither        # Bayer dithering instead of a plain black/white threshold
--sr 48000      # audio rate (default 48000)
--mono          # mono audio
```

## Install on the player

Copy four files to this folder on the SD card:

```
Apps/badapple/run.sh
Apps/badapple/badapple_r1
Apps/badapple/badapple.vid
Apps/badapple/badapple.pcm
```

Open the `badapple` entry in the Bidhata menu — the clip plays and the
menu comes back afterwards.

## Volume

Edit `HWVOL` at the top of `run.sh` (no rebuild needed). 100 = maximum,
each unit is about 1.3 dB. Leave `VOLUME` at 100 and use `HWVOL` to make
it quieter.

| HWVOL | 90 | 80 | 70 | 60 | 55 | 50 | 40 | 30 |
| --- | --- | --- | --- | --- | --- | --- | --- | --- |
| level | ~-13 dB | ~-25 | ~-38 | ~-51 | ~-57 | ~-64 | ~-76 | ~-89 |

## If something goes wrong

- The log of the last run is in `Apps/badapple/badapple.log`.
- `./badapple_r1 clip.vid --selftest` validates a `.vid` file.
- `./badapple_r1 --help` lists all options.

AI-assisted code generated, reviewed by meat humans
