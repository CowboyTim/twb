# Measurements

From `scripts/measure.py`, with a release build. The budgets are in that script. They are meant
for a Raspberry Pi 5, so a PC has to stay far below them.

- **Start**: from the command until a small page from this computer has loaded.
- **Private memory**: what no other process shares (`RssAnon`), of all processes together.
- **Scrolling**: from the turn of the wheel until the picture is drawn, on a long article and
  without a window. A screen with 60 pictures a second leaves 16.7 ms for each.
- **Written to disk**: what the processes had the system write to the profile and the cache.

## Raspberry Pi 5

Not measured yet. The numbers from the emulator say nothing, as it is many times slower.

## A PC, drawing on the processor

There was no graphics card, so Mesa's llvmpipe did the drawing.

NucBox_EVO-X2; AMD RYZEN AI MAX+ 395 w/ Radeon 8060S; 16 cores; 124 GiB; x86_64, Linux 7.0.0-44-generic; 4 KiB pages; drawing with llvmpipe (LLVM 20.1.2, 256 bits)

The commit after 964fc7c, 2026-12-24

| | Measured | Budget | |
|---|---|---|---|
| Start, until a small page is there (median) | 252 ms | 1000 ms |  |
| Private memory of all processes, one small tab | 35.1 MiB | 100 MiB |  |
| The same for each further tab with a long article | 14.5 MiB | 40 MiB |  |
| Scrolling, one step until it is drawn (median) | 1.5 ms | 8 ms |  |
| The same, slowest of a hundred | 2.5 ms | 16.7 ms |  |
| Written to disk in 20 s without doing anything | 0 KiB | 0 KiB |  |
| Written to disk for each of ten small pages | 4 KiB | 32 KiB |  |
