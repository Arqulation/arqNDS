# arqNDS roadmap to 1.0

Steps 1-7 of the 1.0 parity list are on main: the app in the nightly, cheats, owner options,
touches in netplay, running without BIOS and firmware files, the GBA slot, and the homebrew SD card.

## 7. Homebrew SD card through DLDI: done

Homebrew gets arqNDS's own DLDI driver as it loads, and reads and writes an SD card image (see the
README). Game cards are left alone, including the few that carry a DLDI stub. Still to check when
the mini PC is back: the four games in the set with a stub, and the full set's regression.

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

## Smaller gaps

- GBA slot: Memory Expansion Pak, Paddle and Piano.
- GBA cartridges that save to EEPROM.
- Writing a GBA cartridge's save back to its file (it stays in memory now).
- The 3D engine's anti-aliasing.
- The DSi's own microphone registers and its newer wifi.
