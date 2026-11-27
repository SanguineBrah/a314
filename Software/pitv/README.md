# PiTV

PiTV shows video from the Raspberry Pi on the Amiga, in HAM6 (4096
colours), with the Pi doing all of the decoding. The goal is live digital
TV (DVB-T) from an RTL2832U USB stick, with its sound through PiAudio.

**Work in progress.** What works so far: the Amiga side, the transfer and
the HAM6 conversion, with a moving test pattern as the source. The tuner,
the sound and the Workbench front end are still to come.

## How it works

- `PiTV` on the Amiga opens a 320x256 (PAL) or 320x200 (NTSC) HAM6
  screen whose two sets of bitplanes are in A314 memory. On the vertical
  blank it asks the Pi to fill the set that isn't on show, and shows it
  with that frame's 16 colours once the Pi has written it. The Amiga does
  no decoding at all.
- The `pitv` service on the Pi gets RGB frames, has `pitvham` turn them
  into HAM6, and writes each frame straight into PiTV's memory. Frames the
  Amiga has no time for are left out, so the picture stays current.
- `pitvham` chooses 16 colours for each frame (median cut, with colour 0
  black for the border), then gives each pixel the nearest of those
  colours or of the three HAM changes of red, green or blue, carrying the
  error on to the next pixel.

A HAM6 frame is 61,440 bytes. On an A500 with a 68030 accelerator, 25
frames a second (a new frame every second vertical blank, as broadcasts
have) came through: about 1.5 MB/s.

## Requirements

- The trapdoor version of A314, with its memory as chip memory (as for
  VideoPlayer).
- Kickstart 1.3 or later, any chipset (HAM6 is in all of them).

## Using PiTV

From a shell:

```
PiTV [EVERY <n>]
```

`EVERY` is how often a new frame is shown, in vertical blanks: 2 is 25
frames a second on PAL, 4 (the default) is 12.5. Esc or Ctrl-C quits.

## Updating an existing installation

If `install-pi.sh` was run before PiTV existed, install the service and
build `pitvham` on the Pi:

```
sudo install pitv/pitv.py /opt/a314
sudo cc -O2 -o /opt/a314/pitvham pitv/pitvham.c -lm
```

then add this line to `/etc/opt/a314/a314d.conf` and restart a314d (`sudo
systemctl restart a314d`):

```
pitv		/opt/a314/venv/bin/python3	/opt/a314/pitv.py
```
