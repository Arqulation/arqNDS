/* Copyright (c) 2026 Magnominus
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 * Licensed under the GNU General Public License, version 2 or (at your option) any later version: see LICENSE. */
#ifndef ARQ_NDS_H
#define ARQ_NDS_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "cpu/jit.h"

// The Nintendo DS: an ARM946E-S (the ARM9) at twice the 33.513982 MHz bus clock and an ARM7TDMI
// (the ARM7) at the bus clock, as GBATEK describes them. Every time in this emulator is counted in
// ARM9 cycles, half a bus cycle.

enum {
	NDS_BUS_HZ = 33513982,
	NDS_CYCLES_PER_DOT = 12,
	NDS_DOTS_PER_LINE = 355,
	NDS_CYCLES_PER_LINE = NDS_CYCLES_PER_DOT * NDS_DOTS_PER_LINE,
	NDS_LINES = 263,
	NDS_CYCLES_PER_FRAME = NDS_CYCLES_PER_LINE * NDS_LINES,
	// The H-Blank flag goes up after 1606 bus cycles of a line on the ARM9, 1613 on the ARM7.
	NDS_HBLANK9 = 1606 * 2,
	NDS_HBLANK7 = 1613 * 2,
	NDS_WIDTH = 256,
	NDS_HEIGHT = 192,
};

enum {
	DECODE_SLOTS = 1 << 14,
};

enum {
	SIZE_MAIN = 4 << 20,
	SIZE_SHARED_WRAM = 32 << 10,
	SIZE_ARM7_WRAM = 64 << 10,
	SIZE_ITCM = 32 << 10,
	SIZE_DTCM = 16 << 10,
	SIZE_BIOS9 = 4 << 10,
	SIZE_BIOS7 = 16 << 10,
	SIZE_FIRMWARE = 256 << 10,
	SIZE_PALETTE = 2 << 10,
	SIZE_OAM = 2 << 10,
	// VRAM banks A-I together.
	SIZE_VRAM = 656 << 10,
};

// Interrupt flags (IE, IF).
enum {
	IRQ_VBLANK = 1 << 0,
	IRQ_HBLANK = 1 << 1,
	IRQ_VCOUNT = 1 << 2,
	IRQ_TIMER0 = 1 << 3,
	IRQ_RTC = 1 << 7,
	IRQ_DMA0 = 1 << 8,
	IRQ_KEYPAD = 1 << 12,
	IRQ_GBA_SLOT = 1 << 13,
	IRQ_IPC_SYNC = 1 << 16,
	IRQ_IPC_SEND_EMPTY = 1 << 17,
	IRQ_IPC_RECV = 1 << 18,
	IRQ_CART_DONE = 1 << 19,
	IRQ_CART_IREQ = 1 << 20,
	IRQ_GXFIFO = 1 << 21,
	IRQ_HINGE = 1 << 22,
	IRQ_SPI = 1 << 23,
	IRQ_WIFI = 1 << 24,
};

// One CPU's registers, in the form Arqulators' cpu/arm wants them (arm.h).
struct ArmCpu {
	uint32_t r[16];
	uint32_t cpsr;
	uint32_t spsr;
	uint32_t bank[6][7];
	uint32_t bankSpsr[6];
	uint32_t prefetch[2];
	uint32_t mode;
	bool irqMasked;
	bool fetchSeq;
	// Halted until an enabled interrupt is requested (the ARM9's CP15 wait, the ARM7's HALTCNT).
	bool halted;
	// The CPU's own clock, ahead of the machine's while it runs a slice.
	int64_t time;
};

// The ARM946E-S's system control coprocessor, and what it decides for each access.
enum { CP15_CACHABLE_SIZE = (1 << 20) + 64 };

struct Cp15 {
	uint32_t control;
	uint32_t dtcmSetting;
	uint32_t itcmSetting;
	uint32_t region[8];
	uint32_t dataCachable;
	uint32_t codeCachable;
	uint32_t writeBufferable;
	uint32_t dataPermissions;
	uint32_t codePermissions;
	uint32_t traceProcessId;
	// Derived: where the TCMs answer.
	uint32_t dtcmBase;
	uint32_t dtcmMask;
	uint32_t itcmEnd;
	bool dtcmReadable;
	bool itcmReadable;
	bool dtcmOn;
	bool itcmOn;
	// Caches, for timing: tags of 4 ways x sets, 32-byte lines; the next way to replace per set.
	uint32_t icacheTag[64][4];
	uint32_t dcacheTag[32][4];
	uint8_t icacheNext[64];
	uint8_t dcacheNext[32];
	// Per 4K page, whether code (bit 0) and data (bit 1) are cachable there, from the protection unit;
	// then what the table was made for (arm9.c, cachableAt).
	uint8_t* cachable;
};

// A DMA channel.
struct Dma {
	uint32_t source;
	uint32_t dest;
	uint32_t count;
	uint32_t control;
	// Running copies of the registers.
	uint32_t nowSource;
	uint32_t nowDest;
	uint32_t nowCount;
	bool pending;
};

struct Timer {
	uint16_t reload;
	uint16_t control;
	uint16_t counter;
	// The time the counter last had the value above.
	int64_t since;
};

// The per-CPU I/O: interrupts, timers, DMA, IPC and the keypad's IRQ.
struct CpuIo {
	uint32_t ime;
	uint32_t ie;
	uint32_t irqFlags;
	struct Dma dma[4];
	uint32_t dmaFill[4];
	struct Timer timers[4];
	uint16_t keyControl;
	uint16_t ipcSync;
	uint16_t ipcFifoControl;
	uint32_t ipcFifo[16];
	int ipcFifoCount;
	int ipcFifoHead;
	uint32_t ipcLastRead;
	uint16_t exmem;
	uint8_t postFlag;
};

// One 2D engine's registers.
struct Engine2D {
	uint32_t dispcnt;
	uint16_t bgcnt[4];
	uint16_t bghofs[4];
	uint16_t bgvofs[4];
	int16_t bgpa[2], bgpb[2], bgpc[2], bgpd[2];
	int32_t bgx[2], bgy[2];
	// The affine reference points as the renderer moves them line by line.
	int32_t bgxNow[2], bgyNow[2];
	uint16_t winh[2];
	uint16_t winv[2];
	uint16_t winin;
	uint16_t winout;
	uint16_t mosaic;
	uint16_t bldcnt;
	uint16_t bldalpha;
	uint16_t bldy;
	uint16_t masterBright;
};

struct Cart;
struct Dsi;
struct Inst;
struct Gpu3D;
struct Spu;

// The wifi chip (wifi.c): alone on its channel, what it sends nobody hears and nothing comes in;
// linked with other copies (link.c), it sends to them and hears them.
struct Wifi {
	// The registers by halfword (offsets 000h-FFEh), the 8K of wifi RAM, and the baseband and RF
	// chips' registers, which go through serial ports.
	uint16_t reg[0x800];
	uint8_t ram[0x2000];
	uint8_t bb[0x100];
	uint32_t rf[0x40];
	// W_US_COUNT as it was at usTime, and the fraction of a microsecond past it (in 1/16756991 us);
	// ms is W_US_COUNT's bits 10 up when the millisecond counters last moved.
	uint64_t us;
	int64_t usTime;
	int64_t usFraction;
	uint64_t ms;
	// W_CONTENTFREE counts down by itself from contentFreeTime.
	int64_t contentFreeTime;
	// The pre-beacon interrupt has come for the beacon ahead.
	bool preBeaconDone;
	// (W_IF & W_IE) != 0: the ARM7's interrupt is requested when this becomes true.
	bool line;
	uint16_t random;
	// The transfer under way: which (txSlot: 0 LOC1, 2 LOC2, 3 LOC3, 4 beacon; -1 none), what part of
	// it ends at txWhen (1 the preamble, 2 the frame, 3 waiting for an acknowledgement).
	int txSlot;
	int txPhase;
	int64_t txWhen;
};

// What is in the GBA slot (ndsSetSlot2, ndsSetGbaCart, below; slot2.c).
enum { NDS_SLOT2_EMPTY, NDS_SLOT2_RUMBLE, NDS_SLOT2_GBA, NDS_SLOT2_GUITAR, NDS_SLOT2_MEMORY, NDS_SLOT2_PADDLE, NDS_SLOT2_PIANO };
enum { GBA_SAVE_NONE, GBA_SAVE_SRAM, GBA_SAVE_FLASH64, GBA_SAVE_FLASH128, GBA_SAVE_EEPROM };

// A GBA cartridge in the slot: its ROM, then what a state holds, its backup and the FLASH's
// command under way.
struct GbaCart {
	uint8_t* rom;
	uint32_t romSize;
	uint8_t save[0x20000];
	uint32_t saveSize;
	uint8_t saveType;
	uint8_t flashStep;
	uint8_t flashMode;
	uint8_t bank;
};

// The owner's details for the console's settings (ndsSetOwner, below).
struct NdsOwner {
	char name[64];
	int color;
	int month;
	int day;
};

// C5 cheat codes whose counters states keep (cheats.c).
enum { NDS_CHEAT_COUNTERS = 128 };
struct Cheats;

struct NDS {
	struct ArmCpu arm9;
	struct ArmCpu arm7;
	// Fast mode, next to the CPUs for compiled code's short offsets: blocks go on to the next
	// without returning while the running CPU's time is below jitUntil, and stop after an I/O write.
	int64_t jitUntil;
	bool jitExit;
	struct Cp15 cp15;
	struct CpuIo io9;
	struct CpuIo io7;

	// The machine's clock: both CPUs have run up to here.
	int64_t now;
	// Events: each a time, or INT64_MAX when not scheduled.
	int64_t events[16];
	int64_t nextEvent;
	int64_t frameStart;
	bool frameDone;

	// Video timing.
	uint16_t vcount;
	uint16_t dispstat9;
	uint16_t dispstat7;
	uint32_t frame;

	// Memory.
	uint8_t* main;
	uint8_t sharedWram[SIZE_SHARED_WRAM];
	uint8_t arm7Wram[SIZE_ARM7_WRAM];
	uint8_t itcm[SIZE_ITCM];
	uint8_t dtcm[SIZE_DTCM];
	uint8_t bios9[SIZE_BIOS9];
	uint8_t bios7[SIZE_BIOS7];
	uint8_t palette[SIZE_PALETTE];
	// Palette RAM as the 2D engines use it: each color in 18-bit RGB, kept up to date by writes.
	uint32_t palette6[SIZE_PALETTE / 2];
	// Per 2D engine, counted up whenever its VRAM, palette or OAM changes (a write of a different
	// value, or a new VRAM mapping): a line drawn with the same registers since is drawn the same.
	uint32_t video2dGen[2];
	// Counted up when VRAM is mapped again, and when the 3D engine draws a frame that differs.
	uint32_t vramMaps;
	uint32_t video3dFrames;
	// Counted up when a 16K page of VRAM changes, for what is kept worked out from it (gpu3d.c's
	// decoded textures).
	uint32_t vramGen[SIZE_VRAM >> 14];
	uint8_t oam[SIZE_OAM];
	uint8_t* vram;
	uint8_t wramControl;
	uint8_t vramControl[9];
	uint32_t biosProtect;
	uint16_t powcnt1;
	uint16_t powcnt2;
	uint16_t wifiWait;
	struct Wifi wifi;
	uint8_t haltControl;

	// VRAM mapping, in 16K pages: per page, a mask of the banks there (bit n for bank A+n), for the
	// ARM9's areas (BG A 512K, BG B 128K, OBJ A 256K, OBJ B 128K, LCDC 656K) and the ARM7's 256K.
	uint16_t vramBgA[32];
	uint16_t vramBgB[8];
	uint16_t vramObjA[16];
	uint16_t vramObjB[8];
	uint16_t vramLcdc[41];
	uint16_t vramArm7[16];
	// Extended palettes and 3D memory, per slot: BG ext A/B (4 x 8K), OBJ ext A/B (8K), texture
	// image (4 x 128K, in 16K pages), texture palette (6 x 16K).
	uint16_t vramBgExtA[4];
	uint16_t vramBgExtB[4];
	uint16_t vramObjExtA;
	uint16_t vramObjExtB;
	uint16_t vramTexture[32];
	uint16_t vramTexPalette[8];
	// Where each bank starts in the space it is mapped to (in 16K pages), for its offset there.
	int vramBankBase[9];
	// The same areas as host pointers per 16K page, to the first bank mapped there (as vramAt reads),
	// or NULL: for the renderers.
	const uint8_t* vramPageBgA[32];
	const uint8_t* vramPageBgB[8];
	const uint8_t* vramPageObjA[16];
	const uint8_t* vramPageObjB[8];
	const uint8_t* vramPageTexture[32];
	const uint8_t* vramPageTexPalette[8];

	// Keys: the GBA set (bit set = released), and X, Y, debug, pen and hinge.
	uint16_t keys;
	uint16_t extKeys;
	bool touching;
	uint16_t touchX;
	uint16_t touchY;
	// The microphone's sound for the frame under way (ndsSetMicrophone): signed samples at
	// NDS_MIC_RATE from micStart, the frame's first cycle.
	int16_t mic[1024];
	int micCount;
	int64_t micStart;

	// Maths unit.
	uint16_t divControl;
	int64_t divNumer;
	int64_t divDenom;
	int64_t divResult;
	int64_t divRemainder;
	int64_t divDone;
	uint16_t sqrtControl;
	uint64_t sqrtParam;
	uint32_t sqrtResult;
	int64_t sqrtDone;
	// Results not yet worked out since the operands were written (mathsFinish, sqrtFinish).
	bool divStale;
	bool sqrtStale;

	// The two 2D engines, and the display capture and FIFO registers.
	struct Engine2D engineA;
	struct Engine2D engineB;
	uint32_t dispcapcnt;
	uint16_t disp3dcnt;
	uint32_t dispMmemFifo;
	// Two pictures each (video2d.c); ndsPicture gives the one to show.
	uint32_t* screenTop;
	uint32_t* screenBottom;
	// The windows' vertical states, latched per line as the hardware compares VCOUNT's low 8 bits;
	// whether this frame captures (from line 0, as DISPCAPCNT asked then).
	bool winVertical[2][2];
	bool capturing;

	// Serial devices and the cartridge.
	struct Cart* cart;
	uint8_t firmware[SIZE_FIRMWARE];
	uint16_t spiControl;
	uint8_t spiData;
	uint8_t spiDevice;
	bool spiSelected;
	// Firmware flash state.
	uint8_t flashCommand;
	uint32_t flashAddress;
	int flashStep;
	uint8_t flashStatus;
	// Touchscreen controller state.
	uint8_t tscControl;
	uint16_t tscValue;
	int tscStep;
	// Power management device.
	uint8_t pmIndex;
	bool pmHaveIndex;
	uint8_t pmRegs[8];
	// Real-time clock.
	uint8_t rtcPins;
	uint8_t rtcCommand;
	int rtcBit;
	int rtcByte;
	uint8_t rtcData[8];
	uint8_t rtcStatus1;
	uint8_t rtcStatus2;
	uint8_t rtcAlarm1[3];
	uint8_t rtcAlarm2[3];
	uint8_t rtcClockAdjust;
	uint8_t rtcFree;
	uint8_t rtcShift;
	uint8_t rtcOut;
	bool rtcReading;
	int64_t rtcBase;

	// The language ndsReset sets in the firmware (ndsSetLanguage), and the firmware's user settings
	// as loaded, which each reset starts from.
	int language;
	struct NdsOwner owner;
	uint8_t userSettings[0x200];
	// What is in the GBA slot (NDS_SLOT2_...), a GBA cartridge, the Guitar Grip's frets held (bits
	// 0-3 green, red, yellow, blue); a Rumble Pak's motor input (bit 1 of the last halfword written to
	// the slot's ROM area), and how many times it has switched (ndsRumble).
	uint8_t slot2;
	uint8_t guitarFrets;
	// In the bytes that were padding before gba (so states keep their layout): the Paddle's position
	// (12 bits, from where a write last recalibrated it), the Piano's keys (bit set while held, as
	// ndsSetPianoKeys has them) and whether the Memory Expansion Pak's RAM takes writes.
	uint16_t paddle;
	uint16_t pianoKeys;
	uint8_t memoryUnlocked;
	// A GBA cartridge, or the Memory Expansion Pak's 8MB as one's ROM.
	struct GbaCart* gba;
	// The homebrew SD card (sd.c), kept across resets and state loads.
	struct SdCard* sd;
	uint8_t rumbleLatch;
	uint32_t rumbleSwitches;
	// Cheats (cheats.c): the frontend's codes, kept across resets and state loads, and their C5
	// counters, which states keep.
	struct Cheats* cheats;
	uint16_t cheatCounter[NDS_CHEAT_COUNTERS];

	struct Gpu3D* gpu3d;
	struct Spu* spu;

	// For testing: how often each CPU reached its undefined instruction and abort vectors.
	uint32_t undefined9, undefined7, aborts9;

	// Output: a frame's audio, stereo 16-bit at 32768 Hz.
	int16_t* audio;
	int audioCount;
	int audioCapacity;

	// DSi hardware (when DSi files are loaded), and whether the running title uses it; main RAM is
	// 16MB for the DSi and mainMask is what the running mode sees; the ARM7's IE2/IF2.
	struct Dsi* dsi;
	bool dsiMode;
	uint32_t mainMask;
	uint32_t ie2;
	uint32_t irqFlags2;
	// Each CPU's decoded instructions, by address (DECODE_SLOTS each), so code that runs again isn't
	// decoded again.
	struct Inst* decoded9;
	struct Inst* decoded7;

	// Fast mode (cpu/jit.h): the recompiler, and which code pages blocks were compiled from.
	bool fast;
	// How far one CPU runs ahead of the other in Fast mode (NDS_FAST_SLICE, 512 by default).
	int fastSlice;
	struct Jit* jit;
	uint8_t codePages[CODE_PAGES];
};

enum Event {
	EV_LINE,
	EV_HBLANK9,
	EV_HBLANK7,
	EV_TIMER9,
	EV_TIMER7,
	EV_DMA9,
	EV_DMA7,
	EV_CART,
	EV_SPU,
	EV_GX,
	EV_SPI,
	EV_SDMMC,
	EV_CAMERA,
	EV_WIFI,
	// (Past the events states from before it was added had: events has room for 16.)
	EV_MIC,
	EV_DSIWIFI,
	EV_COUNT,
};

struct NDS* ndsCreate(void);
void ndsDestroy(struct NDS*);
// The BIOS and firmware dumps: bios9 4K, bios7 16K, firmware 256K (or more). BIOSes of other sizes are
// refused. A null one is replaced by the built-in BIOS (bios/, ndsOpenBios9 and ndsOpenBios7) or a
// firmware made for it (firmwareMake), which run DS games without the console's files.
bool ndsLoadSystem(struct NDS*, const uint8_t* bios9, size_t bios9Size, const uint8_t* bios7, size_t bios7Size, const uint8_t* firmware, size_t firmwareSize);
extern const uint8_t ndsOpenBios9[];
extern const uint8_t ndsOpenBios7[];
// arqNDS's DLDI driver (bios/dldi.S), which a homebrew's DLDI stub gets as it loads (sd.c).
enum { NDS_DLDI_SIZE = 1 << 10 };
extern const uint8_t ndsDldiDriver[];
// The game; the emulator keeps its own copy. One whose header puts its binaries past the image's end
// is refused (cartLoad), and so is one whose secure area is still encrypted with the built-in ARM7
// BIOS, which hasn't the console's key table to decrypt it (ndsNeedsBios7).
bool ndsLoadGame(struct NDS*, const uint8_t* rom, size_t size);
// The same with a mapping of cartMapFile, which it takes, also when it fails.
bool ndsLoadGameMapped(struct NDS*, uint8_t* rom, size_t size);
bool ndsNeedsBios7(const uint8_t* rom, size_t size);
// Starts the game as the firmware would have left it (direct boot).
void ndsReset(struct NDS*);
// Powers the console on instead: both CPUs at their BIOS reset vectors, so the BIOS starts the
// firmware, whose menu starts the card. It needs the console's BIOS and firmware dumps; with the
// built-in BIOS, a DSi title, or homebrew the menu can't start (no secure area), it is ndsReset.
// Whether it powered on is returned.
bool ndsPowerOn(struct NDS*);
void ndsRunFrame(struct NDS*);
// Frame skipping, set before each ndsRunFrame: whether this frame's screens are left as they were
// (a display capture's lines are drawn anyway), and whether the next one is likely to be too, so that
// the 3D frame drawn for it at line 214 waits until a line needs it. The machine runs the same
// either way; a guess that turns out wrong only costs time.
void ndsSkipFrame(struct NDS*, bool skip, bool skipNext);
// One Frame Late: each frame gives the picture of the one before, whose lines were drawn while it ran.
// Not with the GPU renderer, nor for the first frame after a reset or a state, which gives its own.
void ndsLatePicture(bool on);
// A screen's picture after ndsRunFrame (0x00RRGGBB, NDS_WIDTH by NDS_HEIGHT), good until the next; and
// whether it is one not given before.
const uint32_t* ndsPicture(const struct NDS*, bool bottom);
bool ndsPictureFresh(void);
void ndsSetKeys(struct NDS*, uint16_t keys, uint16_t extKeys);
// The lid: closed shows in EXTKEYIN bit 7, and opening it raises the ARM7's hinge IRQ, which wakes a
// game that went to sleep when it closed.
void ndsSetLid(struct NDS*, bool closed);
void ndsSetTouch(struct NDS*, bool touching, int x, int y);
// What the microphone hears during the next frame: mono signed 16-bit samples at NDS_MIC_RATE, given
// before each ndsRunFrame (about 548 a frame; none, or too few, is quiet for the rest of it).
enum { NDS_MIC_RATE = 32768 };
void ndsSetMicrophone(struct NDS*, const int16_t* samples, int count);
// Input movies (movie.c): ndsMovieRecord saves a state into the file and then each frame's input as
// ndsRunFrame starts it; ndsMoviePlay loads the file's state and then gives each frame its recorded
// input, the setters above doing nothing meanwhile, until the movie ends (NDS_MOVIE_ENDED, and the
// setters work again) or ndsMovieStop. ndsMovieFrame counts the frames recorded or played. False,
// with why in error, when it can't start.
enum { NDS_MOVIE_OFF, NDS_MOVIE_RECORDING, NDS_MOVIE_PLAYING, NDS_MOVIE_ENDED };
bool ndsMovieRecord(struct NDS*, const char* path, char* error, size_t size);
bool ndsMoviePlay(struct NDS*, const char* path, char* error, size_t size);
void ndsMovieStop(struct NDS*);
int ndsMovieMode(const struct NDS*);
long ndsMovieFrame(const struct NDS*);
// movie.c: whether a movie is giving the input now, and its part of each frame's start.
bool movieHolds(void);
void movieFrame(struct NDS*);
// Saves, as the frontend's files hold them. NDS_SAVE_GAME is the card's backup chip, a NAND card's
// read/write region or a DSi title's public.sav; NDS_SAVE_PRIVATE is a DSi title's private.sav;
// NDS_SAVE_GBA is the backup of the GBA cartridge in the GBA slot (given to ndsSetGbaCart).
// ndsSetSave goes after ndsLoadGame and before ndsReset, and refuses a save of a size the game
// can't have. ndsGetSave returns a copy to free, or NULL while the game has nothing to save.
enum { NDS_SAVE_GAME, NDS_SAVE_PRIVATE, NDS_SAVE_GBA };
bool ndsSetSave(struct NDS*, int which, const uint8_t* data, size_t size);
uint8_t* ndsGetSave(struct NDS*, int which, size_t* size);
// A count that changes whenever the game writes to its save (a frontend writes its files after the
// count has stopped changing for a while).
uint32_t ndsSaveWrites(const struct NDS*);

// Save states: the whole machine at the end of a frame, for this build of the emulator, with the
// same game and system files; a state from either mode loads in either. ndsStateSize is the size of
// a state now (it grows with the DSi eMMC's sectors written since the title started); ndsSaveState
// writes one there and fails when it doesn't fit. ndsLoadState leaves the machine as it was when it
// refuses a state.
size_t ndsStateSize(struct NDS*);
// The most ndsStateSize can be for the game as it is now, for a frontend that keeps one buffer: the
// polygon lists full, a backup chip not yet known at 512K, a DSi title with 2048 more sectors written.
// A FLASH chip grown past 512K, or more sectors, can still outgrow it.
size_t ndsStateRoom(struct NDS*);
bool ndsSaveState(struct NDS*, uint8_t* out, size_t capacity);
bool ndsLoadState(struct NDS*, const uint8_t* state, size_t size);
// Moves a running game to Fast mode or the interpreter, through a save state; false (and nothing
// changed) when it can't.
bool ndsSwitchFast(struct NDS*, bool fast);

// Inside the emulator.
void ndsSchedule(struct NDS*, enum Event, int64_t when);
void ndsUnschedule(struct NDS*, enum Event);
void ndsRequestIrq9(struct NDS*, uint32_t flags);
void ndsRequestIrq7(struct NDS*, uint32_t flags);
bool ndsIrqLine9(const struct NDS*);
bool ndsIrqLine7(const struct NDS*);
// IE & IF on the ARM7, whatever IME says (what ends HALTCNT's wait).
bool ndsIrqPending7(const struct NDS*);

// The ARM7's Sleep (HALTCNT C0h) stops the main clock, so the ARM9 stops with it until the wake
// interrupt. A game that closes the lid has the ARM9 wait there for the ARM7; run on, it would go on
// to its waking code with the ARM7 still asleep, get no answer to its power requests and give up.
static inline bool ndsAsleep(const struct NDS* nds) {
	return nds->arm7.halted && nds->haltControl == 0xC0;
}

// A write to a code page: the blocks compiled from it go (Fast mode).
static inline void ndsCodeWritten(struct NDS* nds, int page, uint32_t offset) {
	if (nds->codePages[page]) {
		jitInvalidate(nds, page, offset);
	}
}

// Fast mode runs the CPUs through the recompiler (cpu/jit.h); set before ndsReset (ndsSwitchFast
// switches a running game).
void ndsSetFast(struct NDS*, bool fast);

// The language in the firmware's user settings, which games show their text in; ndsReset sets it.
// NDS_LANGUAGE_AUTO leaves the console's own, except that a DSi title made only for other regions
// than the console's, none of which offers that language, gets its first region's language.
enum {
	NDS_LANGUAGE_AUTO = -1,
	NDS_LANGUAGE_JAPANESE,
	NDS_LANGUAGE_ENGLISH,
	NDS_LANGUAGE_FRENCH,
	NDS_LANGUAGE_GERMAN,
	NDS_LANGUAGE_ITALIAN,
	NDS_LANGUAGE_SPANISH,
	NDS_LANGUAGE_CHINESE,
};
void ndsSetLanguage(struct NDS*, int language);
// The owner's details a reset puts in the console's settings (the firmware's user settings, and a DSi
// title's system settings too), each kept as the firmware has it when not given: the nickname (UTF-8,
// the first 10 characters; empty keeps it), the favorite color (0 gray ... 15 magenta; -1 keeps it),
// the birthday (month 1-12 and day 1-31, a day the month has; 0 keeps them).
void ndsSetOwner(struct NDS*, const struct NdsOwner*);

// What is in the GBA slot, for DS games (set before ndsReset; the DSi has no GBA slot): nothing, a
// Rumble Pak or the Guitar Grip (ndsSetSlot2), or a GBA cartridge (ndsSetGbaCart: its ROM, and its
// save, which the emulator keeps its own copy of; ndsGetSave(NDS_SAVE_GBA) gives it back). A Rumble
// Pak's motor turns while the game keeps switching it: ndsRumble counts the switches, and a frontend
// rumbles while the count moves. The Guitar Grip's frets are given before each frame.
void ndsSetSlot2(struct NDS*, int device);
// The sunlight on a GBA cartridge's solar sensor, 0 (none) to 10 (full sun), for the carts that
// have one; a game in the DS slot can read it too. Given before each frame, like the buttons.
void ndsSetSunlight(struct NDS*, int level);
bool ndsSetGbaCart(struct NDS*, const uint8_t* rom, size_t size, const uint8_t* save, size_t saveSize);
void ndsSetGuitarFrets(struct NDS*, unsigned frets);
// The Paddle (a rotary knob): how far it turned during the frame, in its 4096 steps a turn, given
// before each frame. The Piano: its 13 keys held, bit 0 the low C up to bit 12 the high C.
void ndsMovePaddle(struct NDS*, int steps);
void ndsSetPianoKeys(struct NDS*, unsigned keys);
uint32_t ndsRumble(const struct NDS*);
// slot2.c: the slot's areas as the CPU that owns it reads and writes them.
uint32_t slot2Read(const struct NDS*, uint32_t address, int size, uint16_t exmem);
void slot2Write(struct NDS*, uint32_t address, uint32_t value, int size);
void slot2Reset(struct NDS*);
void slot2Eject(struct NDS*);
size_t slot2StateBytes(void);
// A count that moves when the game changes the GBA cartridge's backup.
uint32_t slot2SaveWrites(const struct NDS*);
// The solar sensor's port and counter, a state section of their own (after the struct, so states
// made before it keep their layout and load with the port as a reset leaves it).
size_t slot2SensorBytes(void);
// The sunlight given to ndsSetSunlight (0 without a GBA cartridge).
int slot2Sunlight(const struct NDS*);
void slot2SensorSave(const struct NDS*, uint8_t* out);
void slot2SensorLoad(struct NDS*, const uint8_t* in);
// The serial EEPROM's transfer under way, a section of its own for carts that have one.
bool slot2HasEeprom(const struct NDS*);
size_t slot2EepromBytes(void);
void slot2EepromSave(const struct NDS*, uint8_t* out);
void slot2EepromLoad(struct NDS*, const uint8_t* in);
// The Memory Expansion Pak's RAM, a section of its own while the pak is in.
enum { SLOT2_MEMORY_SIZE = 0x800000 };
void slot2MemorySave(const struct NDS*, uint8_t* out);
void slot2MemoryLoad(struct NDS*, const uint8_t* in);

// The homebrew SD card (sd.c). Homebrew with a DLDI stub, made for flashcards' SD cards, gets
// arqNDS's DLDI driver in it as it loads (ndsHasDldi); ndsInsertSd opens the card's image file for
// it, making a blank 256 MB FAT32 card where there is none. States don't hold the card: loading
// one doesn't undo what was written to it.
bool ndsHasDldi(const struct NDS*);
bool ndsInsertSd(struct NDS*, const char* path);
void ndsEjectSd(struct NDS*);
// sd.c: the patch (true if a stub got the driver), and the card's sectors for cart.c.
bool dldiPatch(uint8_t* rom, uint32_t size);
void sdRead(struct NDS*, uint32_t sector, uint8_t* out);
void sdWrite(struct NDS*, uint32_t sector, const uint8_t* data);

// Cheats: Action Replay DS codes as text, hex words in eights (spaces, '+' or new lines between),
// cheat `index` added or replaced; run once a frame as the VBlank starts (cheats.c says how). False
// for text that isn't whole lines of hex words (encrypted CodeBreaker codes aren't read).
bool ndsCheatSet(struct NDS*, unsigned index, bool enabled, const char* code);
void ndsCheatsClear(struct NDS*);
void cheatsRun(struct NDS*);
// A halfword the CPU owning the GBA slot writes to its ROM area (arm9.c, arm7.c).
void ndsGbaSlotWrite(struct NDS*, uint32_t value);
// A halfword read from the GBA slot's ROM area with no cartridge in it. What comes back depends on
// the owner's ROM first-access time, bits 2-3 of EXMEMCNT (or the ARM7's EXMEMSTAT): at 6 or 8
// clocks the address lines still hold address/2, at 10 clocks some bits read high (address/2 OR
// FE08h), and at 18 clocks nothing drives the bus (FFFFh) (GBATEK "DS Cart Rumble Pak"). A Rumble
// Pak pulls AD1 low.
static inline uint16_t ndsGbaSlotRom(const struct NDS* nds, uint32_t address, uint16_t exmem) {
	uint16_t half;
	switch ((exmem >> 2) & 3) {
	case 3:
		half = 0xFFFF;
		break;
	case 0:
		half = (uint16_t) ((address >> 1) | 0xFE08);
		break;
	default:
		half = (uint16_t) (address >> 1);
		break;
	}
	return nds->slot2 == NDS_SLOT2_RUMBLE ? (uint16_t) (half & 0xFFFD) : half;
}

// For debugging: NDS_TRACE9 / NDS_TRACE7 name a file that gets each instruction's PC and the
// time, from frame NDS_TRACE_FRAME on, for NDS_TRACE_COUNT instructions.
void ndsTrace(struct NDS*, const struct ArmCpu*, int which);
extern bool ndsTracing;
// More debugging switches, read once from the environment: NDS_CARTLOG, NDS_SAVELOG, NDS_DSILOG,
// NDS_IPCLOG, NDS_SPILOG, NDS_WIFILOG log card commands, save bytes, DSi I/O, words sent through the
// IPC FIFOs, bytes on the SPI bus (firmware, touchscreen, power) and wifi register accesses;
// NDS_NO_OBJ leaves OBJs out.
extern struct NdsDebug {
	bool cartLog, saveLog, dsiLog, ipcLog, spiLog, wifiLog, noObj;
	// Set (A, B, ...) when copies run together (ndsrun --together): wifi log lines start with it and
	// the channel time, so the copies' logs merge in order.
	char tag;
} ndsDebug;

// The debugger (debug.c): GDB's remote protocol on port (the ARM9) and port + 1 (the ARM7), on this
// machine only, with Fast mode off. False, with why in error, when the ports couldn't be opened.
bool ndsDebugListen(struct NDS*, int port, char* error, size_t size);
void ndsDebugClose(void);
// ndsDebugging is set while it listens: then each frame's start and each instruction go through it.
extern bool ndsDebugging;
void debugFrame(struct NDS*);
void debugStep(struct NDS*, const struct ArmCpu*, int which) __attribute__((cold));
// What runs before each instruction besides the counts: NDS_STEP_TRACE, NDS_STEP_DEBUG. One test of
// it is all an instruction pays while neither is on.
enum { NDS_STEP_TRACE = 1, NDS_STEP_DEBUG = 2 };
extern uint8_t ndsStepHooks;
void ndsStepHooksRun(struct NDS*, const struct ArmCpu*, int which) __attribute__((cold));
// For it: the pipeline refilled from the PC, and the CPSR written (the mode's registers banked).
void arm9DebugReload(struct NDS*);
void arm7DebugReload(struct NDS*);
void arm9DebugCpsr(struct NDS*, uint32_t cpsr);
void arm7DebugCpsr(struct NDS*, uint32_t cpsr);

// Before each instruction: counts entries to the undefined-instruction and abort vectors (for
// --status), and traces when asked.
static inline void ndsStepHook(struct NDS* nds, const struct ArmCpu* cpu, int which) {
	uint32_t const at = cpu->r[15] - ((cpu->cpsr & 0x20) ? 2 : 4);
	uint32_t const vectors = which == 9 && (nds->cp15.control & (1u << 13)) ? 0xFFFF0000u : 0;
	if (at - vectors <= 0x10) {
		if (at == vectors + 4) {
			if (which == 9) {
				nds->undefined9++;
			} else {
				nds->undefined7++;
			}
		} else if (which == 9 && (at == vectors + 0xC || at == vectors + 0x10)) {
			nds->aborts9++;
		}
	}
	if (__builtin_expect(ndsStepHooks != 0, 0)) {
		ndsStepHooksRun(nds, cpu, which);
	}
}

void cp15PowerOn(struct NDS*);
void arm9PowerOn(struct NDS*);
void arm7PowerOn(struct NDS*);
void arm9Reset(struct NDS*, uint32_t entry);
void arm7Reset(struct NDS*, uint32_t entry);
// The two instructions ahead of the one running, read again from memory (after a state from Fast
// mode, which doesn't keep them).
void arm9Refetch(struct NDS*);
void arm7Refetch(struct NDS*);
// After a state is loaded: the CPU's flags made 0 or 1 and its banked registers the CPSR mode's, which
// a state it saved already has (Arqulators' ARM(Loaded)).
void arm9Loaded(struct NDS*);
void arm7Loaded(struct NDS*);
void arm9Run(struct NDS*, int64_t until);
void arm7Run(struct NDS*, int64_t until);
void cp15Reset(struct NDS*);
// What CP15's registers decide worked out again from them (after a state is loaded).
void cp15Refresh(struct NDS*);

uint32_t ndsRead9(struct NDS*, uint32_t address, int size);
uint32_t ndsBusRead9(struct NDS*, uint32_t address, int size);
void ndsBusWrite9(struct NDS*, uint32_t address, uint32_t value, int size);
void ndsWrite9(struct NDS*, uint32_t address, uint32_t value, int size);
uint32_t ndsRead7(struct NDS*, uint32_t address, int size);
void ndsWrite7(struct NDS*, uint32_t address, uint32_t value, int size);

uint32_t io9Read(struct NDS*, uint32_t address, int size);
void io9Write(struct NDS*, uint32_t address, uint32_t value, int size);
uint32_t io9MathsRead(struct NDS*, uint32_t address, int size);
void io9MathsWrite(struct NDS*, uint32_t address, uint32_t value, int size);
uint32_t io7Read(struct NDS*, uint32_t address, int size);
void io7Write(struct NDS*, uint32_t address, uint32_t value, int size);

void vramRemap(struct NDS*);
// Writes a bank's VRAMCNT, and maps the banks again if it changes.
void vramSetControl(struct NDS*, int bank, uint8_t value);
// Works out the 2D engines' areas alone from VRAMCNT, while no line is being drawn (video2dMapLater).
void vramMap2d(struct NDS*);
uint32_t vramRead(const struct NDS*, const uint16_t* pages, uint32_t offset, int size);
void vramWrite(struct NDS*, const uint16_t* pages, uint32_t offset, uint32_t value, int size);
// Where ARM7 code at address runs from VRAM bank C or D alone: its 4K page in the two banks (CODE_VRAM7
// in cpu/jit.h), else -1.
int vramArm7CodePage(const struct NDS*, uint32_t address);
// The write itself, and the generations of what it changes; engine (0 A, 1 B, -1 neither) is whose
// BGs or OBJs the mapping is.
void vramStore(struct NDS*, const uint16_t* pages, uint32_t offset, uint32_t value, int size, int engine);
// A byte of VRAM as an engine sees it at a mapping's offset.
const uint8_t* vramAt(const struct NDS*, const uint16_t* pages, uint32_t offset);

void timersWrite(struct NDS*, struct CpuIo*, bool arm9, int index, uint16_t reload, uint16_t control, int mask);
uint16_t timersRead(struct NDS*, struct CpuIo*, bool arm9, int index);
void timersEvent(struct NDS*, bool arm9);
void dmaWrite(struct NDS*, bool arm9, int channel, uint32_t control);
void dmaTrigger(struct NDS*, bool arm9, int mode);
void dmaEvent(struct NDS*, bool arm9);

void ipcSyncWrite(struct NDS*, bool arm9, uint16_t value);
void ipcFifoControlWrite(struct NDS*, bool arm9, uint16_t value);
void ipcFifoSend(struct NDS*, bool arm9, uint32_t value);
uint32_t ipcFifoReceive(struct NDS*, bool arm9);
uint16_t ipcFifoControlRead(const struct NDS*, bool arm9);

void mathsWrite(struct NDS*);
void mathsFinish(struct NDS*);
void sqrtWrite(struct NDS*);
void sqrtFinish(struct NDS*);

void videoLine(struct NDS*);
void video2dRenderLine(struct NDS*, int line);
// Waits for the queued lines to be drawn: before VRAM, palette, OAM or the VRAM mapping change, and
// before the screens are read.
void video2dSync(struct NDS*);
// The same for one engine's lines (0 A, 1 B).
void video2dSyncEngine(struct NDS*, int engine);
// The same for the lines that read or write VRAM banks as such, wherever they are mapped: VRAM display
// and display capture. Before a bank in no 2D engine's area changes, or moves to another such area.
void video2dSyncBanks(struct NDS*);
// Has the drawing threads work out the 2D engines' areas (vramMap2d) between the lines queued so far and
// the next. False if they can't: then video2dSync, and they are worked out at once.
bool video2dMapLater(struct NDS*);
// The lines queued so far, and a wait for engine A's threads to have drawn the first n of them.
unsigned video2dQueued(void);
void video2dDrawnA(struct NDS*, unsigned n);
// The GPU renderer's frame is in the 3D's buffer: engine A's lines held back for it may be drawn.
void video2dRelease3d(void);
// What an engine's drawing threads read and nothing else on the CPUs' side does: its half of the
// palette and of OAM, and the VRAM mapped to its BGs and OBJs (VIDEO2D_BG, VIDEO2D_OBJ: offset as in
// those mappings). The CPU's and DMA's writes to them, and the reads, which see those writes.
enum { VIDEO2D_PALETTE, VIDEO2D_OAM, VIDEO2D_BG, VIDEO2D_OBJ };
void video2dWrite(struct NDS*, int engine, int kind, uint32_t offset, uint32_t value, int size);
void video2dRead(struct NDS*, int engine);
void video2dStop(void);
// The cores the emulator may run on (its affinity mask's), which its thread counts follow.
int ndsCpus(void);
// Nanoseconds spent in ndsRunFrame, up to now when called from it.
int64_t ndsBusyNanos(void);
// How long a helper thread with nothing to do spins, then how often it gives its core away, before
// it sleeps: long where the host has cores to spare (waking from sleep is slower), short where the
// emulator's threads outnumber them, so idle ones don't take turns from busy ones (NDS_SPINS and
// NDS_YIELDS set them).
int ndsIdleSpins(void);
int ndsIdleYields(void);
// After a state is loaded: what lines were last drawn from is forgotten, so each is drawn again.
void video2dForget(struct NDS*);
void video2dReset(struct NDS*);
void video2dFrameStart(struct NDS*);
void video2dSkip(bool skip);
// At a frame's end: waits for the lines of the picture to show.
void video2dFrameEnd(struct NDS*);
void video2dWindowLine(struct NDS*, int line);

void spiWrite(struct NDS*, uint8_t value);
void spiControlWrite(struct NDS*, uint16_t value);
// The firmware's user settings ("DS Firmware User Settings"): two 100h-byte copies, at the header's
// offset (20h, in units of 8 bytes) or in the last 200h bytes.
uint8_t* firmwareUserSettings(uint8_t* firmware, uint32_t size);
// Sets the language (NDS_LANGUAGE_*) in each intact copy of the user settings, with their CRCs.
void firmwareSetLanguage(uint8_t* settings, int language);
// A firmware image for a console without the dump: an original DS's header and wifi settings (no
// access points set up), and user settings in both copies for a new owner, in English.
void firmwareMake(uint8_t* firmware);
// The MAC address of a firmware made so, the same in every copy, and changing a firmware's.
extern const uint8_t firmwareMadeMac[6];
void firmwareSetMac(uint8_t* firmware, const uint8_t mac[6]);
// Sets the last byte of the console's MAC address (firmware 36h-3Bh), with the wifi settings' CRC
// if it was right.
void firmwareSetMacLow(uint8_t* firmware, uint8_t value);
// Sets the owner's details given (ndsSetOwner) the same way.
void firmwareSetOwner(uint8_t* settings, const struct NdsOwner*);
// A nickname as the settings hold it: UTF-16, at most 10 characters (others than the 16-bit ones
// become '?'); returns how many.
int ownerName(const char* utf8, uint16_t out[10]);
void rtcWrite(struct NDS*, uint8_t value);
uint8_t rtcRead(struct NDS*);

#endif
