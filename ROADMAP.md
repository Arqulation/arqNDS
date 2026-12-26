# arqNDS roadmap to 1.0

Steps 1-7 of the 1.0 parity list are on main: the app in the nightly, cheats, owner options,
touches in netplay, running without BIOS and firmware files, the GBA slot, and the homebrew SD card.

## 7. Homebrew SD card through DLDI: done

Homebrew gets arqNDS's own DLDI driver as it loads, and reads and writes an SD card image (see the
README). Game cards are left alone, including the few that carry a DLDI stub. Still to check when
the mini PC is back: the four games in the set with a stub, and the full set's regression.

## 8. GPU upscaling: done

The core and the app draw the 3D on the GPU (Vulkan or OpenGL) at 1x to 8x (Renderer and
Resolution under Video). Display captures are made again at the GPU's resolution and shown from its
copy where VRAM display, a direct color bitmap background or a bitmap OBJ shows them. Turned and
scaled BGs and OBJs are sampled again at the GPU's resolution, edges included; text BGs and plain
OBJs have nothing between their pixels, so they stay at the console's. At 1x the GPU's picture is the
Software renderer's, pixel for pixel, outside the 3D. Line polygons are drawn on the GPU, a 1x pixel
thick at every scale.

## 9. DSi DSP: done

The DSi's Teak DSP runs: its processor (checked against recorded hardware results), its registers,
its link to the ARM9, DMA, its sound and the microphone (checked with a
program of its own; no title tried reads the DSP's port). The titles in the test sets that waited on it run, and
one card's sound effects play through it. Waits are skipped, so it costs 2-6 ms a frame on a
handheld's big core.

## 10. Local wireless between two running copies: done

Copies on one machine share a channel through a file they all map, in lockstep every 32
microseconds, so a linked run is as repeatable as one alone. The wifi chip receives into its RX
ring, acknowledges unicast frames and runs the multiplay command, reply and acknowledgement flow.
Two test cards pass every command and frame, and the firmware's chat program works between two
copies: a room seen, joined, and a message sent. Since then: the radio's channel from the RF chip's
registers and the firmware's tables (the frames of another channel aren't heard), collisions, carrier
sense with a backoff, half duplex, the receive counters and W_CMD_STAT, and WEP; copies on other
machines over TCP with looser timing; and Together, a second console in the same run (the core loads
a second copy of itself; ndsrun starts two processes and merges their logs). Two copies of a kart
game join and reach its game select on one machine, in one run, and over TCP between two handhelds
on a network with a 40 ms round trip (in RetroArch too, for Together). DS Download Play works for
three games: a console started at its menu downloads the game's multiplayer program from a host,
boots it, and both reach the game's next screen. It took a CPU fix (a halt entered with an enabled
interrupt already requested ended only at the next one, so the downloading console's wifi driver
missed its reply slots) and a radio one (a transfer software started at once after a frame it took
went out over the chip's own acknowledgement). Over TCP, two copies could each wait for the other's
answer to a frame and stall: a copy no longer holds back for one that is waiting on it.

## 11. Online wifi: done

src/online.c: an access point of the core's own with DHCP, ARP, DNS forwarded to the chosen server
(Wiimmfi's by default, or the host's), and UDP and TCP through host sockets; the game's https
login addresses become http in memory, as the community servers' patchers make them. Checked on
the Classic: a game's connection test associates, gets its address, resolves through Wiimmfi's DNS,
gets Wiimmfi's connection-test page, logs in over HTTP and says "Connection successful". Two
handhelds on one home network have raced each other in a friends match; not yet tried: two homes. DSi titles go through
the DSi's own wifi chip (src/dsiwifi.c, docs/notes/dsiwifi.md): the DSi's browser connects,
passes the connection test and opens web pages. While online play is on, the running console's settings
have the wifi on and the network services agreement accepted, without which titles don't try.

## Input movies: done

A save state, then each frame's input; ndsrun's `--record` and `--play`, and the app's Extras tab.
Three games played back with the same hashes as their recordings, from a game's start and from a
state.

## Debugger: done

GDB's remote protocol for each CPU (src/debug.c): registers, memory, breakpoints, write watchpoints,
stepping and Ctrl-C, with the interpreter. Checked with a protocol client on the Classic: a run
stopped, stepped and continued hashes the same as one not debugged. Exact mode, without the
debugger on, runs within 1% of before.

## Lua scripts: done

Lua 5.4.7 vendored in deps/lua; src/script.c gives memory, input, per-frame callbacks and drawing
over the screens. Checked: a script's key presses hash the same as ndsrun's --keys, a movie
recorded from them plays back the same, and its drawing shows in pictures but not in hashes.

## 12. Release: under way

- Run the whole game set and fix what turns up: done. One version of every title, 855 games for
  4800 frames each on 64-bit ARM: none crashed, and every one that ended on a still picture was a
  menu waiting for input. One save fault turned up (a 0.5K EEPROM whose first read looked like a
  16-bit address, so the game said its save couldn't be written), now fixed; a second run of the set
  gave the same frames for every other title.
- Bring the README's "Not there yet" list up to date: done.
- Added on the way: up to four touch buttons, and Left Stick as D-Pad (on by default).
- Package 1.0 the way arqGBA 2.5 was done.

## Smaller gaps: done

The GBA slot's Memory Expansion Pak, Paddle and Piano; GBA cartridges that save to EEPROM, and GBA
saves written back to their files; the 3D engine's anti-aliasing (in the software renderer); the
DSi's microphone port; the frontend's camera for the DSi's cameras; and anti-aliasing in the Vulkan
and OpenGL renderers too (the same pixels as Software at 1x, finer edges above it). Left: the DSP's
microphone input.
