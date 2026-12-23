# irix-usb-midi

A USB MIDI driver for SGI IRIX. It drives the common cheap "USB Midi" cable with USB ID
552d:4348 and gives programs a plain MIDI device, `/hw/umidi`.

**Experimental.** This is a kernel module built on undocumented IRIX interfaces. A
mistake can panic or hang the machine. There is no warranty. Save your work first.

- Tested on **one IP35 machine running IRIX 6.5.30m, with one dongle**. Other releases
  and machines may have different kernel structures. Don't load it there without checking.
- One dongle at a time, one MIDI port each way.
- `/hw/umidi` carries raw MIDI bytes both ways, with read, write and poll. One program
  can have it open at a time. Opening it with no dongle plugged in fails with ENXIO.
- IRIX's own MIDI library does not see it, so existing music programs don't either.

## Why IRIX needs it

Without this driver, IRIX's `usbaudio_dd` driver takes the dongle, because it has an
audio-control interface. On the test machine the kernel then panicked when the dongle was
unplugged. This driver claims both of the dongle's interfaces and keeps `usbaudio_dd` off.

**After every boot, keep the dongle unplugged until this driver is loaded.**

## Build

On the IRIX machine, with MIPSpro and the kernel build files installed:

    sh build.sh

This compiles `umidi.o` and `umiditool`, and lists any kernel function the module needs
that `/unix` lacks. That list must be empty.

## Load

As root, with the dongle unplugged:

    sync
    /sbin/ml ld -v -c /full/path/to/umidi.o -p umidi_

Then plug in the dongle. The system log should say `umidi: dongle ready on /hw/umidi`.
If it says `could not get preliminary device descriptor` instead, unplug the dongle and
plug it in again.

**Never unload the module.** IRIX does not lower a USB driver's use count on unplug, so
unloading would leave the kernel pointing at freed code. Reboot to remove it.

## Try it

    ./umiditool dump         # print incoming MIDI
    ./umiditool note 60      # send middle C
    ./umiditool loop         # with MIDI OUT joined to MIDI IN: check data returns intact

The MIDI conversion code is portable and can be tested on any machine:

    cc -o test_conv test_conv.c umidi_conv.c && ./test_conv

## Status

| Test | Result |
|---|---|
| Load, plug in | works |
| Unplug while idle, plug in again | works |
| Receive notes | works |
| Send notes | no errors, but not yet confirmed at the receiving end |
| Unplug while a program is reading | the program gets an I/O error; no panic |
| Plug in again and receive | works |

Not tested yet: SysEx, heavy traffic, long sessions, and unplugging with transfers still
queued.

## Files

| File | Purpose |
|---|---|
| `umidi.c` | the driver |
| `umidi_conv.c`, `umidi_conv.h` | MIDI bytes to USB event packets and back |
| `test_conv.c` | tests for the conversion code |
| `umiditool.c` | small test program for IRIX |
| `build.sh` | build script |

## Sources

The kernel interface was worked out by disassembling IRIX's USB code. The MIDI packing
follows the USB MIDI 1.0 specification.
[usbms-irix](https://github.com/chulofiasco/usbms-irix) was read for leads on bulk
transfers, which were checked against the disassembly. No code was copied from it or
from IRIX.

Written with the help of Claude Code.

## Licence

BSD 2-Clause. See [LICENSE](LICENSE).
