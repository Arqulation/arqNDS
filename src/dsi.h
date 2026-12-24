/* Copyright (c) 2026 Magnominus
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 * Licensed under the GNU General Public License, version 2 or (at your option) any later version: see LICENSE. */
#ifndef ARQ_NDS_DSI_H
#define ARQ_NDS_DSI_H

#include "crypto.h"
#include "nds.h"

// The DSi's additions ("DSi Reference"): the system control registers, new shared WRAM, new DMA,
// AES, the SD/MMC controller with the onboard eMMC, I2C with the BPTWL chip, GPIO, and the
// touchscreen controller's DSi mode. Only DSi titles run with them (DSi mode); DS games don't see
// any of it.

enum {
	SIZE_DSI_MAIN = 16 << 20,
	SIZE_DSI_BIOS = 64 << 10,
	SIZE_DSI_FIRMWARE = 128 << 10,
	SIZE_NWRAM = 768 << 10,
	// New shared WRAM pages of 32K over 3000000h-3FFFFFFh.
	NWRAM_PAGES = 512,
	NWRAM_NONE = -1,
	NWRAM_ZERO = -2,
};

// IE2/IF2 bits (ARM7).
enum {
	IRQ2_SDMMC = 1 << 8,
	// The wifi chip's controller; the bit above it is the chip's own interrupt.
	IRQ2_SDIO = 1 << 10,
	IRQ2_AES = 1 << 12,
	IRQ2_I2C = 1 << 13,
};

// IE/IF bits the DSi adds.
enum {
	IRQ_CAMERA = 1 << 25,
	IRQ_NDMA0 = 1 << 28,
};

// An Aptina MT9V113 camera on the I2C bus ("DSi Aptina Camera Registers", "Variables"): 16-bit
// registers at even indexes, and the MCU's variables reached through MCU_ADDRESS/MCU_DATA.
struct Aptina {
	uint16_t regs[0x2000];
	uint8_t mcu[0x8000];
	uint16_t index;
	bool haveIndex;
	int indexBytes;
	uint8_t high;
};

// The ARM9's camera interface ("DSi Cameras"): CAM_MCNT, CAM_CNT, the trimming window, and the
// block of scanlines waiting in CAM_DAT.
struct CameraUnit {
	uint16_t mcnt;
	uint16_t cnt;
	uint32_t sofs;
	uint32_t eofs;
	uint32_t fifo[16 * 640 / 2];
	int fifoCount;
	int fifoRead;
	// The next scanline of the frame, and whether to wait for the next frame (after a flush).
	int line;
	bool waitFrame;
};

struct Ndma {
	uint32_t source;
	uint32_t dest;
	uint32_t total;
	uint32_t block;
	uint32_t interval;
	uint32_t fill;
	uint32_t control;
	// Running state: the addresses, the words left of the total (repeat-until-total mode).
	uint32_t nowSource;
	uint32_t nowDest;
	uint32_t totalLeft;
};

struct AesUnit {
	uint32_t control;
	uint32_t blockCount;
	uint8_t iv[16];
	uint8_t mac[16];
	// Per slot: the normal key, Key_X and Key_Y, as written.
	uint8_t keys[4][3][16];
	struct AesKey key;
	uint32_t inFifo[16];
	int inCount;
	uint32_t outFifo[16];
	int outCount;
	// The running transfer.
	uint8_t ctr[16];
	uint8_t cbc[16];
	uint32_t assocLeft;
	uint32_t payloadLeft;
	// Words of the MAC still to come in (CCM decryption with the MAC from the write FIFO).
	int macWordsIn;
	bool macPending;
};

struct Sdmmc {
	uint16_t command;
	uint16_t portSelect;
	uint32_t argument;
	uint16_t stopAction;
	uint16_t blockCount;
	uint16_t blockCountLeft;
	uint16_t response[8];
	uint32_t irqStatus;
	uint32_t irqMask;
	uint16_t clockControl;
	uint16_t blockLength;
	uint16_t cardOption;
	uint32_t errorDetail;
	uint16_t cardIrqControl;
	uint16_t cardIrqStatus;
	uint16_t cardIrqMask;
	uint16_t dataControl;
	uint16_t softReset;
	uint16_t data32Irq;
	uint16_t blockLength32;
	uint16_t blockCount32;
	uint32_t extIrqStatus;
	uint32_t extIrqMask;
	// The data in flight: one block, and where the next one comes from or goes.
	uint8_t buffer[0x200];
	int bufferPos;
	int bufferLength;
	bool reading;
	bool writing;
	bool bufferReady;
	uint32_t address;
	// The eMMC: its state ("DSi SD/MMC Protocol: State"), address, status and pending ACMD.
	int state;
	uint16_t rca;
	uint32_t cardStatus;
	uint32_t cardBlockLength;
	bool appCommand;
	bool busy;
	// What the pending EV_SDMMC event does.
	int phase;
};

struct Dsi {
	uint8_t bios9[SIZE_DSI_BIOS];
	uint8_t bios7[SIZE_DSI_BIOS];
	// The SPI FLASH (Wifi calibration and user settings), 128K on the DSi, and its user settings as
	// loaded, which each start of a title begins from.
	uint8_t firmware[SIZE_DSI_FIRMWARE];
	uint8_t userSettings[0x200];
	// The eMMC image as the emulator works on it (the user's file is never written).
	uint8_t* nand;
	uint32_t nandSize;
	uint8_t cid[16];
	uint32_t consoleId[2];
	// What each camera sees (internal, external), from the frontend; NULL for test bars.
	uint32_t* cameraImage[2];
	int cameraWidth[2];
	int cameraHeight[2];
	// For save states: the eMMC's 512-byte sectors written since the title started, each with what it
	// held then (dsiNandWriting); nandOldSlot gives a sector's place in nandOld plus one, or 0.
	uint32_t* nandOldSlot;
	uint32_t* nandOldSector;
	uint8_t* nandOld;
	uint32_t nandOldCount;
	uint32_t nandOldCapacity;
	// Counts the eMMC writes (a DSi title's saves are files there), for ndsSaveWrites.
	uint32_t nandWrites;

	// System control (SCFG).
	uint16_t scfgRom;
	uint16_t scfgClock9;
	uint16_t scfgReset9;
	uint32_t scfgExt9;
	uint16_t scfgClock7;
	uint16_t scfgJtag;
	uint32_t scfgExt7;
	uint16_t scfgCard;
	uint16_t cardInsertDelay;
	uint16_t cardPowerOffDelay;
	uint16_t scfgWireless;

	// New shared WRAM: the 20 bank registers (A0-3, B0-7, C0-7), each side's MBK6-8, MBK9, and
	// the derived page maps.
	uint8_t mbkBank[20];
	uint32_t mbk9Local[3];
	uint32_t mbk7Local[3];
	uint32_t mbkProtect;
	uint8_t nwram[SIZE_NWRAM];
	int32_t map9[NWRAM_PAGES];
	int32_t map7[NWRAM_PAGES];

	uint32_t ndmaGlobal[2];
	struct Ndma ndma[2][4];
	bool ndmaPending[2][4];
	bool ndmaRunning;

	struct AesUnit aes;
	struct Sdmmc sd;

	// I2C and the BPTWL chip.
	uint8_t i2cData;
	uint8_t i2cControl;
	uint8_t i2cDevice;
	bool i2cHaveIndex;
	uint8_t i2cIndex;
	uint8_t bptwl[256];
	struct Aptina aptina[2];
	struct CameraUnit camera;

	uint8_t gpioOut;
	uint8_t gpioDirection;
	uint8_t gpioEdge;
	uint8_t gpioIrqEnable;
	uint16_t gpioWifi;
	uint16_t soundExt;
	uint32_t micControl;

	// The touchscreen/sound controller in DSi mode: page:index registers.
	bool tscDsiMode;
	uint8_t tscPage;
	uint8_t tscIndex;
	bool tscHaveIndex;
	bool tscRead;
	uint8_t tsc[256][128];
	bool penWasDown;

	// The ARM9's 134 MHz clock: half cycles not yet counted.
	int fastHalf;
};

// What a camera (0 internal, 1 external) sees, as 0RGB pixels; NULL for test bars. The emulator
// keeps a copy and scales it to the camera's output size.
bool dsiSetCameraImage(struct NDS*, int camera, const uint32_t* pixels, int width, int height);

// Setup: the DSi BIOSes (64K each; other sizes are refused), the SPI FLASH (128K) and the eMMC image
// (with no$gba's footer for the CID and the console ID).
bool dsiLoadSystem(struct NDS*, const uint8_t* bios9, size_t bios9Size, const uint8_t* bios7, size_t bios7Size, const uint8_t* firmware, size_t firmwareSize, const uint8_t* nand, size_t nandSize);
void dsiReset(struct NDS*);
// Before the eMMC's bytes from offset change, while a title runs: their sectors' contents are kept
// as they were when it started. dsiNandMark makes the eMMC as it is now that starting point (after
// the boot has installed the title).
void dsiNandWriting(struct Dsi*, uint32_t offset, uint32_t length);
void dsiNandMark(struct Dsi*);
void dsiRemapWram(struct Dsi*);
// Starts a DSi title as the launcher would (direct boot), in place of cartDirectBoot.
void dsiDirectBoot(struct NDS*);
// Online play for a DSi title: the console's settings allow it.
void dsiAllowNetwork(struct NDS*);
// A DSi title's public.sav (0) or private.sav (1) on the eMMC, as a copy to free.
uint8_t* dsiTitleSave(struct NDS*, int which, uint32_t* size);

// The new memory and I/O.
uint8_t* dsiWram9(struct NDS*, uint32_t address);
uint8_t* dsiWram7(struct NDS*, uint32_t address);
bool dsiWram9Mapped(const struct NDS*, uint32_t address);
bool dsiWram7Mapped(const struct NDS*, uint32_t address);
bool dsiIo9Read(struct NDS*, uint32_t address, int size, uint32_t* value);
bool dsiIo9Write(struct NDS*, uint32_t address, uint32_t value, int size);
bool dsiIo7Read(struct NDS*, uint32_t address, int size, uint32_t* value);
bool dsiIo7Write(struct NDS*, uint32_t address, uint32_t value, int size);
uint32_t dsiMainMask(const struct NDS*);

void ndsRequestIrq7Ext(struct NDS*, uint32_t flags2);

// NDMA.
uint32_t ndmaRead(struct NDS*, bool arm9, uint32_t offset);
void ndmaWrite(struct NDS*, bool arm9, uint32_t offset, uint32_t value, uint32_t mask);
void ndmaTrigger(struct NDS*, bool arm9, int mode);
// The DSi microphone port (dsimic.c).
void dsiMicUpdate(struct NDS*);
void dsiMicEvent(struct NDS*, int64_t when);
uint16_t dsiMicControl(const struct NDS*);
void dsiMicWriteControl(struct NDS*, uint16_t value);
uint32_t dsiMicReadData(struct NDS*);
bool dsiMicDataRequest(const struct NDS*);
void dsiMicDestroy(struct NDS*);
size_t dsiMicStateSize(void);
void dsiMicStateSave(const struct NDS*, uint8_t* at);
void dsiMicStateLoad(struct NDS*, const uint8_t* at);
// Whether an ARM7 device's data request for an NDMA start mode is up right now.
bool ndmaRequestLevel(struct NDS*, bool arm9, int mode);

// AES.
uint32_t aesRead(struct NDS*, uint32_t address, int size);
void aesWrite(struct NDS*, uint32_t address, uint32_t value, int size);
// Writes a slot's key words as the hardware would see them (used by the boot too).
void aesSetKeyBytes(struct NDS*, int slot, int which, const uint8_t bytes[16]);
bool aesDataRequest(const struct NDS*, bool output);

// SD/MMC.
void aptinaReset(struct Aptina*);
// One I2C byte for camera 0 (device 7Ah) or 1 (78h): start says it follows the device byte.
uint8_t aptinaTransfer(struct NDS*, int camera, uint8_t value, bool read, bool start);
uint32_t cameraRead(struct NDS*, uint32_t address, int size);
void cameraWrite(struct NDS*, uint32_t address, uint32_t value, int size);
void cameraEvent(struct NDS*);
bool cameraDataRequest(const struct NDS*);

uint32_t sdmmcRead(struct NDS*, struct Sdmmc*, uint32_t address, int size);
void sdmmcWrite(struct NDS*, struct Sdmmc*, uint32_t address, uint32_t value, int size);
void sdmmcEvent(struct NDS*, struct Sdmmc*);
void sdmmcReset(struct Sdmmc*);
void sdmmcCardIrq(struct NDS*, struct Sdmmc*, bool asking, uint16_t oldMask);
bool sdmmcDataRequest(const struct Sdmmc*);

// The DSi's own wifi chip (dsiwifi.c): its controller's registers, and whether that asks for DMA.
uint32_t dsiWifiRead(struct NDS*, uint32_t address, int size);
void dsiWifiWrite(struct NDS*, uint32_t address, uint32_t value, int size);
bool dsiWifiDataRequest(const struct NDS*);
void dsiWifiEvent(struct NDS*, int64_t when);
void dsiWifiDestroy(struct NDS*);
// The controller's side of the chip (sdmmc.c): when it next has something to do; a command (false
// when the chip doesn't answer); the data of a CMD53 and how much of it is left; the chip's interrupt.
void dsiWifiArm(struct NDS*, int64_t when);
bool dsiWifiCommand(struct NDS*, int index, uint32_t argument, uint32_t* answer);
int dsiWifiTake(struct NDS*, uint8_t* out, int length);
void dsiWifiGive(struct NDS*, const uint8_t* data, int length);
uint32_t dsiWifiLeft(const struct NDS*);
bool dsiWifiAsking(const struct NDS*);
// The network's side (online.c): a packet for the console; whether there is room for one.
void dsiWifiDeliver(struct NDS*, const uint8_t* to, const uint8_t* from, uint16_t type, const uint8_t* data, size_t size);
bool dsiWifiRoom(const struct NDS*);
// Save states: a section once a title has used the chip (0 before), of dsiWifiStateRoom bytes.
size_t dsiWifiStateSize(const struct NDS*);
size_t dsiWifiStateRoom(void);
void dsiWifiStateSave(const struct NDS*, uint8_t* at);
void dsiWifiStateLoad(struct NDS*, const uint8_t* at);

#endif
