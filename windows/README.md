# MMDSP for Windows

A Windows MDX player inspired by MMDSP for X68000. UI language switches
between Traditional Chinese, English and Japanese (Language dropdown,
saved to the ini).

它掃描資料夾樹裡你自己的 `.MDX` 檔案，用自寫 OPM 風格四運算 FM
合成（用 MDX 自己的音色資料）、MIDI 硬體輸出（例如 USB MIDI /
Roland SC-8850），或 MT-32 ROM 模擬播放。

X68000 MMDSP に着想を得た Windows 用 MDX プレイヤーです。表示言語は
繁体字中国語・英語・日本語を切り替えられます。

## Features / 功能 / 機能

- Recursive folder scan, drag and drop, filter, continuous playback,
  loop count, per-channel status and level bars, ProgramMap / DrumMap
  in `MMDSP-MIDI.ini`, FM test tone, FM output device selection.
- Playback output and USB MIDI keyboard are independent: each can use
  FM voices, MIDI hardware, or MT-32 ROM emulation. Play an MDX with
  FM while playing the keyboard through MT-32, or any other mix.
  鍵盤音源獨立三選一，不跟播放輸出綁在一起：FM 音色四組
  （電鋼琴、銅管、弦樂墊、主奏）、MIDI 硬體轉發（SC-8850／硬體
  MT-32）、MT-32 ROM 模擬。鍵盤力度、延音踏板、Pitch Bend 可用。
  キーボード音源は再生出力とは独立に FM／MIDI／MT-32 ROM を選べます。
- Bright owner-drawn labels: radio/checkbox/segment text is drawn by
  the program, not the Windows theme, so it stays readable on the
  dark panel. 亮字自繪，不經 Windows 主題，黑底上看得清楚。
- Lower GUI in three zones: playback output (MDX), USB keyboard
  performance, volume/status/Language.

## MT-32 (bring your own ROMs)

MT-32 emulation needs your own `MT32_CONTROL.ROM` and `MT32_PCM.ROM`
in `rom\mt32\` beside the exe, plus the separate `mt32synth.exe`
bridge (munt_oxide, LGPL-2.1-or-later) beside the exe. No ROM is
included in this repository. Missing ROMs only prompt and fall back
to FM; playback is never blocked.

自備 MT32_CONTROL.ROM 與 MT32_PCM.ROM 放到 exe 旁 `rom\mt32\`，
`mt32synth.exe` 也放 exe 旁。缺 ROM 只提示並退回 FM，不擋播放。
本 repo 不含任何 ROM。

## Bring your own files

No MDX, PDX, ROM, or other music/game data is included in this
repository. Put the built exe in a folder with MDX files you own;
the player scans that folder and its subfolders.

## Build

Single C source file, Win32 API only, no third-party libraries
(the MT-32 bridge is a separate program).

With MinGW-w64 (supply your own `src/mmdsp.ico`, or remove the icon
line from `src/mmdsp.rc`):

```sh
windres src/mmdsp.rc -O coff -o mmdsp_res.o
gcc -O2 -mwindows -o MMDSP-FM-MIDI.exe src/mmdsp_win.c mmdsp_res.o -lwinmm -lcomctl32 -lshell32 -lole32 -lm
```

Copy `MMDSP-MIDI.ini` beside the exe. Settings are saved back to it.

## Thanks

Interface and concept learned from MMDSP by gaolay (Gao) and the
original X68000 MMDSP by Miahmie and Gao (1991-94). MT-32 emulation
bridge uses munt_oxide; thanks to the munt project and neetandev.
Thank you.

This Windows version is written from scratch: no original MMDSP or
mdxtools code is included. MDX parsing follows the public MDX format
description. The FM synth is a musical approximation, not
cycle-accurate YM2151 emulation.
