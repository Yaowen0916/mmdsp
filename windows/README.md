# MMDSP for Windows

A Windows MDX player inspired by MMDSP for X68000.

It scans a folder tree for your own `.MDX` files and plays them with
either a self-written OPM-style 4-operator FM synth (using each MDX
file's own voice data) or MIDI output to a device you choose
(for example USB MIDI / Roland SC-8850). FM and MIDI can be switched
during playback without restarting the song.

Features: recursive folder scan, drag and drop, filter, continuous
playback, loop count, per-channel status and level bars,
ProgramMap / DrumMap in `MMDSP-MIDI.ini`, FM test tone, FM output
device selection, and UI language switching between Traditional
Chinese, English and Japanese (Language dropdown, saved to the ini).

## Bring your own files

No MDX, PDX, ROM, or other music/game data is included in this
repository. Put the built exe in a folder with MDX files you own;
the player scans that folder and its subfolders.

## Build

Single C source file, Win32 API only, no third-party libraries.

With MinGW-w64:

```sh
windres src/mmdsp.rc -O coff -o mmdsp_res.o
gcc -O2 -mwindows -o MMDSP-FM-MIDI.exe src/mmdsp_win.c mmdsp_res.o -lwinmm -lcomctl32 -lshell32 -lole32 -lm
```

Copy `MMDSP-MIDI.ini` beside the exe. Settings are saved back to it.

## Thanks

Interface and concept learned from MMDSP by gaolay (Gao) and the
original X68000 MMDSP by Miahmie and Gao (1991-94). Thank you.
This Windows version is written from scratch: no original MMDSP or
mdxtools code is included. MDX parsing follows the public MDX format
description. The FM synth is a musical approximation, not
cycle-accurate YM2151 emulation.
