# arqNDS

An emulator for the Nintendo DS and DSi, built for ARM and x86 handhelds. It is one of the Arqulation
emulators and is laid out as they are: the machine in `src/`, a libretro core in `libretro/`, the
standalone app named by `app.cmake`, and the shared code (`arqulators/`, a git submodule) for the ARM
processor, the code generators, the libretro pieces, archive reading and the app.

It is new. What has been checked, and how, is in the tables below; what has not been is said just as
plainly.

## The machine

| Part | How it is done |
|---|---|
| ARM9 (ARM946E-S) and ARM7 (ARM7TDMI) | Arqulators' shared ARM processor (`cpu/arm`), built twice with each one's bus. The ARM9 has its CP15: the protection unit, both TCMs, and the caches' tags for their timing. In DSi mode the ARM9 can run at twice the clock |
| Fast mode | A recompiler for both processors (`src/cpu/`), with backends for x86-64, 64-bit ARM and 32-bit ARM (ARMv7), run a few hundred cycles at a time |
| 2D engines | Both engines: text, affine and bitmap backgrounds, OBJs, windows, blending, mosaic, master brightness, VRAM display and display capture. Lines can be drawn on threads of their own |
| 3D | The geometry engine (matrices, lighting, clipping, the FIFO and its timing) and a rasterizer with textures, toon and highlight shading, fog, edge marking, anti-aliasing, alpha blending and shadow polygons. A frame can render on a thread of its own |
| Sound | The 16 channels (PCM8, PCM16, IMA-ADPCM, PSG and noise), the mixer and both capture units, at 32,768 Hz |
| Game cards | KEY1 and KEY2 encryption, saves on EEPROM, FLASH or FRAM (the chip and its size found from what the game does), NAND cards, and the infrared port's prefix (the cards' sensors read as still) |
| Homebrew | Homebrew made for flashcards gets arqNDS's own DLDI driver as it loads, which reads and writes an SD card image over the card bus |
| The rest of the DS | DMA, timers, the IPC FIFOs, the divider and square root unit, the real-time clock, the SPI bus with the touchscreen, the microphone (sound the frontend gives), the power manager and the firmware |
| GBA slot | Empty, reading back what an empty slot does at each access time; a Rumble Pak, whose motor the frontend's controller follows; a GBA cartridge, its ROM with its SRAM, FLASH or EEPROM save, for DS games that read one; the Guitar Grip; the Memory Expansion Pak; the Paddle; or the Piano |
| Wifi | The chip's registers, its power states, the baseband and RF chips' ports, the microsecond counter with the beacon timers, and sending, timed by each frame's length and rate. Alone, a game's wireless mode starts, hosts or searches, and finds nobody. Linked copies (local wireless, below) hear each other's frames on the channel the RF chip is set to, one frame at a time (frames over each other collide, a copy hears nothing while it sends, and it waits for a busy channel); unicast frames are acknowledged, multiplay commands get their replies, WEP frames are encrypted with the keys in the chip's RAM, and the receive counters count |
| DSi | SCFG, the new shared WRAM, NDMA, the AES unit, the SD/MMC controller with the eMMC (its FAT filesystem for a title's saves), I2C and the BPTWL chip, the cameras (test bars, a picture, or the frontend's camera), the microphone port with its FIFO, the DSP with its sound and microphone, the newer wifi chip (for online play), the touchscreen controller's DSi mode, modcrypt. DSiware and DSi game cards start directly, without the DSi menu |

There are no Windows builds. Online play has been checked with a friends match between two handhelds
on one home network, not yet between two homes.

Two modes, as in the other Arqulation emulators. **Exact** runs both processors through the
interpreter, an instruction at a time. **Fast** runs them as recompiled code. Both are
deterministic, and a state saved in one loads in the other.

## Status

Checked with `ndsrun`, in Fast mode unless said otherwise, on x86-64 Linux and on 64-bit ARM
handhelds. A run presses Start and A and touches the bottom screen on a fixed schedule; a game counts
as running when both screens keep changing.

| What | How many | Result |
|---|---|---|
| The whole set: one version of every title (USA first, no betas or demos), DSi titles in DSi mode | 855, 4800 frames each, on 64-bit ARM | None crash or stop the CPUs. 708 keep changing to the end. The other 147 end on a still picture, and each one was looked at: all are menus waiting for input the schedule doesn't give (names, languages, profiles and save slots, a Host or Join choice, an OK to touch), and two want the Guitar Grip. One game that couldn't save was found this way and fixed; a second run of the set after the fix gave the same frames for every other title |
| DS game cards, a fixed sample of the set | 150, 1500 frames each | 133 running; 12 on a menu waiting for input the schedule doesn't give; 3 still on their opening screens at the end (they run when given longer or other input); 2 quit when their wireless mode started, and now host or search as they should |
| DSi game cards (DSi only) | 13 | 11 running, 2 waiting on the DSP |
| DSi-enhanced game cards on the DSi console (Console for DSi-Enhanced Games) | 7 | 6 running, 1 waiting on the DSP |
| DSiware | 24 | 20 running (two of them sit on their first question, whether the clock is right); 1 waiting on the DSP; 2 Korean titles look for fonts only a Korean console's eMMC has; 1 is system data, not a program |
| Without the console's files (built-in BIOS and firmware) | the 150 cards, 3000 frames each | 148 running: 126 end on the very picture they show with the console's BIOS and firmware, and 22 take another path through their menus, as the owner's settings and the BIOS's timing differ; 2 prototype dumps whose secure area is still encrypted are refused, asking for `bios7.bin`. With the console's files, every picture and sound is as it was |
| Save states | 22 | A run continued from a state matches the unbroken run picture for picture and sample for sample: 6 DS games, 2 DSi cards and 3 DSiware titles, each in both modes |
| Run-ahead and netplay | 6 DS games in both modes, 5 DSi titles | A state comes out the same, byte for byte, however the run reached its frame: straight through, from a loaded state (also one loaded after the game's own first frames, as a netplay client joins), with `ndsrun --runahead` 1 or 2, or on 64-bit ARM. In RetroArch, run-ahead (one instance or two) and preemptive frames show the same pictures as a plain run, and two instances in netplay stay in step |
| libretro core | | The same pictures as `ndsrun`; its options pass Arqulators' `optcheck` |
| 64-bit ARM | 11 games, 3000 frames each, on a handheld with a Snapdragon 865 | Fast mode gives the same pictures as on x86-64, frame for frame |
| 32-bit ARM | 161 games, 3000 frames each, on a Raspberry Pi 5 running 32-bit code | Fast mode gives the same pictures and sound as the 64-bit ARM build, frame for frame |

Netplay passes on what the frontend's netplay carries. The app's carries the buttons, both sticks and
touches. RetroArch's carries the buttons, and the sticks for a port set to RetroPad with Analog (or every
pad, where its build syncs the sticks), but not a mouse's or touchscreen's touches: there the right
stick's cursor touches. Several players share the one console with Link > Shared Controls on Everyone,
which the app sets itself when it hosts.

Speed on that handheld, in milliseconds a frame (a frame lasts 16.7), over the second half of those
runs (`ndsrun --time-from 1500`): in Fast mode on the four big cores, 0.5 to 3.2 on average for
every game; on the four little ones (Cortex-A55 at 1.8 GHz, as in the cheaper handhelds), 1.9 to
10.5, and no game goes past 16.7 in as many as one frame in twenty. Exact mode on the big cores
takes 1.7 to 22.6. Built for 32-bit ARM, on another handheld's Cortex-A55 cores (1.8 GHz), five games
timed take 6.2 to 12.6, 12 to 18% more than the 64-bit build there.

## Building

```
git submodule update --init
cmake -B build && cmake --build build -j2
```

The build makes:

- `build/arq_nds_libretro.so`, the libretro core. Copy `libretro/arq_nds_libretro.info` beside it
  into the frontend's info folder.
- `build/ndsrun`, which runs a game with no frontend: `ndsrun <system folder> game.nds 600 --fast
  --ppm-every 100 frames --hash` writes every hundredth frame as an image and prints a hash of the
  screens each frame. The comment at the top of `tools/ndsrun.c` lists the rest: keys and touches
  from a script, saves, states, sound to a WAV file, memory dumps and the CPUs' state at the end.
- `build/retrorun`, `build/lrshot` and `build/optcheck`, Arqulators' tools for running the core
  headless and checking its options.
- with `-DARQ_NDS_APP=ON`, the standalone app (it needs SDL2's development files).

## The libretro core

It opens game cards and DSiware (`.nds`, `.dsi`, `.srl`, `.ids`), on their own or in a `.zip` or
`.7z`. A DSiware title in an archive may be its content file (named by its eight-digit content ID)
with its TMD; the core picks the content the TMD names first.

A patch in the game's folder, named as the game is, applies as the game loads: for `Game.nds` or
`Game.zip`, `Game.bps`, `Game.ups`, `Game.ips` or `Game.xdelta`, and more in turn as `Game.ips1`,
`Game.ips2` and so on. The game's file stays as it is. BPS, UPS and most xdelta patches say which dump
they're for, and with another one a message says so and the game runs unpatched. IPS can't tell, nor can
an xdelta patch made without checksums, and IPS reaches only the first 16 MB.

The system folder holds:

| File | What it is |
|---|---|
| `bios9.bin`, `bios7.bin` | The DS's BIOSes (4 KB and 16 KB). Optional, but encrypted game dumps need `bios7.bin` |
| `firmware.bin` | The DS's firmware (256 KB). Optional |
| `dsi_bios9.bin`, `dsi_bios7.bin` | The DSi's BIOSes (64 KB each). Needed for DSi titles, and DSi-enhanced games on the DSi console |
| `dsi_firmware.bin` | The DSi's SPI FLASH (128 KB). Needed for DSi titles, and DSi-enhanced games on the DSi console |
| `dsi_nand.bin` | The DSi's eMMC image, with no$gba's footer. Needed for DSi titles, and DSi-enhanced games on the DSi console; never written to |

Without the DS's files, DS games run on a BIOS of arqNDS's own (`bios/`) and a firmware made for
them: a new owner, "Player", in English unless the options say otherwise. The built-in BIOS does
what GBATEK documents each function to do, and its results match the console's on `bios/test`.
Registers that GBATEK leaves undefined may hold other values.

A DS game dump can have its secure area (the first 2 KB of its main program) decrypted or still
encrypted, and arqNDS runs both:

- Decrypted dumps need none of these files.
- Encrypted dumps need `bios7.bin`. The key table that decrypts them is part of Nintendo's BIOS, so
  arqNDS doesn't include it. Without the file the game doesn't start, and a message says what's
  missing.

arqNDS never changes the game's file in either case.

Homebrew made for flashcards, which finds its SD card through a DLDI driver, gets arqNDS's own
driver in its place as it loads (the program needs no patching beforehand); game cards are left as
they are, even the few that carry a DLDI stub. The SD card is
`arqNDS SD card.img` in the save folder, shared by all homebrew as a flashcard's card would be. It
is made the first time, blank: a 256 MB FAT32 image without a partition table, which a PC can mount
to copy files onto. An image of your own, of any size, can take its place. The card isn't in save
states, so loading one doesn't undo what the program wrote to the card, and in netplay each player
has their own.

A GBA cartridge for the GBA slot is a `.gba` file named as the game, in the game's folder (for
`Game.nds` or `Game.zip`, `Game.gba`), with its save beside it as `Game.gba.sav`. The DS game sees
the cartridge and its save as they are; what it writes to the save goes back to the file a second
after it stops writing, and when the game is closed. With the Guitar Grip in, L2, L, R and R2 are its green, red,
yellow and blue frets, so the DS's L and R, the screen swap and R2's touch are off; R3 still
touches. The Paddle turns with the left stick or a mouse, and the Piano's keys are a keyboard's
Z S X D C V G B H N J M and comma, from the low C to the high C.

DSi titles (DSiware, and game cards made only for the DSi) run in DSi mode; everything else runs as
on a DS. The game's save is `<game>.sav` in the frontend's save folder (a DSi title's private save
beside it as `<game>.private.sav`), written a second after the game stops writing it and when the
game is closed.

| RetroPad | DS |
|---|---|
| D-pad, A, B, X, Y, L, R, Start, Select | The same |
| Left stick | The D-pad too (Left Stick as D-Pad, on unless the Paddle is in) |
| L2 | Swaps the screens (or which one shows, in a single-screen layout) |
| Right stick | Moves a cursor over the bottom screen |
| R2 or R3 | Touches the bottom screen at the cursor |
| L3 | Blows into the microphone |
| L3 and R3 together | Closes the lid, and opens it again |
| A mouse or touchscreen | Touches the bottom screen where it points |
| A touch button (Input: Touch Buttons) | Touches the bottom screen at the place set for it |
| The Cursor Button held, with the D-pad, A or Start | Moves the cursor, touches at it, or closes and opens the lid (Input > Cursor Button, Off by default, for devices without sticks) |

Input: Touch Buttons gives up to four RetroPad buttons a place each on the bottom screen, set across
(X, 0 to 252) and down (Y, 0 to 188) in steps of 4 pixels: holding the button touches there, for a
game's own buttons on the screen. A button chosen for one only touches, so its usual job (a DS button,
the screen swap, the microphone) is off while it is.

The options are in Arqulators' layout (`arqulators/docs/OPTIONS.md`): the mode, the firmware's language,
what is in the GBA slot (nothing, a Rumble Pak, a GBA cartridge, the Guitar Grip, the Memory Expansion Pak, the Paddle or the Piano) and where the clock starts (the host's time, or fixed at 1 January 2000 so every run is the same) the console a DSi-enhanced game runs on (DS, or DSi with what the game adds there), and whether a game starts straight away or from the console's own menu (Start From, which needs the console's BIOS and firmware) under System, the owner's nickname, favorite
color and birthday under System: Firmware, frame skipping and One Frame Late under System: Performance, the renderer, its
resolution and mode (Exact or Fast), 3D Anti-Aliasing (Game, or Off), the screens' layout, their sizes, the inset screen's size, opacity and corner, the gap between them, the picture's shape and its rotation, background and overlay images, and Texture Upscaling (Scale2x or an xBR-style smoothing filter, for the Vulkan and OpenGL renderers) under Video, Sound Interpolation under Audio, the stick's cursor, the Cursor Button, Left Stick as
D-Pad, the microphone, the cameras, the lid and the sunlight on the solar sensor of a GBA cartridge that has one (the Boktai games, which Lunar Knights reads too) under Input, up to four touch buttons under Input: Touch Buttons, Shared Controls, Local Wireless and Online under Link, and the Save Chip (Auto, or a chosen EEPROM, FRAM or FLASH size for a game that can't save) under Media and Saves, and the Lua Script and the Debugger under Advanced. With the language on Auto, a DSi title made only for other regions gets its
region's language. The owner's details stay the firmware's until set; the nickname can be the
frontend's username (RetroArch's User: Username, or the app's netplay nickname), and a DSi title gets
them in its system settings too. Frame skipping leaves frames undrawn (Auto when the sound is about to
run short, or one to three after each frame drawn) and nothing else: the game runs exactly as it would,
and the frames drawn are the same. One Frame Late, there too and off by default, helps where drawing
is what slows a game down: each picture is finished while the next frame runs, and shown one frame later, so
there is one frame more input lag. It is for the Software renderer; the pictures and the game are otherwise
the same.

The layouts put the screens one over the other, side by side, one alone, or one large with
the other in a corner over it (inset), or Hybrid: one large with both beside it at the
console's (L2 swaps them). Screen Sizes makes one of two stacked or side-by-side screens the large
one, and Large Screen Size makes the large screen 1.33, 1.5, 2 or 3 times the small one's (57, 60, 67 or 75% of the two together). For the
inset layouts, Inset Screen Size sets the small screen's share of the large one's width (a half, a
third, a quarter, two thirds or three quarters), Inset Screen Opacity lets the large screen show
through it (100% to 25%, in every renderer), and Inset Screen Corner picks its corner. Picture
Shape adds space around them to make
the picture 4:3, 16:9, 3:2 or 1:1, for frontends that stretch the picture to fill a display of that
shape: with it set to the display's shape, the screens keep theirs and an overlay lines up. A
frontend's shader applies to the whole picture the core gives it, so it can't leave out one screen. Screen Rotation turns the whole picture a quarter either way or upside down, for games held
sideways like a book; touches and the stick's cursor turn with it.

Background Image and Overlay Image put PNG pictures behind the screens (in the space around them) and
over everything (a bezel or a frame, with transparent parts), stretched over the picture as shown:
`background.png` and `overlay.png` in the `arqNDS` folder of the frontend's system folder, or
`background-LAYOUT.png` and `overlay-LAYOUT.png` for one layout (`top-bottom`, `left-right`,
`top-hybrid` and so on, as the options file names them). The Vulkan and OpenGL renderers draw them at
their own resolution.

The Renderer is Software by default: the 3D drawn on the CPU at the console's resolution. Vulkan and
OpenGL (or Auto, the frontend's own) draw the 3D on the GPU at 1 to 8 times that (Resolution), and the
picture comes out at that size, with the 3D at the GPU's resolution wherever it shows, blended and
brightened as the console does. Turned and scaled BGs and OBJs are sampled again at that resolution too,
edges included, so they turn smoothly; the other 2D layers have nothing between their pixels to
show, so they stay as they are (and so does a layer with mosaic, or one whose VRAM a game rewrites
while the screen is being drawn). The GPU has to read back the pixels it
draws over, in order (framebuffer fetch: on OpenGL the GL_EXT_shader_framebuffer_fetch extension, on
Vulkan rasterization order); one that can't leaves the 3D to Software, unless GPU Renderer Mode is Fast.
The renderer, Resolution, GPU Renderer Mode and Texture Upscaling change while a game runs, from the
next frame: only which of Vulkan and OpenGL draws waits for the game to start again, since the
frontend makes its context then. When the GPU renderer can't draw (the frontend gave no Vulkan or
OpenGL ES 3 context, or the GPU lacks what it needs) a message says why and Software draws.

GPU Renderer Mode is Exact by default: the 3D drawn line by line with the console's rules, the same
pixels as Software's. Fast draws each polygon as whole triangles with the GPU's own depth test and
blending and needs no framebuffer fetch, so it suits small GPUs: in RetroArch on a Snapdragon 4 Gen 2
handheld's Adreno 613, a 3D-heavy map stays at full speed at 3x on Vulkan in Fast, where Exact manages
41 frames a second (and full speed at 2x, on Vulkan and OpenGL). In exchange, polygon edges and texture
positions sit a little differently, translucent polygons are blended the GPU's way, and edge marking,
fog, anti-aliasing, shadow polygons, wire-frame and line polygons and the rear-plane bitmap are left
out. 3D Anti-Aliasing Off turns off the edge smoothing a game asks for, in every renderer; in Exact mode
that lets solid polygons take the faster path that doesn't read back the pixels.
A display capture is made again on the GPU at its resolution, and where a screen shows what it wrote
(VRAM display, a direct color bitmap background or a bitmap OBJ, as motion blur and the 3D on both
screens use it) the picture shows the GPU's copy. The game itself still reads the capture at the
console's resolution, so it runs the same, but the GPU's pixels can differ from Software's in a few
places: netplay players should pick the same renderer.

Cheats are Action Replay DS codes, as RetroArch's cheat files and the app's cheat menu give them:
lines of two 8-digit hex words (encrypted CodeBreaker codes aren't read). They run once a frame as
the VBlank starts, through the ARM7's view of memory as the cartridge's own hook does, so a run with
cheats is as repeatable as one without, and states, run-ahead and netplay keep their counters.
`src/cheats.c` says how the codes GBATEK leaves open are taken. A cheat file's "Must Be On" code is
the cartridge's hook into the game, not a cheat: leave it off.

Local Wireless lets consoles hear each other's wireless, as consoles side by side do, for games'
local play, DS Download Play and the firmware's chat program, up to four:

- Same Machine: copies of arqNDS on one machine (RetroArch instances, the app, or `ndsrun --link
  FILE`) join the channel in `arqnds-local-wireless` in the save folder. They keep step every 32
  microseconds of console time, so a linked run is as repeatable as one alone, and each runs at the
  slower one's speed. A copy that stops (a paused frontend) holds the others for up to two seconds,
  then they go on without waiting for it.
- Together: a second console beside the first, on a channel of its own, for trying local play or
  Download Play alone. It starts the same game or the console's menu (Together Console), saves in
  `arqNDS Together` in the save folder, and takes the controls when Together Controls says so. It is
  a second copy of the core loaded beside the first, drawn with Software; its picture goes to the
  right of the first console's with the Software renderer. `ndsrun ... --together ... --guest ...`
  does the same from the command line, with both copies' wifi logs merged in console time.
- Network Host and Network Join: copies on other machines, over TCP (port 7474). Join takes the
  address in `arqNDS link address.txt` in the save folder, or finds a host on the local network by
  itself (`ndsrun --link-host PORT`, `--link-join ADDRESS|auto`). They can't keep step every 32
  microseconds over a network, so they keep it loosely: each may be up to 1 ms ahead, except that a
  multiplay slave stays behind its master, and a copy waiting for replies or an acknowledgement waits
  until the others have heard its frame and run past that time. A frame that comes late is judged by
  the radio's state when it came. Each multiplay exchange costs a round trip, so a local network suits it best.

Checked: DS Download Play sends three games' multiplayer programs from a host to a console started
at its menu, which boots them, and both reach the game's next screen. Two copies of a kart game join
and reach its game select on one machine, together in one run (in RetroArch too), and over the
network between two handhelds with a 40 ms round trip. The firmware's chat program works between two
copies.

While it's on, states can't be loaded, so run-ahead is off. Copies started from the same firmware get
different MAC addresses. `docs/notes/wifi.md` says what it is built
from.

Online lets games play over the internet through a community server that stands in for Nintendo's
Wi-Fi Connection, Wiimmfi or one of your own. The console finds an access point named arqNDS, which
the game's connection settings list (Connection 1, 2 or 3, whichever was free); behind it the core
gives the console this machine's address on the home network (so players in one home can reach each
other), asks the server's DNS for names and carries the game's traffic through
this machine's network. Wiimmfi uses Wiimmfi's DNS server; System DNS uses this machine's own, for a
server of your own that its DNS points the Nintendo names at. Nintendo's servers took logins over an
old SSL that the community servers don't speak, so, as their patchers do, the game's https addresses
for Nintendo's servers become http ones in memory while it's on. The connection settings, with the
console's Wi-Fi Connection ID that games keep in their saves too, stay in `arqNDS online
settings.bin` in the save folder; the firmware file isn't written. An online server knows a console by
its MAC address, so without a firmware.bin the console gets one of its own the first time, kept with
its settings in `arqNDS online console.bin`: keep that file with your saves. Not with Local Wireless. While it's on, states can't be loaded, so run-ahead is off. `ndsrun --online wiimmfi` (or
`system`, or a DNS server's address) does the same.

Input movies record what the player does from a point on and play it back exactly. A movie is a save
state followed by every frame's keys, pen, lid, microphone and GBA slot devices, so it plays back on
any build that loads the state. Play it in the same CPU mode it was recorded in, Fast or not. In the
app, the Extras tab has Record Movie and Play Movie, which use one movie per game kept beside its
save. With ndsrun, use `--record FILE` and `--play FILE`. While a movie records or plays, states
can't be loaded and run-ahead is off, and resetting stops it. A DSi's cameras and the link between
copies aren't in a movie.

The debugger speaks GDB's remote protocol: with the Debugger option on (Mode at Exact), or `ndsrun
--gdb PORT`, GDB attaches to the ARM9 at port 3333 (or PORT) of the same machine and to the ARM7 at
the next port, with `target remote :3333` in a GDB built for ARM (gdb-multiarch). It has registers,
memory (not the I/O registers, where reading changes things), breakpoints, write watchpoints,
stepping and Ctrl-C. While GDB holds a processor stopped, the whole console waits, the other
processor and the frontend with it, so a run that was stopped and continued is the same run.

Lua scripts (Lua 5.4, in `deps/lua` with its licence) can read and write memory, give each frame's
input and draw over the screens. With the Lua Script option on, the core runs the script named as
the game with `.lua` in the save folder; `ndsrun --lua FILE` runs one too. The top of `src/script.c`
lists what a script can call. What a script draws goes over the picture, never into the screens the
console makes, and shows with the Software renderer. Input a script gives goes into a movie being
recorded, and a movie being played wins over it.

## The built-in BIOS

`bios/` holds the replacement BIOS's sources: the exception and SWI entries in `start.S`, the
functions in `swi.c`, and the ARM7's sound tables made from their formulas by `tables.py`. They're
built for the ARM9 and the ARM7 by `bios/build.sh`, which writes `src/bios-image.c`. An ARM GCC is
needed only to change it: `CROSS=arm-none-eabi- bios/build.sh`. `bios/test/build.sh` builds a card
that runs each function and dumps what it gave; `bios/test/compare.py` compares that dump between
the console's BIOS and the built-in one.

## Console files and games

arqNDS doesn't include or download any Nintendo BIOS, firmware, NAND image or game, and the project
doesn't provide them or links to them. They are copyrighted by Nintendo and the games' publishers.
Use files dumped from a console and game cards you own, where your local law allows it; please don't
ask for copies in this project's issues. The built-in BIOS in `bios/` is arqNDS's own code, under the
same licence as the rest.

## Sources

The machine is written from GBATEK (Martin Korth's documentation of the DS and DSi hardware) and from
what the consoles' own programs need when run on it: the BIOSes, the firmware and games. Other
emulators are not taken as evidence of what the hardware does.

## License

GPL-2.0-or-later (`LICENSE`). It covers arqNDS's own code, not console files or
games; code from other projects keeps its own licence.

arqNDS is an independent project. It isn't affiliated with, endorsed by or sponsored by Nintendo.
Nintendo DS and Nintendo DSi are trademarks of Nintendo.
