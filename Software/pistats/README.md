# PiStats

PiStats shows live statistics from the Raspberry Pi in a window on the
Workbench: how busy each CPU core is, how much of the memory and of the root
filesystem's disk is used, and the kernel version. Its window is made like
those of the other A314 tools: with gadtools.library on Workbench 2.04 and
later, and with Intuition's own gadgets on Workbench 1.3, which is all it
needs.

The statistics are refreshed every 2 seconds. The Refresh gadget in the
window changes that to between half a second and 30 seconds; the `REFRESH`
ToolType (or argument, `PiStats REFRESH=5000`) gives the interval PiStats
starts with, in milliseconds, from 500 to 30000. If the connection to the
Pi is lost, PiStats says so in the window and connects again by itself.

`PiStats TXT` prints the statistics once in the shell instead of opening a
window. (`MUI` and `GT`, which chose the interface of an earlier PiStats,
are still accepted and make no difference.)

## Installing

Copy `PiStats` and `PiStats.info` to `SYS:Utilities` (or anywhere else).

On the Pi, the `pistats` service is installed by `install-pi.sh` and started
on demand by `a314d`. If `pistats` was added to an existing
`/etc/opt/a314/a314d.conf`, restart the daemon with
`sudo systemctl restart a314d`.

## How it works

PiStats sends the service a single byte for each refresh, and the service
answers with the statistics, worked out from `/proc/stat` (the CPU use since
the request before), `/proc/meminfo` and `statvfs("/")`. The format of the
answer is described at the top of `pistats.py`. The service never sends
anything that wasn't asked for.
