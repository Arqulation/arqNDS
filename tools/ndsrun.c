/* Copyright (c) 2026 Magnominus
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 * Licensed under the GNU General Public License, version 2 or (at your option) any later version: see LICENSE. */
#define _POSIX_C_SOURCE 200809L
#ifdef __APPLE__
// mkdtemp, which macOS's headers otherwise leave out
#define _DARWIN_C_SOURCE
#endif
#include "nds.h"
#include "dsi.h"

#include "cart.h"
#include "spu.h"
#include "gpu3d-scene.h"
#include "video.h"
#include "link.h"
#include "script.h"
#include "online.h"

#if defined(ARQ_NDS_GPU)
#include "gfx-egl.h"
#include "gfx-vulkan.h"
#include "gpu/gpu.h"
#endif

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

// Runs a game without a frontend: ndsrun <bios dir> <game.nds> <frames> [options]
//   --ppm-every N PREFIX   both screens (top over bottom) every N frames, as PREFIX-FFFFF.ppm
//   --hash                 a hash of both screens per frame
//   --keys "F:KEYS:N,..."  hold KEYS (letters a b s S r l u d R L x y) from frame F for N frames
//   --touch "F:X:Y:N,..."  touch X,Y from frame F for N frames (--keys and --touch given again add to
//                          the list)
//   --status               where both CPUs are at the end
//   --save FILE            the save: loaded when the file is there, written at the end
//   --save-private FILE    a DSi title's private.sav, the same way
//   --save-nand FILE       the DSi eMMC image as the run left it (without no$gba's footer)
//   --camera N FILE        what DSi camera N (0 internal, 1 external) sees, a binary PPM
//   --dsi                  a DSi-enhanced game runs on a DSi (DSi titles always do)
//   --dump9 ADDR LEN FILE  the ARM9's view of memory at the end
//   --dump7 ADDR LEN FILE  the ARM7's view of memory at the end
//   --wav FILE             the sound, 16-bit stereo at the mixer's rate
//   --save-state F FILE    a save state of the machine after F frames
//   --load-state FILE      starts from a save state (at its frame) instead of the game's start
//   --record FILE          records an input movie (movie.c) from where the run starts: its state, then
//                          each frame's input
//   --play FILE            plays an input movie back: starts from its state, with its input (the
//                          options that give input do nothing), and prints the frame it ended at
//   --online DNS           online play through the access point (src/online.c), DNS "wiimmfi", "system"
//                          or an IPv4 address; frames then come at the console's speed
//   --lua FILE             runs a Lua script (src/script.c); what it draws shows in --ppm-every's
//                          pictures, not in --hash
//   --gdb PORT             the debugger (src/debug.c): GDB attaches to the ARM9 on PORT and the ARM7
//                          on PORT + 1 ("target remote :PORT"); without --fast
//   --load-after N         first runs N frames from the game's start, untouched, as a netplay client
//                          does before it is sent the host's state
//   --language N           the firmware's language (0 Japanese ... 6 Chinese; -1, the default, auto)
//   --blow "F:N,..."       noise into the microphone from frame F for N frames, as when blowing into it
//   --lid "F:N,..."        the lid closed from frame F for N frames
//   --rumble               a Rumble Pak in the GBA slot; how often its motor switched is printed at the end
//   --sd FILE              the SD card for homebrew with a DLDI stub, made blank if there is none
//   --sunlight N           the light (0-10) on the solar sensor of a GBA cartridge (--gba) that has one
//   --guitar FRETS         the Guitar Grip in the GBA slot, its frets (bits 0-3 green, red, yellow, blue) held
//   --memory-pak           the Memory Expansion Pak in the GBA slot
//   --paddle STEPS         the Paddle in the GBA slot, turned STEPS (of 4096 a turn) each frame
//   --piano KEYS           the Piano in the GBA slot, its keys (bit 0 low C ... bit 12 high C) held
//   --gba FILE             a GBA cartridge in the GBA slot, with FILE.sav as its save (written back if changed)
//   --cheat "CODES"        an Action Replay DS cheat (lines of two hex words), given again for more
//   --owner "NAME:C:M:D"   the owner's nickname, favorite color (0-15), birthday month and day in the
//                          console's settings (an empty or -1 field keeps the firmware's)
//   --time                 how long each frame took to run: the mean, median, 95th percentile and worst
//   --time-from F          the same, counting only frames from F on (past a game's start)
//                          Both also give the processor time per frame: this thread's (the CPUs and
//                          what runs with them) and the whole program's (with the drawing threads).
//   --interpolation N      smooths what is heard (spu.h's SPU_INTERPOLATE_ order: 0 none, 1 linear,
//                          2 cosine, 3 cubic, 4 gaussian)
//   --late                 One Frame Late: each frame gives the picture of the one before
//   --frame-skip N         draws one frame in N + 1: --hash and --ppm-every give only frames drawn
//   --link FILE            local wireless with the other copies on the channel in FILE (link.c)
//   --link-wait N          with a link, starts once N copies are on it
//   --link-host PORT       local wireless over the network: takes other copies in on PORT (0: 7474)
//   --link-join ADDRESS    joins a copy hosting at ADDRESS (host or host:port; auto: the first one on
//                          the local network)
//   --together ... --guest ...  runs two copies linked on a channel of their own: A with the options
//                          before --guest, B with the shared ones and those after it (--game FILE for
//                          another game, --keys, --touch, --power-on ... its own); pictures as PREFIX-a
//                          and PREFIX-b, output marked A: and B:, wifi logs merged in channel time
//   --runahead N           runs ahead as a frontend does: each frame unseen, a state saved, N frames
//                          more (the last one seen), and the state loaded again. --wav and the states
//                          are the real frames'; --hash and --ppm-every show the seen frame, N ahead
//   --gpu vulkan|gl        draws the 3D frames on the GPU (src/gpu), with Vulkan or GL (a GLES 3.0
//                          context of EGL's own, with no window), at --scale N times the resolution
//   --texture-scale N      with --gpu, the textures upscaled 2 or 4 times (Scale2x)
//   --texture-xbr          with --texture-scale, upscaled with the xBR-style filter instead
//   --picture              with --gpu, --ppm-every gives the GPU's picture of the two screens (top over
//                          bottom) at its resolution, as the frontends show it, captures included

static double clockMilliseconds(clockid_t clock) {
	struct timespec t;
	clock_gettime(clock, &t);
	return (double) t.tv_sec * 1e3 + (double) t.tv_nsec / 1e6;
}

static double milliseconds(void) {
	return clockMilliseconds(CLOCK_MONOTONIC);
}

static int compareTimes(const void* a, const void* b) {
	double const x = *(const double*) a, y = *(const double*) b;
	return (x > y) - (x < y);
}

static uint8_t* readFile(const char* path, size_t* size) {
	FILE* f = fopen(path, "rb");
	if (!f) {
		return NULL;
	}
	fseek(f, 0, SEEK_END);
	long n = ftell(f);
	fseek(f, 0, SEEK_SET);
	uint8_t* data = malloc(n > 0 ? (size_t) n : 1);
	if (data && fread(data, 1, (size_t) n, f) != (size_t) n) {
		free(data);
		data = NULL;
	}
	fclose(f);
	*size = (size_t) n;
	return data;
}

static uint8_t* systemFile(const char* dir, const char* name, size_t* size) {
	char path[4096];
	snprintf(path, sizeof(path), "%s/%s", dir, name);
	return readFile(path, size);
}

// A binary PPM (P6, 8-bit) as 0RGB pixels.
static uint32_t* readPpm(const char* path, int* width, int* height) {
	size_t size;
	uint8_t* data = readFile(path, &size);
	if (!data) {
		return NULL;
	}
	int fields[3], got = 0;
	size_t at = 2;
	while (data && size > 2 && !memcmp(data, "P6", 2) && got < 3 && at < size) {
		if (data[at] == '#') {
			while (at < size && data[at] != '\n') {
				++at;
			}
		} else if (data[at] >= '0' && data[at] <= '9') {
			fields[got] = 0;
			while (at < size && data[at] >= '0' && data[at] <= '9') {
				fields[got] = fields[got] * 10 + (data[at++] - '0');
			}
			++got;
			continue;
		}
		++at;
	}
	// One whitespace byte separates the header from the pixels.
	++at;
	uint32_t* pixels = NULL;
	if (got == 3 && fields[2] == 255 && fields[0] > 0 && fields[1] > 0 && fields[0] <= 4096 && fields[1] <= 4096 && at + (size_t) fields[0] * (size_t) fields[1] * 3 <= size) {
		pixels = malloc((size_t) fields[0] * (size_t) fields[1] * sizeof(uint32_t));
		for (size_t i = 0; pixels && i < (size_t) fields[0] * (size_t) fields[1]; ++i) {
			const uint8_t* p = data + at + i * 3;
			pixels[i] = (uint32_t) p[0] << 16 | (uint32_t) p[1] << 8 | p[2];
		}
		*width = fields[0];
		*height = fields[1];
	}
	free(data);
	return pixels;
}

static uint64_t hashScreens(const struct NDS* nds) {
	uint64_t h = 1469598103934665603ull;
	for (int i = 0; i < NDS_WIDTH * NDS_HEIGHT; ++i) {
		h = (h ^ ndsPicture(nds, false)[i]) * 1099511628211ull;
	}
	for (int i = 0; i < NDS_WIDTH * NDS_HEIGHT; ++i) {
		h = (h ^ ndsPicture(nds, true)[i]) * 1099511628211ull;
	}
	return h;
}

static void writePpm(const struct NDS* nds, const char* prefix, unsigned frame) {
	char path[4096];
	snprintf(path, sizeof(path), "%s-%05u.ppm", prefix, frame);
	FILE* f = fopen(path, "wb");
	if (!f) {
		return;
	}
	fprintf(f, "P6\n256 384\n255\n");
	for (int s = 0; s < 2; ++s) {
		const uint32_t* screen = ndsPicture(nds, s);
		// A script's drawing over it (the hash leaves it out).
		const uint32_t* over = ndsScriptOverlay(s);
		for (int i = 0; i < NDS_WIDTH * NDS_HEIGHT; ++i) {
			uint32_t c = screen[i];
			if (over && over[i] >> 24) {
				uint32_t const a = over[i] >> 24;
				uint32_t mixed = 0;
				for (int shift = 0; shift < 24; shift += 8) {
					mixed |= (((over[i] >> shift & 255) * a + (c >> shift & 255) * (255 - a)) / 255) << shift;
				}
				c = mixed;
			}
			uint8_t rgb[3] = { (uint8_t) (c >> 16), (uint8_t) (c >> 8), (uint8_t) c };
			fwrite(rgb, 1, 3, f);
		}
	}
	fclose(f);
}

static uint16_t keyBits(const char* s, uint16_t* ext) {
	uint16_t k = 0;
	for (; *s && *s != ':'; ++s) {
		switch (*s) {
		case 'a': k |= 1; break;
		case 'b': k |= 2; break;
		case 's': k |= 4; break;
		case 'S': k |= 8; break;
		case 'r': k |= 16; break;
		case 'l': k |= 32; break;
		case 'u': k |= 64; break;
		case 'd': k |= 128; break;
		case 'R': k |= 256; break;
		case 'L': k |= 512; break;
		case 'x': *ext |= 1; break;
		case 'y': *ext |= 2; break;
		}
	}
	return k;
}

// A list option given again: the lists joined.
static const char* addToList(const char* list, const char* more) {
	if (!list) {
		return more;
	}
	size_t const a = strlen(list), b = strlen(more);
	char* joined = malloc(a + b + 2);
	if (!joined) {
		return list;
	}
	memcpy(joined, list, a);
	joined[a] = ',';
	memcpy(joined + a + 1, more, b + 1);
	return joined;
}

// Writes the end of a recorded movie, and says where one played back ended.
static void movieDone(void) {
	if (ndsMovieMode(NULL) == NDS_MOVIE_ENDED) {
		fprintf(stderr, "the movie ended after %ld frames\n", ndsMovieFrame(NULL));
	}
	ndsMovieStop(NULL);
}

// ---- Together: two linked copies from one run (--together ... --guest ...)

// Options each copy has for itself (and the number of values each takes); the rest both share.
static int ownOption(const char* option) {
	static const struct { const char* name; int values; } own[] = {
		{ "--keys", 1 }, { "--touch", 1 }, { "--blow", 1 }, { "--lid", 1 }, { "--record", 1 }, { "--play", 1 }, { "--gdb", 1 },
		{ "--lua", 1 }, { "--save", 1 }, { "--save-nand", 1 }, { "--save-private", 1 }, { "--save-state", 2 },
		{ "--load-state", 1 }, { "--load-after", 1 }, { "--wav", 1 }, { "--dump9", 3 }, { "--dump7", 3 },
		{ "--power-on", 0 }, { "--game", 1 }, { "--camera", 2 },
		{ "--link", 1 }, { "--link-wait", 1 }, { "--link-host", 1 }, { "--link-join", 1 },
	};
	for (size_t i = 0; i < sizeof(own) / sizeof(own[0]); ++i) {
		if (!strcmp(option, own[i].name)) {
			return own[i].values;
		}
	}
	return -1;
}

// How many values a shared option takes (those ndsrun knows with values; others none).
static int optionValues(const char* option) {
	static const struct { const char* name; int values; } with[] = {
		{ "--ppm-every", 2 }, { "--gba", 1 }, { "--sd", 1 }, { "--guitar", 1 }, { "--paddle", 1 }, { "--piano", 1 },
		{ "--sunlight", 1 }, { "--time-from", 1 }, { "--frame-skip", 1 }, { "--runahead", 1 }, { "--online", 1 },
		{ "--gpu", 1 }, { "--scale", 1 }, { "--language", 1 }, { "--cheat", 1 }, { "--owner", 1 },
		{ "--interpolation", 1 }, { "--texture-scale", 1 },
	};
	for (size_t i = 0; i < sizeof(with) / sizeof(with[0]); ++i) {
		if (!strcmp(option, with[i].name)) {
			return with[i].values;
		}
	}
	int const own = ownOption(option);
	return own > 0 ? own : 0;
}

// A log line's time: "[A 123] ..." (stamped by wifi.c), else none (-1).
static long long lineTime(const char* line) {
	long long t;
	char tag;
	return sscanf(line, "[%c %lld]", &tag, &t) == 2 ? t : -1;
}

// The copies' logs, one line after another by channel time; an unstamped line keeps its place after
// the line before it.
static void mergeLogs(FILE* a, FILE* b, FILE* out) {
	FILE* in[2] = { a, b };
	char* line[2] = { NULL, NULL };
	size_t size[2] = { 0, 0 };
	bool have[2] = { false, false };
	long long t[2] = { 0, 0 };
	for (;;) {
		for (int i = 0; i < 2; ++i) {
			if (!have[i] && in[i] && getline(&line[i], &size[i], in[i]) > 0) {
				have[i] = true;
				long long const s = lineTime(line[i]);
				t[i] = s >= 0 ? s : t[i];
			}
		}
		if (!have[0] && !have[1]) {
			break;
		}
		int const i = !have[0] ? 1 : !have[1] ? 0 : t[1] < t[0] ? 1 : 0;
		if (lineTime(line[i]) < 0) {
			fprintf(out, "[%c] ", 'A' + i);
		}
		fputs(line[i], out);
		have[i] = false;
	}
	free(line[0]);
	free(line[1]);
}

static pid_t startCopy(char** args, char tag, const char* errPath, const char* outPath) {
	pid_t const pid = fork();
	if (pid == 0) {
		char value[2] = { tag, 0 };
		setenv("NDS_TAG", value, 1);
		if (!freopen(errPath, "w", stderr) || !freopen(outPath, "w", stdout)) {
			_exit(1);
		}
		execv("/proc/self/exe", args);
		_exit(1);
	}
	return pid;
}

// Runs this command as two copies on a channel of their own: A with the options before --guest, B with
// the shared ones and those after it (--game FILE for another game). A picture prefix gets -a and -b.
// Their output comes after, each line marked, and their logs merged in channel time.
static int together(int argc, char** argv) {
	int guest = argc;
	for (int i = 4; i < argc; ++i) {
		if (!strcmp(argv[i], "--guest")) {
			guest = i;
			break;
		}
	}
	char dir[] = "/tmp/arqnds-together-XXXXXX";
	if (!mkdtemp(dir)) {
		fprintf(stderr, "--together: can't make a folder for the channel\n");
		return 1;
	}
	char channel[64], errA[64], errB[64], outA[64], outB[64];
	snprintf(channel, sizeof(channel), "%s/channel", dir);
	snprintf(errA, sizeof(errA), "%s/a.err", dir);
	snprintf(errB, sizeof(errB), "%s/b.err", dir);
	snprintf(outA, sizeof(outA), "%s/a.out", dir);
	snprintf(outB, sizeof(outB), "%s/b.out", dir);
	char* a[256];
	char* b[256];
	int na = 0, nb = 0;
	static char prefixA[1024], prefixB[1024];
	a[na++] = b[nb++] = argv[0];
	a[na++] = b[nb++] = argv[1];
	a[na++] = argv[2];
	int const gameAt = nb++;
	b[gameAt] = argv[2];
	a[na++] = b[nb++] = argv[3];
	for (int i = 4; i < guest && na < 240; ++i) {
		if (!strcmp(argv[i], "--together")) {
			continue;
		}
		int const values = optionValues(argv[i]);
		bool const own = ownOption(argv[i]) >= 0;
		if (!strcmp(argv[i], "--ppm-every") && i + 2 < guest) {
			snprintf(prefixA, sizeof(prefixA), "%s-a", argv[i + 2]);
			snprintf(prefixB, sizeof(prefixB), "%s-b", argv[i + 2]);
			a[na++] = b[nb++] = argv[i];
			a[na++] = b[nb++] = argv[i + 1];
			a[na++] = prefixA;
			b[nb++] = prefixB;
			i += 2;
			continue;
		}
		for (int k = 0; k <= values && i + k < guest; ++k) {
			a[na++] = argv[i + k];
			if (!own) {
				b[nb++] = argv[i + k];
			}
		}
		i += values;
	}
	for (int i = guest + 1; i < argc && nb < 240; ++i) {
		if (!strcmp(argv[i], "--game") && i + 1 < argc) {
			b[gameAt] = argv[++i];
			continue;
		}
		b[nb++] = argv[i];
	}
	char* const linkArgs[] = { "--link", channel, "--link-wait", "2" };
	for (int k = 0; k < 4; ++k) {
		a[na++] = linkArgs[k];
		b[nb++] = linkArgs[k];
	}
	a[na] = b[nb] = NULL;
	pid_t const pa = startCopy(a, 'A', errA, outA);
	pid_t const pb = startCopy(b, 'B', errB, outB);
	int statusA = 1, statusB = 1;
	waitpid(pa, &statusA, 0);
	waitpid(pb, &statusB, 0);
	FILE* const fa = fopen(errA, "r");
	FILE* const fb = fopen(errB, "r");
	mergeLogs(fa, fb, stderr);
	for (int i = 0; i < 2; ++i) {
		FILE* const out = fopen(i ? outB : outA, "r");
		char* line = NULL;
		size_t size = 0;
		while (out && getline(&line, &size, out) > 0) {
			printf("%c: %s", 'A' + i, line);
		}
		free(line);
		if (out) {
			fclose(out);
		}
	}
	if (fa) {
		fclose(fa);
	}
	if (fb) {
		fclose(fb);
	}
	const char* const files[] = { channel, errA, errB, outA, outB };
	for (size_t i = 0; i < 5; ++i) {
		unlink(files[i]);
	}
	rmdir(dir);
	bool const ok = WIFEXITED(statusA) && WEXITSTATUS(statusA) == 0 && WIFEXITED(statusB) && WEXITSTATUS(statusB) == 0;
	return ok ? 0 : 1;
}

int main(int argc, char** argv) {
	int textureScale = 1;
	bool textureSmooth = false;
	bool picture = false;
	bool dsiConsole = false;
	bool powerOn = false;
	if (argc < 4) {
		fprintf(stderr, "usage: %s <bios dir> <game.nds> <frames> [--ppm-every N PREFIX] [--hash] [--keys ...] [--touch ...] [--status] [--fast] [--link FILE] [--link-host PORT] [--link-join ADDRESS] [--together ... --guest ...] [--record FILE] [--play FILE] [--gdb PORT] [--lua FILE] [--online DNS]\n", argv[0]);
		return 1;
	}
	for (int i = 4; i < argc; ++i) {
		if (!strcmp(argv[i], "--together")) {
			return together(argc, argv);
		}
	}
	if (getenv("NDS_TAG")) {
		ndsDebug.tag = getenv("NDS_TAG")[0];
	}
	size_t n9, n7, nf, nr;
	uint8_t* bios9 = systemFile(argv[1], "bios9.bin", &n9);
	uint8_t* bios7 = systemFile(argv[1], "bios7.bin", &n7);
	uint8_t* firmware = systemFile(argv[1], "firmware.bin", &nf);
	uint8_t* rom = readFile(argv[2], &nr);
	long frames = atol(argv[3]);
	long every = 0;
	const char* prefix = NULL;
	const char* keys = NULL;
	const char* touch = NULL;
	const char* blow = NULL;
	const char* lid = NULL;
	bool hash = false, status = false, fast = false, rumble = false, timing = false;
	int interpolation = 0;
	const char* gbaFile = NULL;
	const char* sdFile = NULL;
	int guitarFrets = -1;
	int paddleSteps = 0, pianoKeys = -1;
	bool memoryPak = false, paddle = false;
	int sunlight = 0;
	long timeFrom = 0;
	int frameSkip = 0;
	int runahead = 0;
	const char* movieOut = NULL;
	int gdbPort = 0;
	const char* luaPath = NULL;
	const char* onlineDns = NULL;
	const char* movieIn = NULL;
	const char* gpuName = NULL;
	int scale = 1;
	int language = NDS_LANGUAGE_AUTO;
	const char* cheats[64];
	int cheatCount = 0;
	struct NdsOwner owner = { .color = -1 };
	const char* nandOut = NULL;
	const char* savePaths[2] = { NULL, NULL };
	const char* cameraPaths[2] = { NULL, NULL };
	uint32_t dumpAddress = 0, dumpLength = 0;
	const char* dumpPath = NULL;
	bool dumpArm7 = false;
	FILE* wav = NULL;
	uint32_t wavBytes = 0;
	const char* stateOut = NULL;
	const char* linkPath = NULL;
	const char* linkJoinAddress = NULL;
	int linkHostPort = -1;
	int linkWait = 0;
	const char* stateIn = NULL;
	long loadAfter = 0;
	long stateAt = -1;
	for (int i = 4; i < argc; ++i) {
		if (!strcmp(argv[i], "--ppm-every") && i + 2 < argc) {
			every = atol(argv[++i]);
			prefix = argv[++i];
		} else if (!strcmp(argv[i], "--hash")) {
			hash = true;
		} else if (!strcmp(argv[i], "--keys") && i + 1 < argc) {
			keys = addToList(keys, argv[++i]);
		} else if (!strcmp(argv[i], "--blow") && i + 1 < argc) {
			blow = addToList(blow, argv[++i]);
		} else if (!strcmp(argv[i], "--lid") && i + 1 < argc) {
			lid = addToList(lid, argv[++i]);
		} else if (!strcmp(argv[i], "--touch") && i + 1 < argc) {
			touch = addToList(touch, argv[++i]);
		} else if ((!strcmp(argv[i], "--dump9") || !strcmp(argv[i], "--dump7")) && i + 3 < argc) {
			dumpArm7 = argv[i][6] == '7';
			dumpAddress = (uint32_t) strtoul(argv[++i], NULL, 16);
			dumpLength = (uint32_t) strtoul(argv[++i], NULL, 16);
			dumpPath = argv[++i];
		} else if (!strcmp(argv[i], "--wav") && i + 1 < argc) {
			wav = fopen(argv[++i], "wb");
			if (wav) {
				uint8_t header[44] = { 0 };
				fwrite(header, 1, 44, wav);
			}
		} else if (!strcmp(argv[i], "--save") && i + 1 < argc) {
			savePaths[NDS_SAVE_GAME] = argv[++i];
		} else if (!strcmp(argv[i], "--save-private") && i + 1 < argc) {
			savePaths[NDS_SAVE_PRIVATE] = argv[++i];
		} else if (!strcmp(argv[i], "--dsi")) {
			dsiConsole = true;
		} else if (!strcmp(argv[i], "--camera") && i + 2 < argc) {
			int const camera = atoi(argv[++i]) ? 1 : 0;
			cameraPaths[camera] = argv[++i];
		} else if (!strcmp(argv[i], "--save-nand") && i + 1 < argc) {
			nandOut = argv[++i];
		} else if (!strcmp(argv[i], "--save-state") && i + 2 < argc) {
			stateAt = atol(argv[++i]);
			stateOut = argv[++i];
		} else if (!strcmp(argv[i], "--load-state") && i + 1 < argc) {
			stateIn = argv[++i];
		} else if (!strcmp(argv[i], "--load-after") && i + 1 < argc) {
			loadAfter = atol(argv[++i]);
		} else if (!strcmp(argv[i], "--status")) {
			status = true;
		} else if (!strcmp(argv[i], "--power-on")) {
			powerOn = true;
		} else if (!strcmp(argv[i], "--fast")) {
			fast = true;
		} else if (!strcmp(argv[i], "--interpolation") && i + 1 < argc) {
			interpolation = atoi(argv[++i]);
		} else if (!strcmp(argv[i], "--late")) {
			ndsLatePicture(true);
		} else if (!strcmp(argv[i], "--frame-skip") && i + 1 < argc) {
			frameSkip = atoi(argv[++i]);
		} else if (!strcmp(argv[i], "--runahead") && i + 1 < argc) {
			runahead = atoi(argv[++i]);
		} else if (!strcmp(argv[i], "--gpu") && i + 1 < argc) {
			gpuName = argv[++i];
		} else if (!strcmp(argv[i], "--texture-scale") && i + 1 < argc) {
			textureScale = atoi(argv[++i]);
		} else if (!strcmp(argv[i], "--texture-xbr")) {
			textureSmooth = true;
		} else if (!strcmp(argv[i], "--picture")) {
			picture = true;
		} else if (!strcmp(argv[i], "--scale") && i + 1 < argc) {
			scale = atoi(argv[++i]);
		} else if (!strcmp(argv[i], "--language") && i + 1 < argc) {
			language = atoi(argv[++i]);
		} else if (!strcmp(argv[i], "--memory-pak")) {
			memoryPak = true;
		} else if (!strcmp(argv[i], "--paddle") && i + 1 < argc) {
			paddle = true;
			paddleSteps = atoi(argv[++i]);
		} else if (!strcmp(argv[i], "--piano") && i + 1 < argc) {
			pianoKeys = (int) strtol(argv[++i], NULL, 0);
		} else if (!strcmp(argv[i], "--rumble")) {
			rumble = true;
		} else if (!strcmp(argv[i], "--sd") && i + 1 < argc) {
			sdFile = argv[++i];
		} else if (!strcmp(argv[i], "--gba") && i + 1 < argc) {
			gbaFile = argv[++i];
		} else if (!strcmp(argv[i], "--sunlight") && i + 1 < argc) {
			sunlight = atoi(argv[++i]);
		} else if (!strcmp(argv[i], "--guitar") && i + 1 < argc) {
			guitarFrets = atoi(argv[++i]);
		} else if (!strcmp(argv[i], "--owner") && i + 1 < argc) {
			char text[128];
			snprintf(text, sizeof(text), "%s", argv[++i]);
			char* fields[4] = { text, NULL, NULL, NULL };
			for (int f = 1; f < 4 && fields[f - 1]; ++f) {
				char* colon = strchr(fields[f - 1], ':');
				fields[f] = colon ? colon + 1 : NULL;
				if (colon) {
					*colon = 0;
				}
			}
			snprintf(owner.name, sizeof(owner.name), "%.63s", fields[0]);
			owner.color = fields[1] && *fields[1] ? atoi(fields[1]) : -1;
			owner.month = fields[2] && *fields[2] ? atoi(fields[2]) : 0;
			owner.day = fields[3] && *fields[3] ? atoi(fields[3]) : 0;
		} else if (!strcmp(argv[i], "--cheat") && i + 1 < argc && cheatCount < 64) {
			cheats[cheatCount++] = argv[++i];
		} else if (!strcmp(argv[i], "--time")) {
			timing = true;
		} else if (!strcmp(argv[i], "--online") && i + 1 < argc) {
			onlineDns = argv[++i];
		} else if (!strcmp(argv[i], "--lua") && i + 1 < argc) {
			luaPath = argv[++i];
		} else if (!strcmp(argv[i], "--gdb") && i + 1 < argc) {
			gdbPort = atoi(argv[++i]);
		} else if (!strcmp(argv[i], "--record") && i + 1 < argc) {
			movieOut = argv[++i];
		} else if (!strcmp(argv[i], "--play") && i + 1 < argc) {
			movieIn = argv[++i];
		} else if (!strcmp(argv[i], "--link") && i + 1 < argc) {
			linkPath = argv[++i];
		} else if (!strcmp(argv[i], "--link-host") && i + 1 < argc) {
			linkHostPort = atoi(argv[++i]);
		} else if (!strcmp(argv[i], "--link-join") && i + 1 < argc) {
			linkJoinAddress = argv[++i];
		} else if (!strcmp(argv[i], "--link-wait") && i + 1 < argc) {
			linkWait = atoi(argv[++i]);
		} else if (!strcmp(argv[i], "--time-from") && i + 1 < argc) {
			timing = true;
			timeFrom = atol(argv[++i]);
		}
	}
	if (!rom) {
		fprintf(stderr, "can't read the game\n");
		return 1;
	}
	if (!bios9 || !bios7 || !firmware) {
		fprintf(stderr, "built in: %s%s%s\n", bios9 ? "" : " bios9", bios7 ? "" : " bios7", firmware ? "" : " firmware");
	}
	struct NDS* nds = ndsCreate();
	if (nds) {
		ndsSetFast(nds, fast);
		spuSetInterpolation(nds, interpolation);
		ndsSetLanguage(nds, language);
		ndsSetOwner(nds, &owner);
		ndsSetSlot2(nds, rumble ? NDS_SLOT2_RUMBLE : guitarFrets >= 0 ? NDS_SLOT2_GUITAR : memoryPak ? NDS_SLOT2_MEMORY
		    : paddle ? NDS_SLOT2_PADDLE : pianoKeys >= 0 ? NDS_SLOT2_PIANO : NDS_SLOT2_EMPTY);
		if (guitarFrets >= 0) {
			ndsSetGuitarFrets(nds, (unsigned) guitarFrets);
		}
		if (pianoKeys >= 0) {
			ndsSetPianoKeys(nds, (unsigned) pianoKeys);
		}
		if (gbaFile) {
			size_t gn = 0, sn = 0;
			char savePath[4096];
			snprintf(savePath, sizeof(savePath), "%s.sav", gbaFile);
			uint8_t* gba = readFile(gbaFile, &gn);
			uint8_t* gbaSave = readFile(savePath, &sn);
			if (!gba || !ndsSetGbaCart(nds, gba, gn, gbaSave, sn)) {
				fprintf(stderr, "can't read the GBA cartridge %s\n", gbaFile);
				return 1;
			}
			free(gba);
			free(gbaSave);
			ndsSetSunlight(nds, sunlight);
		}
	}
	if (!nds || !ndsLoadSystem(nds, bios9, n9, bios7, n7, firmware, nf)) {
		fprintf(stderr, "can't load the BIOSes and firmware (bios9.bin 4K, bios7.bin 16K, firmware.bin 256K)\n");
		return 1;
	}
	if (!ndsLoadGame(nds, rom, nr)) {
		fprintf(stderr, "can't load the game: %s\n", !bios7 && ndsNeedsBios7(rom, nr) ? "its secure area is encrypted, which needs bios7.bin" : "its header doesn't fit the file");
		return 1;
	}
	if (sdFile && ndsHasDldi(nds) && !ndsInsertSd(nds, sdFile)) {
		fprintf(stderr, "can't open or make the SD card %s\n", sdFile);
		return 1;
	}
	for (int i = 0; i < cheatCount; ++i) {
		if (!ndsCheatSet(nds, (unsigned) i, true, cheats[i])) {
			fprintf(stderr, "--cheat %d isn't Action Replay DS codes\n", i + 1);
			return 1;
		}
	}
#if defined(ARQ_NDS_GPU)
	GfxDevice* device = NULL;
	struct GfxEgl* egl = NULL;
	struct Gpu* gpu = NULL;
	GfxTexture* pictureTarget = NULL;
	GfxReadback* pictureRead = NULL;
#endif
	if (gpuName) {
#if defined(ARQ_NDS_GPU)
		char error[256] = "";
		if (!strcmp(gpuName, "vulkan")) {
			device = gfxVkCreate(&(struct GfxVkOptions) { .application = "ndsrun" }, error, sizeof(error));
		} else if (!strcmp(gpuName, "gl")) {
			egl = gfxEglCreate(false, error, sizeof(error));
			device = egl ? gfxEglDevice(egl, &(struct GfxGlOptions) { 0 }, error, sizeof(error)) : NULL;
		} else {
			snprintf(error, sizeof(error), "--gpu takes vulkan or gl");
		}
		gpu = device ? gpuCreate(device, scale, getenv("NDS_GPU_FAST") != NULL, error, sizeof(error)) : NULL;
		if (!gpu) {
			fprintf(stderr, "GPU renderer: %s\n", error);
			return 1;
		}
		if (textureScale > 1 && !gpuSetTextureScale(gpu, textureScale, textureSmooth)) {
			fprintf(stderr, "no room for upscaled textures\n");
		}
		fprintf(stderr, "GPU renderer on %s, at %dx\n", gfxCaps(device)->renderer, scale);
		struct Gpu3dRenderer const renderer = gpuRenderer(gpu);
		gpu3dSetRenderer(nds, &renderer);
		if (picture) {
			int const n = gpuScale(gpu);
			pictureTarget = gfxCreateTexture(device, &(struct GfxTextureInfo) { 256 * n, 384 * n, GFX_FORMAT_RGBA8, GFX_TEXTURE_TARGET, 1 });
			pictureRead = gfxCreateReadback(device, (size_t) 256 * n * 384 * n * 4);
			video2dKeep3dInfo(nds, true);
		}
#else
		fprintf(stderr, "built without the GPU renderer (ARQ_NDS_GPU)\n");
		return 1;
#endif
	}
	// The emulator keeps its own copy of the game.
	free(rom);
	free(bios9);
	free(bios7);
	free(firmware);
	// DSi titles run in DSi mode with the DSi files from the same folder, and with --dsi DSi-enhanced
	// games too.
	size_t d9, d7, df, dn;
	uint8_t* dsi9 = systemFile(argv[1], "dsi_bios9.bin", &d9);
	uint8_t* dsi7 = systemFile(argv[1], "dsi_bios7.bin", &d7);
	uint8_t* dsiFirmware = systemFile(argv[1], "dsi_firmware.bin", &df);
	uint8_t* dsiNand = systemFile(argv[1], "dsi_nand.bin", &dn);
	if (dsi9 && dsi7 && dsiFirmware && dsiNand && (nds->cart->rom[0x12] == 3 || dsiConsole)) {
		if (!dsiLoadSystem(nds, dsi9, d9, dsi7, d7, dsiFirmware, df, dsiNand, dn)) {
			fprintf(stderr, "the DSi files didn't load\n");
		}
	}
	for (int camera = 0; camera < 2; ++camera) {
		int width, height;
		uint32_t* pixels = cameraPaths[camera] ? readPpm(cameraPaths[camera], &width, &height) : NULL;
		if (cameraPaths[camera] && (!pixels || !dsiSetCameraImage(nds, camera, pixels, width, height))) {
			fprintf(stderr, "%s isn't a picture the camera can use\n", cameraPaths[camera]);
		}
		free(pixels);
	}
	free(dsi9);
	free(dsi7);
	free(dsiFirmware);
	free(dsiNand);
	nds->rtcBase = 946684800;
	extern uint32_t ndsWatch;
	if (getenv("NDS_WATCH")) {
		ndsWatch = (uint32_t) strtoul(getenv("NDS_WATCH"), NULL, 16);
	}
	for (int which = 0; which < 2; ++which) {
		size_t size;
		uint8_t* save = savePaths[which] ? readFile(savePaths[which], &size) : NULL;
		if (save && !ndsSetSave(nds, which, save, size)) {
			fprintf(stderr, "%s isn't a save this game can use, so it is left alone\n", savePaths[which]);
			savePaths[which] = NULL;
		}
		free(save);
	}
	if (powerOn) {
		if (!ndsPowerOn(nds)) {
			fprintf(stderr, "--power-on needs the console's BIOS and firmware; started the game directly\n");
		}
	} else {
		ndsReset(nds);
	}
	if (linkPath || linkHostPort >= 0 || linkJoinAddress) {
		char error[256];
		bool const joined = linkPath ? linkJoin(nds, linkPath, error, sizeof(error))
			: linkJoinNet(nds, linkHostPort >= 0, linkJoinAddress, linkHostPort, error, sizeof(error));
		if (!joined) {
			fprintf(stderr, "%s\n", error);
			return 1;
		}
		// --link-wait N: start once N copies are on the channel, so they all start at the same time.
		while (linkPeers(nds) < linkWait) {
			struct timespec const ms = {0, 1000000};
			nanosleep(&ms, NULL);
		}
	}
	long first = 0;
	if (stateIn) {
		for (long f = 0; f < loadAfter; ++f) {
			ndsRunFrame(nds);
		}
		size_t size;
		uint8_t* state = readFile(stateIn, &size);
		if (!state || !ndsLoadState(nds, state, size)) {
			fprintf(stderr, "%s isn't a state this game can load\n", stateIn);
			return 1;
		}
		free(state);
		first = (long) nds->frame;
	}
	if (onlineDns) {
		if (runahead > 0) {
			fprintf(stderr, "--online can't run with --runahead\n");
			return 1;
		}
		char error[256];
		if (!onlineStart(nds, !strcmp(onlineDns, "wiimmfi") ? ONLINE_WIIMMFI_DNS : onlineDns, error, sizeof(error))) {
			fprintf(stderr, "--online: %s\n", error);
			return 1;
		}
	}
	if (luaPath) {
		char error[512];
		if (!ndsScriptLoad(nds, luaPath, error, sizeof(error))) {
			fprintf(stderr, "--lua: %s\n", error);
			return 1;
		}
	}
	if (gdbPort > 0) {
		char error[256];
		if (!ndsDebugListen(nds, gdbPort, error, sizeof(error))) {
			fprintf(stderr, "--gdb: %s\n", error);
			return 1;
		}
		fprintf(stderr, "debugger: ARM9 on port %d, ARM7 on %d\n", gdbPort, gdbPort + 1);
	}
	if (movieOut || movieIn) {
		// Run-ahead goes back and runs frames again, which a movie would take as more frames.
		char error[256];
		if (runahead > 0) {
			fprintf(stderr, "a movie can't be recorded or played with --runahead\n");
			return 1;
		}
		if (movieIn ? !ndsMoviePlay(nds, movieIn, error, sizeof(error)) : !ndsMovieRecord(nds, movieOut, error, sizeof(error))) {
			fprintf(stderr, "%s: %s\n", movieIn ? movieIn : movieOut, error);
			return 1;
		}
		first = (long) nds->frame;
		atexit(movieDone);
	}
	// Run-ahead's state buffer, sized once as a frontend sizes it.
	size_t const aheadRoom = runahead > 0 ? ndsStateRoom(nds) : 0;
	uint8_t* ahead = runahead > 0 ? malloc(aheadRoom) : NULL;
	double aheadSave = 0, aheadLoad = 0;
	double* times = timing && frames >= first ? malloc((size_t) (frames - first + 1) * sizeof(double)) : NULL;
	size_t timed = 0;
	double threadStart = 0, processStart = 0;
	for (long f = first; f <= frames; ++f) {
		if (stateOut && f == stateAt) {
			size_t const size = ndsStateSize(nds);
			uint8_t* state = malloc(size);
			FILE* out = state && ndsSaveState(nds, state, size) ? fopen(stateOut, "wb") : NULL;
			if (out) {
				fwrite(state, 1, size, out);
				fclose(out);
			} else {
				fprintf(stderr, "the state wasn't written\n");
			}
			free(state);
		}
		if (f == frames) {
			break;
		}
		uint16_t held = 0, ext = 0;
		for (const char* p = keys; p && *p;) {
			long start = strtol(p, (char**) &p, 10);
			if (*p == ':') {
				++p;
			}
			uint16_t e = 0;
			uint16_t k = keyBits(p, &e);
			while (*p && *p != ':') {
				++p;
			}
			if (*p == ':') {
				++p;
			}
			long len = strtol(p, (char**) &p, 10);
			if (f >= start && f < start + len) {
				held |= k;
				ext |= e;
			}
			if (*p == ',') {
				++p;
			}
		}
		ndsSetKeys(nds, (uint16_t) (~held & 0x3FF), (uint16_t) (~ext & 3));
		bool touching = false;
		int tx = 0, ty = 0;
		for (const char* p = touch; p && *p;) {
			long start = strtol(p, (char**) &p, 10);
			long x = strtol(p + 1, (char**) &p, 10);
			long y = strtol(p + 1, (char**) &p, 10);
			long len = strtol(p + 1, (char**) &p, 10);
			if (f >= start && f < start + len) {
				touching = true;
				tx = (int) x;
				ty = (int) y;
			}
			if (*p == ',') {
				++p;
			}
		}
		ndsSetTouch(nds, touching, tx, ty);
		bool closed = false;
		for (const char* p = lid; p && *p;) {
			long start = strtol(p, (char**) &p, 10);
			long len = strtol(p + 1, (char**) &p, 10);
			closed |= f >= start && f < start + len;
			if (*p == ',') {
				++p;
			}
		}
		if (lid) {
			ndsSetLid(nds, closed);
		}
		bool blowing = false;
		for (const char* p = blow; p && *p;) {
			long start = strtol(p, (char**) &p, 10);
			long len = strtol(p + 1, (char**) &p, 10);
			blowing |= f >= start && f < start + len;
			if (*p == ',') {
				++p;
			}
		}
		if (blowing) {
			// Noise as loud as the microphone takes, from a fixed generator so runs repeat.
			static int16_t noise[600];
			static uint32_t seed = 1;
			for (int i = 0; i < 600; ++i) {
				seed = seed * 1103515245u + 12345u;
				noise[i] = (int16_t) ((int32_t) (seed >> 16 & 0xFFFF) - 0x8000);
			}
			ndsSetMicrophone(nds, noise, 600);
		}
		if (paddle) {
			ndsMovePaddle(nds, paddleSteps);
		}
		if (times && f == (timeFrom > first ? timeFrom : first)) {
			threadStart = clockMilliseconds(CLOCK_THREAD_CPUTIME_ID);
			processStart = clockMilliseconds(CLOCK_PROCESS_CPUTIME_ID);
		}
		// With frame skipping, frames from the first on are drawn every frameSkip + 1.
		bool const drawn = frameSkip <= 0 || (f - first) % (frameSkip + 1) == 0;
		if (frameSkip > 0) {
			ndsSkipFrame(nds, !drawn, (f + 1 - first) % (frameSkip + 1) != 0);
		}
		double const start = times ? milliseconds() : 0;
		if (runahead > 0) {
			ndsSkipFrame(nds, true, false);
		}
		ndsRunFrame(nds);
		// Online, at the console's own speed, so the network's round trips take the time they would.
		if (onlineDns) {
			static struct timespec next;
			struct timespec now;
			clock_gettime(CLOCK_MONOTONIC, &now);
			if (!next.tv_sec) {
				next = now;
			}
			next.tv_nsec += 16715000;
			if (next.tv_nsec >= 1000000000) {
				next.tv_nsec -= 1000000000;
				++next.tv_sec;
			}
			if (next.tv_sec > now.tv_sec || (next.tv_sec == now.tv_sec && next.tv_nsec > now.tv_nsec)) {
				nanosleep(&(struct timespec) { next.tv_sec - now.tv_sec - (next.tv_nsec < now.tv_nsec),
					(next.tv_nsec - now.tv_nsec + 1000000000) % 1000000000 }, NULL);
			}
		}
		if (wav) {
			fwrite(nds->audio, 4, (size_t) nds->audioCount, wav);
			wavBytes += (uint32_t) nds->audioCount * 4;
		}
		if (runahead > 0) {
			double const saveStart = milliseconds();
			if (!ahead || !ndsSaveState(nds, ahead, aheadRoom)) {
				fprintf(stderr, "frame %ld: the state outgrew its room (%zu bytes, now %zu)\n", f, aheadRoom, ndsStateSize(nds));
				return 1;
			}
			double const loadStart = milliseconds();
			if (times && f >= timeFrom) {
				aheadSave += loadStart - saveStart;
			}
			for (int k = 1; k <= runahead; ++k) {
#if defined(ARQ_NDS_GPU)
				if (pictureTarget) {
					// The unseen frame's capture, as libretro.c makes it.
					video2dSync(nds);
					gpuCapture(gpu, video2dCapture());
				}
#endif
				ndsSkipFrame(nds, k < runahead, k == runahead);
				ndsRunFrame(nds);
			}
			double const loadAt = milliseconds();
			if (!ndsLoadState(nds, ahead, aheadRoom)) {
				fprintf(stderr, "frame %ld: the state didn't load\n", f);
				return 1;
			}
			if (times && f >= timeFrom) {
				aheadLoad += milliseconds() - loadAt;
			}
		}
		if (times && f >= timeFrom) {
			times[timed++] = milliseconds() - start;
		}
		if (hash && (runahead > 0 ? drawn : ndsPictureFresh())) {
			printf("%ld %016llx\n", f, (unsigned long long) hashScreens(nds));
		}
		bool const shot = every && prefix && (f + 1) % every == 0 && drawn;
#if defined(ARQ_NDS_GPU)
		if (pictureTarget && drawn) {
			// The two screens stacked, as libretro.c's present gives them to gpuPicture.
			static uint32_t layout[384][256];
			memcpy(layout[0], ndsPicture(nds, false), sizeof(uint32_t) * NDS_WIDTH * NDS_HEIGHT);
			memcpy(layout[192], ndsPicture(nds, true), sizeof(uint32_t) * NDS_WIDTH * NDS_HEIGHT);
			int const top[3] = { 0, 0, 1 }, bottom[3] = { 0, 192, 1 }, copy[4] = { -1, 0, 0, 1 };
			gpuPicture(gpu, pictureTarget, gpuScale(gpu), layout[0], 256, 384, video2d3dInfo(), video2dSourceInfo(), video2dAffine(), top, bottom, copy, 0, NULL, 256);
			gpuCapture(gpu, video2dCapture());
			if (shot) {
				int const n = gpuScale(gpu);
				gfxReadTexture(device, pictureRead, pictureTarget, 0, 0, 256 * n, 384 * n);
				const uint8_t* px = gfxReadbackWait(device, pictureRead);
				char path[4096];
				snprintf(path, sizeof(path), "%s-%05u.ppm", prefix, (unsigned) (f + 1));
				FILE* out = px ? fopen(path, "wb") : NULL;
				if (out) {
					fprintf(out, "P6\n%d %d\n255\n", 256 * n, 384 * n);
					for (size_t i = 0; i < (size_t) 256 * n * 384 * n; ++i) {
						fwrite(px + i * 4, 1, 3, out);
					}
					fclose(out);
				}
			}
			continue;
		}
#endif
		if (shot) {
			writePpm(nds, prefix, (unsigned) (f + 1));
		}
	}
	if (gbaFile && slot2SaveWrites(nds)) {
		char savePath[4096];
		snprintf(savePath, sizeof(savePath), "%s.sav", gbaFile);
		size_t size;
		uint8_t* save = ndsGetSave(nds, NDS_SAVE_GBA, &size);
		FILE* f = save ? fopen(savePath, "wb") : NULL;
		if (f) {
			fwrite(save, 1, size, f);
			fclose(f);
		}
		free(save);
	}
	for (int which = 0; which < 2; ++which) {
		size_t size;
		uint8_t* save = savePaths[which] ? ndsGetSave(nds, which, &size) : NULL;
		FILE* f = save ? fopen(savePaths[which], "wb") : NULL;
		if (f) {
			fwrite(save, 1, size, f);
			fclose(f);
		}
		free(save);
	}
	if (nandOut && nds->dsi && nds->dsi->nand) {
		FILE* f = fopen(nandOut, "wb");
		if (f) {
			fwrite(nds->dsi->nand, 1, nds->dsi->nandSize, f);
			fclose(f);
		}
	}
	if (status) {
		printf("arm9 pc %08x cpsr %08x halted %d | arm7 pc %08x cpsr %08x halted %d | frame %u | undef9 %u undef7 %u abort9 %u | save %d\n", nds->arm9.r[15], nds->arm9.cpsr, nds->arm9.halted, nds->arm7.r[15], nds->arm7.cpsr, nds->arm7.halted, nds->frame, nds->undefined9, nds->undefined7, nds->aborts9, nds->cart ? (int) nds->cart->saveType : -1);
	}
	if (rumble) {
		printf("rumble switches %u\n", ndsRumble(nds));
	}
	if (times && timed) {
		double total = 0;
		for (size_t i = 0; i < timed; ++i) {
			total += times[i];
		}
		qsort(times, timed, sizeof(double), compareTimes);
		double const thread = clockMilliseconds(CLOCK_THREAD_CPUTIME_ID) - threadStart;
		double const process = clockMilliseconds(CLOCK_PROCESS_CPUTIME_ID) - processStart;
		printf("time %zu frames %.3f s: mean %.2f ms, median %.2f, p95 %.2f, worst %.2f; cpu per frame %.2f ms, all threads %.2f\n", timed, total / 1e3,
			total / (double) timed, times[timed / 2], times[timed * 95 / 100], times[timed - 1], thread / (double) timed, process / (double) timed);
		if (runahead > 0 && timed) {
			printf("runahead: saving %.2f ms and loading %.2f ms a frame\n", aheadSave / (double) timed, aheadLoad / (double) timed);
		}
	}
	free(times);
	free(ahead);
	if (wav) {
		// The mixer runs at the bus clock / 1024.
		uint32_t rate = NDS_BUS_HZ / 1024;
		uint8_t h[44] = { 'R', 'I', 'F', 'F' };
		uint32_t riff = 36 + wavBytes;
		memcpy(h + 4, &riff, 4);
		memcpy(h + 8, "WAVEfmt ", 8);
		uint32_t fmtSize = 16;
		uint16_t pcm = 1, channels = 2, bits = 16, align = 4;
		uint32_t byteRate = rate * 4;
		memcpy(h + 16, &fmtSize, 4);
		memcpy(h + 20, &pcm, 2);
		memcpy(h + 22, &channels, 2);
		memcpy(h + 24, &rate, 4);
		memcpy(h + 28, &byteRate, 4);
		memcpy(h + 32, &align, 2);
		memcpy(h + 34, &bits, 2);
		memcpy(h + 36, "data", 4);
		memcpy(h + 40, &wavBytes, 4);
		fseek(wav, 0, SEEK_SET);
		fwrite(h, 1, 44, wav);
		fclose(wav);
	}
	if (dumpPath) {
		FILE* f = fopen(dumpPath, "wb");
		for (uint32_t i = 0; f && i < dumpLength; ++i) {
			uint8_t byte = (uint8_t) (dumpArm7 ? ndsRead7(nds, dumpAddress + i, 1) : ndsRead9(nds, dumpAddress + i, 1));
			fwrite(&byte, 1, 1, f);
		}
		if (f) {
			fclose(f);
		}
	}
#if defined(ARQ_NDS_GPU)
	if (gpu) {
		gpu3dSetRenderer(nds, NULL);
		if (pictureTarget) {
			gfxDestroyTexture(device, pictureTarget);
			gfxDestroyReadback(device, pictureRead);
		}
		gpuDestroy(gpu);
		gfxDestroy(device);
		gfxEglDestroy(egl);
	}
#endif
	ndsDestroy(nds);
	return 0;
}
