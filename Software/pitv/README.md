# PiTV

PiTV plays films and TV from a [Jellyfin](https://jellyfin.org) server on
the Amiga, in HAM6 (4096 colours) at up to 25 frames a second (30 on an
NTSC Amiga), with the sound through PiAudio. The Raspberry Pi does all of the work: it gets
the video from the server, decodes it and turns each frame into HAM6.

## How it works

- The Jellyfin server transcodes the item to a small H.264 stream, which
  `ffmpeg` on the Pi decodes: the picture scaled to the Amiga's 4:3
  screen (letterboxed) at the rate the frames are shown at (see below),
  the sound to PiAudio's format.
- `pitvham` chooses 16 colours for each frame (median cut, with colour 0
  black for the border), then gives each pixel the nearest of those
  colours or of the three HAM changes of red, green or blue, carrying the
  error on to the next pixel.
- `PiTV` on the Amiga opens a 320x256 (PAL) or 320x200 (NTSC) HAM6
  screen whose two sets of bitplanes are in A314 memory. On the vertical
  blank it asks the Pi to fill the set that isn't on show, and shows it
  with that frame's 16 colours once the Pi has written it. The Amiga does
  no decoding at all.
- The sound sets the pace: PiAudio takes it only as fast as the Amiga
  plays it, so the frames come at the same pace, and are shown after
  PiAudio's buffering delay (`av_delay` in `pitv.conf`, 0.25 seconds).
  Without PiAudio the picture plays in real time on its own.

A HAM6 frame is 61,440 bytes; on an A500 with a 68030 accelerator, 25
frames a second (about 1.5 MB/s) came through.

## Requirements

- The trapdoor version of A314, with its memory as chip memory: the Pi
  writes the frames there.
- Kickstart 1.3 or later, any chipset (HAM6 is in all of them).
- On the Pi, `ffmpeg` (`sudo apt install ffmpeg`), and a Jellyfin server
  on the network with an account for the Amiga.
- PiAudio running on the Amiga for the sound.

## Using PiTV

Double-click PiTV (in Utilities). The first time, click Settings... and
give the Jellyfin server (e.g. `192.168.1.2`; Jellyfin's port 8096 is
added), the user name and the password; the Pi tries them and keeps
them, and the password stays on the Pi. Tick "Play the next episode of
a series" for the next episode to play when one ends (it is off at
first).

The window starts at Home: Continue Watching (what was stopped part way
through), Next Up (the next episode of each series being watched),
Recently Added, then the server's libraries. A film and TV library
starts with Genres. Click to choose an entry, and double-click to open a
folder (a series, a season) or a film or episode; Back goes up. Beside
each entry is what has been watched: [seen], [42%] for part of it, or
(3 unseen) for a series or season.

Search finds films, series and episodes anywhere on the server: type in
it and press Return. Sort lists by name, by year or by date added (the
newest first), and Unseen lists only what hasn't been watched. A list
shows at most 1000 entries, and says when there are more.

The keys: the cursor keys move through the list (right opens, left goes
back), a letter or digit jumps to the next entry starting with it ("The
Apartment" is under A), Return opens or plays, Backspace goes back and /
goes to Search.

Opening a film or episode shows what it is (the year, length, rating,
genres and the story) and how to play it: from where it was stopped, or
from the start, with which sound (when there is more than one) and
subtitles (drawn into the picture by the server). Return plays it (from
where it was stopped, if it was). The next episode of a series is
played with the same languages. PiTV tells the server what has been
watched, so that the server's other players (and PiTV) know where to go
on from.

While playing, moving the mouse or pressing a key brings up a bar at the
bottom of the picture: the title, the time, a bar to click to jump to any point,
and buttons to jump back or on (10 seconds or a minute), to pause and to
stop. With an episode of a series, |< and >| play the episode before
and the next one. The bar and the pointer hide again after 3 seconds
(not while paused). The keys: Space pauses and goes on, the left and
right cursor keys jump 10 seconds, up and down a minute, P and N play
the episode before and the next one, and Esc stops and goes back to the
list. Going on after a pause, or a jump, takes a second or two: the
server starts again from there.

Films (23.976 or 24 frames a second) are played 4% faster on a PAL
Amiga, at 25, as PAL television does, so every frame is shown for the
same time; the sound keeps its pitch. On an NTSC Amiga they are shown
at their own speed, the frames held alternately for 3 and 2 vertical
blanks, as NTSC television does. Other frame rates are shown as evenly
as the vertical blanks allow.

From a shell, `PiTV PLAY <item id>` plays a Jellyfin item at once.

If the pitv service on the Pi stops (it is updated, or a314d restarts),
PiTV connects again by itself and goes back to Home.

The Jellyfin password is sent from the Amiga to the Pi in the clear and
is shown while it is typed; on the Pi it is kept in
`/etc/opt/a314/pitv.conf`, which only the A314 user can read.

## Updating an existing installation

If `install-pi.sh` was run before PiTV existed, install the service and
build `pitvham` on the Pi, and make the settings file:

```
sudo install pitv/pitv.py /opt/a314
sudo cc -O2 -o /opt/a314/pitvham pitv/pitvham.c -lm
echo '{}' | sudo tee /etc/opt/a314/pitv.conf
sudo chown pi: /etc/opt/a314/pitv.conf
sudo chmod 600 /etc/opt/a314/pitv.conf
```

(with the user a314d runs as in place of `pi`), then add this line to
`/etc/opt/a314/a314d.conf` and restart a314d (`sudo systemctl restart
a314d`):

```
pitv		/opt/a314/venv/bin/python3	/opt/a314/pitv.py
```

The service and PiTV exchange framed messages over the a314 stream
`pitv`; they are listed at the top of `pitv.py`.
