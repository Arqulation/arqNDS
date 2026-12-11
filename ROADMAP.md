# arqNDS roadmap to 1.0

Steps 1-6 of the 1.0 parity list are on main (up to cf15f68): the app in the nightly, cheats,
owner options, touches in netplay, running without BIOS and firmware files, and the GBA slot.

## 7. Homebrew SD card through DLDI: nearly done

Local branch `homebrew-sd` (997f851), not on GitHub.

Works:
- Homebrew gets arqNDS's own DLDI driver as it loads (`bios/dldi.S`, `src/sd.c`).
- The card is an image file. A blank 256 MB FAT32 card is made the first time, and the file
  system check passes on it.
- The test program (`bios/test/dldi.c`, `dldi.py`) passes all 18 checks in both modes, and a
  second run reads back what the first wrote.

Still needed:
- Leave retail games alone. Two retail games and two releases of a third carry a DLDI stub too.
  Skip any game whose header shows a retail card's 2K secure area before its ARM9 code (ARM9 at
  ROM offset 4000h, entry at least 800h past its load address). Confirm the test with a survey of
  the set's headers.
- Regression: 150 DS and 13 DSi games should give the same pictures and sound as main.
- libretro: check that `arqNDS SD card.img` appears in the save folder.
- optcheck, then commit to main.

Limitations, already in the README: the card isn't in save states, and in netplay each player
has their own card.

## 8. GPU upscaling for 2D: not started

Only 3D renders on the GPU at higher resolution today. The 2D layers need to render there too
and be combined with the 3D at that resolution, with options for the scale. The largest step left.

## 9. DSi DSP: not started

A few DSi titles wait on it. Needs the DSP's processor plus its registers and its link to the
ARM9.

## 10. Local wireless between two running copies: not started

The wifi chip finds nobody today. Frames need to pass between two copies while their timing
stays repeatable, as every mode is now.

## 11. Online wifi: not started

Internet access for games, plus a replacement for Nintendo's closed online service. Settle the
server side first.

## 12. Release: not started

- Run the whole game set and fix what turns up.
- Bring the README's "Not there yet" list up to date.
- Package 1.0 the way arqGBA 2.2 was done.

## Housekeeping

- The Arqulators commits arqNDS pins (1febcf9 netplay nickname, b5e3c66 sticks and touches in
  netplay) are only on the Arqulators branch `app-username`. Rebase them onto Arqulators main
  (5 commits ahead), then move arqNDS's submodule pin.

## Smaller gaps

- GBA slot: Memory Expansion Pak, Paddle and Piano.
- GBA cartridges that save to EEPROM.
- Writing a GBA cartridge's save back to its file (it stays in memory now).
- The 3D engine's anti-aliasing.
- The DSi's own microphone registers and its newer wifi.
