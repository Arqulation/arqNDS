/* Copyright (c) 2026 Magnominus
 * SPDX-License-Identifier: GPL-2.0-or-later */

// The debugger: GDB's remote protocol (the "Remote Protocol" appendix of GDB's manual) on two TCP
// ports, the ARM9 on the first and the ARM7 on the next, so a GDB attaches to each CPU on its own
// ("target remote :PORT"). It works with the interpreter: the step hook (nds.h's ndsStepHook) checks
// each instruction for a breakpoint or a step, and for a write watchpoint whose bytes changed, so it
// stops after the instruction (or the DMA) that wrote them. Read and access watchpoints would need a
// test in every data access, which Exact mode would pay for when no one debugs: GDB is told there
// are none. A stopped CPU stops the whole machine, the
// other CPU and the frontend with it, until its GDB continues or steps it: the machine doesn't move
// while it is looked at, so a run stopped and continued is the run it would have been.
//
// What it answers: registers (r0-r15 and the CPSR, through a target description), memory (outside
// the I/O registers, where reads change things), software and hardware breakpoints, write
// watchpoints, step and continue, and Ctrl-C (taken at the CPU's next instruction, or at the
// frame's start while it is halted). The PC it shows is the address of the instruction to run next.

#include "nds.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef _WIN32

bool ndsDebugging;

bool ndsDebugListen(struct NDS* nds, int port, char* error, size_t size) {
	(void) nds;
	(void) port;
	snprintf(error, size, "The debugger isn't in Windows builds yet");
	return false;
}

void ndsDebugClose(void) {
}

void debugFrame(struct NDS* nds) {
	(void) nds;
}

void debugStep(struct NDS* nds, const struct ArmCpu* cpu, int which) {
	(void) nds;
	(void) cpu;
	(void) which;
}


#else

#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>

bool ndsDebugging;

enum { BREAKS = 64, WATCHES = 16, WATCH_MAX = 64, BUFFER = 8192 };

// A write watchpoint: its bytes as they were.
struct Watch {
	uint32_t address, length;
	uint8_t was[WATCH_MAX];
};

static struct Target {
	int listener, conn;
	uint32_t breaks[BREAKS];
	int breakCount;
	struct Watch watches[WATCHES];
	int watchCount;
	// Stop before the CPU's next instruction (a step, Ctrl-C, a watchpoint hit, GDB attaching), with
	// this stop reply.
	bool stopNext;
	char reply[64];
	// GDB continued or stepped it, and waits for the stop reply (on attaching, it asks with "?").
	bool running;
	char in[BUFFER];
	int inCount;
} targets[2];

static struct NDS* debugNds;

static void updateDebugging(void);

static struct Target* targetOf(int which) {
	return &targets[which == 9 ? 0 : 1];
}

static struct ArmCpu* cpuOf(struct NDS* nds, int which) {
	return which == 9 ? &nds->arm9 : &nds->arm7;
}

// The address of the instruction the CPU runs next.
static uint32_t pcOf(const struct ArmCpu* cpu) {
	return cpu->r[15] - ((cpu->cpsr & 0x20) ? 2 : 4);
}

static void closeConn(struct Target* t) {
	if (t->conn >= 0) {
		close(t->conn);
	}
	t->conn = -1;
	t->inCount = 0;
	t->breakCount = 0;
	t->watchCount = 0;
	t->stopNext = false;
	t->running = false;
	updateDebugging();
}

// The flags the CPUs test (nds.h): debugging while listening, watching while a watchpoint is set.
static void updateDebugging(void) {
	ndsDebugging = targets[0].listener > 0 || targets[1].listener > 0;
	ndsStepHooks = (uint8_t) ((ndsStepHooks & ~NDS_STEP_DEBUG) | (ndsDebugging ? NDS_STEP_DEBUG : 0));
}

static int listenOn(int port) {
	int const fd = socket(AF_INET, SOCK_STREAM, 0);
	if (fd < 0) {
		return -1;
	}
	int one = 1;
	setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
	struct sockaddr_in a;
	memset(&a, 0, sizeof(a));
	a.sin_family = AF_INET;
	// This machine only: the debugger reads and writes the machine's memory.
	a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
	a.sin_port = htons((uint16_t) port);
	if (bind(fd, (struct sockaddr*) &a, sizeof(a)) < 0 || listen(fd, 1) < 0) {
		close(fd);
		return -1;
	}
	fcntl(fd, F_SETFL, fcntl(fd, F_GETFL) | O_NONBLOCK);
	return fd;
}

bool ndsDebugListen(struct NDS* nds, int port, char* error, size_t size) {
	ndsDebugClose();
	if (nds->fast) {
		snprintf(error, size, "The debugger needs Fast mode off");
		return false;
	}
	for (int i = 0; i < 2; ++i) {
		targets[i].listener = listenOn(port + i);
		targets[i].conn = -1;
		if (targets[i].listener < 0) {
			snprintf(error, size, "Port %d couldn't be opened: %s", port + i, strerror(errno));
			ndsDebugClose();
			return false;
		}
	}
	debugNds = nds;
	updateDebugging();
	return true;
}

void ndsDebugClose(void) {
	for (int i = 0; i < 2; ++i) {
		struct Target* const t = &targets[i];
		if (t->listener > 0) {
			close(t->listener);
		}
		if (t->conn > 0) {
			close(t->conn);
		}
		memset(t, 0, sizeof(*t));
		t->listener = -1;
		t->conn = -1;
	}
	debugNds = NULL;
	updateDebugging();
}

static void sendAll(struct Target* t, const char* data, size_t n) {
	while (t->conn >= 0 && n) {
		ssize_t const w = send(t->conn, data, n, MSG_NOSIGNAL);
		if (w < 0 && errno == EINTR) {
			continue;
		}
		if (w <= 0) {
			closeConn(t);
			return;
		}
		data += w;
		n -= (size_t) w;
	}
}

static void sendPacket(struct Target* t, const char* body) {
	static char out[BUFFER + 8];
	unsigned sum = 0;
	size_t const n = strlen(body);
	out[0] = '$';
	for (size_t i = 0; i < n; ++i) {
		out[1 + i] = body[i];
		sum += (uint8_t) body[i];
	}
	snprintf(out + 1 + n, 4, "#%02x", sum & 0xFF);
	sendAll(t, out, n + 4);
}

// Reads what has come; with wait, waits up to 100 ms for it. False when the connection closed.
static bool receive(struct Target* t, bool wait) {
	if (t->conn < 0) {
		return false;
	}
	struct pollfd p = { t->conn, POLLIN, 0 };
	if (poll(&p, 1, wait ? 100 : 0) <= 0) {
		return true;
	}
	ssize_t const r = recv(t->conn, t->in + t->inCount, (size_t) (BUFFER - t->inCount), 0);
	if (r <= 0) {
		closeConn(t);
		return false;
	}
	t->inCount += (int) r;
	if (t->inCount == BUFFER) {
		// A packet larger than the buffer: dropped.
		t->inCount = 0;
	}
	return true;
}

// Takes a whole packet's body from what has come (acknowledged), or a Ctrl-C ("\x03"); false when
// none has come yet.
static bool takePacket(struct Target* t, char* body, size_t size) {
	int start = 0;
	while (start < t->inCount && t->in[start] != '$' && t->in[start] != 3) {
		++start;
	}
	if (start < t->inCount && t->in[start] == 3) {
		memmove(t->in, t->in + start + 1, (size_t) (t->inCount - start - 1));
		t->inCount -= start + 1;
		snprintf(body, size, "\x03");
		return true;
	}
	int end = start;
	while (end < t->inCount && t->in[end] != '#') {
		++end;
	}
	if (end + 2 >= t->inCount) {
		if (start) {
			memmove(t->in, t->in + start, (size_t) (t->inCount - start));
			t->inCount -= start;
		}
		return false;
	}
	size_t const n = (size_t) (end - start - 1);
	if (n < size) {
		memcpy(body, t->in + start + 1, n);
		body[n] = 0;
	} else {
		body[0] = 0;
	}
	memmove(t->in, t->in + end + 3, (size_t) (t->inCount - end - 3));
	t->inCount -= end + 3;
	sendAll(t, "+", 1);
	return true;
}

static void hex32(char* out, uint32_t v) {
	// Registers go least significant byte first.
	snprintf(out, 9, "%02x%02x%02x%02x", v & 0xFF, v >> 8 & 0xFF, v >> 16 & 0xFF, v >> 24);
}

static int hexDigit(char c) {
	return c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 : c >= 'A' && c <= 'F' ? c - 'A' + 10 : -1;
}

static uint32_t parse32le(const char* p) {
	uint32_t v = 0;
	for (int i = 0; i < 4; ++i) {
		v |= (uint32_t) (hexDigit(p[2 * i]) << 4 | hexDigit(p[2 * i + 1])) << (8 * i);
	}
	return v;
}

// The I/O registers (and the wifi chip's area): reads there take from FIFOs and clear flags.
static bool readable(uint32_t address) {
	return (address >> 24) != 0x04;
}

static uint8_t peek(struct NDS* nds, int which, uint32_t address) {
	return (uint8_t) (which == 9 ? ndsRead9(nds, address, 1) : ndsRead7(nds, address, 1));
}

static void poke(struct NDS* nds, int which, uint32_t address, uint8_t value) {
	if (which == 9) {
		ndsWrite9(nds, address, value, 1);
	} else {
		ndsWrite7(nds, address, value, 1);
	}
}

// A write watchpoint's bytes taken again (after GDB wrote memory itself).
static void watchesTaken(struct NDS* nds) {
	for (int i = 0; i < 2; ++i) {
		for (int j = 0; j < targets[i].watchCount; ++j) {
			struct Watch* const w = &targets[i].watches[j];
			for (uint32_t b = 0; b < w->length; ++b) {
				w->was[b] = peek(nds, i == 0 ? 9 : 7, w->address + b);
			}
		}
	}
}

// Moves the CPU to run address next, refilling the pipeline.
static void setPc(struct NDS* nds, int which, uint32_t address) {
	cpuOf(nds, which)->r[15] = address;
	if (which == 9) {
		arm9DebugReload(nds);
	} else {
		arm7DebugReload(nds);
	}
}

static void setRegister(struct NDS* nds, int which, unsigned n, uint32_t value) {
	struct ArmCpu* const cpu = cpuOf(nds, which);
	if (n < 15) {
		cpu->r[n] = value;
	} else if (n == 15) {
		setPc(nds, which, value & ~1u);
	} else if (n == 16) {
		uint32_t const pc = pcOf(cpu);
		if (which == 9) {
			arm9DebugCpsr(nds, value);
		} else {
			arm7DebugCpsr(nds, value);
		}
		setPc(nds, which, pc);
	}
}

static const char* targetXml(int which) {
	static char xml[1600];
	int n = snprintf(xml, sizeof(xml),
	    "<?xml version=\"1.0\"?><!DOCTYPE target SYSTEM \"gdb-target.dtd\"><target><architecture>%s</architecture>"
	    "<feature name=\"org.gnu.gdb.arm.core\">",
	    which == 9 ? "armv5te" : "armv4t");
	for (int i = 0; i < 13; ++i) {
		n += snprintf(xml + n, sizeof(xml) - (size_t) n, "<reg name=\"r%d\" bitsize=\"32\"/>", i);
	}
	snprintf(xml + n, sizeof(xml) - (size_t) n,
	    "<reg name=\"sp\" bitsize=\"32\" type=\"data_ptr\"/><reg name=\"lr\" bitsize=\"32\"/>"
	    "<reg name=\"pc\" bitsize=\"32\" type=\"code_ptr\"/><reg name=\"cpsr\" bitsize=\"32\"/></feature></target>");
	return xml;
}

// A qXfer read: the part of text from offset, "m" when more follows, "l" for the last.
static void sendPart(struct Target* t, const char* text, unsigned long offset, unsigned long length) {
	static char out[BUFFER];
	size_t const total = strlen(text);
	if (offset >= total) {
		sendPacket(t, "l");
		return;
	}
	size_t n = total - offset;
	if (n > length) {
		n = length;
	}
	if (n > sizeof(out) - 2) {
		n = sizeof(out) - 2;
	}
	out[0] = offset + n < total ? 'm' : 'l';
	memcpy(out + 1, text + offset, n);
	out[1 + n] = 0;
	sendPacket(t, out);
}

// One packet while the CPU is stopped: true when it runs on (continue or step).
static bool command(struct NDS* nds, int which, struct Target* t, const char* p) {
	static char out[BUFFER];
	struct ArmCpu* const cpu = cpuOf(nds, which);
	switch (p[0]) {
	case '?':
		sendPacket(t, t->reply[0] ? t->reply : "S05");
		return false;
	case 'g': {
		for (int i = 0; i < 15; ++i) {
			hex32(out + 8 * i, cpu->r[i]);
		}
		hex32(out + 8 * 15, pcOf(cpu));
		hex32(out + 8 * 16, cpu->cpsr);
		out[8 * 17] = 0;
		sendPacket(t, out);
		return false;
	}
	case 'G':
		for (unsigned i = 0; i < 17 && strlen(p + 1) >= 8 * (i + 1); ++i) {
			setRegister(nds, which, i, parse32le(p + 1 + 8 * i));
		}
		sendPacket(t, "OK");
		return false;
	case 'p': {
		unsigned long const n = strtoul(p + 1, NULL, 16);
		if (n > 16) {
			sendPacket(t, "E01");
		} else {
			hex32(out, n == 15 ? pcOf(cpu) : n == 16 ? cpu->cpsr : cpu->r[n]);
			sendPacket(t, out);
		}
		return false;
	}
	case 'P': {
		char* e;
		unsigned long const n = strtoul(p + 1, &e, 16);
		if (*e != '=' || n > 16 || strlen(e + 1) < 8) {
			sendPacket(t, "E01");
		} else {
			setRegister(nds, which, (unsigned) n, parse32le(e + 1));
			sendPacket(t, "OK");
		}
		return false;
	}
	case 'm': {
		char* e;
		uint32_t const address = (uint32_t) strtoul(p + 1, &e, 16);
		unsigned long length = *e == ',' ? strtoul(e + 1, NULL, 16) : 0;
		if (length > (sizeof(out) - 1) / 2) {
			length = (sizeof(out) - 1) / 2;
		}
		for (unsigned long i = 0; i < length; ++i) {
			if (!readable(address + (uint32_t) i)) {
				if (i == 0) {
					sendPacket(t, "E14");
					return false;
				}
				length = i;
				break;
			}
			snprintf(out + 2 * i, 3, "%02x", peek(nds, which, address + (uint32_t) i));
		}
		out[2 * length] = 0;
		sendPacket(t, out);
		return false;
	}
	case 'M': {
		char* e;
		uint32_t const address = (uint32_t) strtoul(p + 1, &e, 16);
		unsigned long const length = *e == ',' ? strtoul(e + 1, &e, 16) : 0;
		if (*e != ':' || strlen(e + 1) < 2 * length) {
			sendPacket(t, "E01");
			return false;
		}
		for (unsigned long i = 0; i < length; ++i) {
			poke(nds, which, address + (uint32_t) i, (uint8_t) (hexDigit(e[1 + 2 * i]) << 4 | hexDigit(e[2 + 2 * i])));
		}
		// The pipeline holds the next two instructions: fetched again in case they were written.
		setPc(nds, which, pcOf(cpu));
		watchesTaken(nds);
		sendPacket(t, "OK");
		return false;
	}
	case 'c':
	case 's':
		if (p[1]) {
			setPc(nds, which, (uint32_t) strtoul(p + 1, NULL, 16));
		}
		t->stopNext = p[0] == 's';
		t->running = true;
		snprintf(t->reply, sizeof(t->reply), "S05");
		return true;
	case 'Z':
	case 'z': {
		char* e;
		int const kind = p[1] - '0';
		uint32_t const address = (uint32_t) strtoul(p + 3, &e, 16);
		uint32_t length = *e == ',' ? (uint32_t) strtoul(e + 1, NULL, 16) : 1;
		if (!length) {
			length = 1;
		}
		bool const add = p[0] == 'Z';
		if (kind == 0 || kind == 1) {
			int i = 0;
			while (i < t->breakCount && t->breaks[i] != address) {
				++i;
			}
			if (add && i == t->breakCount) {
				if (t->breakCount == BREAKS) {
					sendPacket(t, "E28");
					return false;
				}
				t->breaks[t->breakCount++] = address;
			} else if (!add && i < t->breakCount) {
				t->breaks[i] = t->breaks[--t->breakCount];
			}
			sendPacket(t, "OK");
		} else if (kind == 2) {
			if (!readable(address) || !readable(address + length - 1) || length > WATCH_MAX) {
				sendPacket(t, "E01");
				return false;
			}
			int i = 0;
			while (i < t->watchCount && !(t->watches[i].address == address && t->watches[i].length == length)) {
				++i;
			}
			if (add && i == t->watchCount) {
				if (t->watchCount == WATCHES) {
					sendPacket(t, "E28");
					return false;
				}
				struct Watch* const w = &t->watches[t->watchCount++];
				w->address = address;
				w->length = length;
				for (uint32_t b = 0; b < w->length; ++b) {
					w->was[b] = peek(nds, which, address + b);
				}
			} else if (!add && i < t->watchCount) {
				t->watches[i] = t->watches[--t->watchCount];
			}
			sendPacket(t, "OK");
		} else {
			sendPacket(t, "");
		}
		return false;
	}
	case 'q':
		if (!strncmp(p, "qSupported", 10)) {
			sendPacket(t, "PacketSize=1f00;qXfer:features:read+;swbreak+;hwbreak+");
		} else if (!strncmp(p, "qXfer:features:read:target.xml:", 31)) {
			char* e;
			unsigned long const offset = strtoul(p + 31, &e, 16);
			unsigned long const length = *e == ',' ? strtoul(e + 1, NULL, 16) : 0;
			sendPart(t, targetXml(which), offset, length);
		} else if (!strcmp(p, "qAttached")) {
			sendPacket(t, "1");
		} else if (!strcmp(p, "qfThreadInfo")) {
			sendPacket(t, "m1");
		} else if (!strcmp(p, "qsThreadInfo")) {
			sendPacket(t, "l");
		} else if (!strcmp(p, "qC")) {
			sendPacket(t, "QC1");
		} else {
			sendPacket(t, "");
		}
		return false;
	case 'H':
	case 'T':
		sendPacket(t, "OK");
		return false;
	case 'D':
		sendPacket(t, "OK");
		closeConn(t);
		return true;
	case 'k':
		closeConn(t);
		return true;
	default:
		sendPacket(t, "");
		return false;
	}
}

// Takes what has come for a CPU that runs: a Ctrl-C stops it at its next instruction; any other
// packet waits for it to stop.
static void watchRunning(struct Target* t) {
	if (t->conn < 0 || !receive(t, false)) {
		return;
	}
	for (int i = 0; i < t->inCount; ++i) {
		if (t->in[i] == 3) {
			memmove(t->in + i, t->in + i + 1, (size_t) (t->inCount - i - 1));
			--t->inCount;
			t->stopNext = true;
			snprintf(t->reply, sizeof(t->reply), "S02");
			return;
		}
	}
}

static void acceptOn(struct Target* t);

// While one CPU is stopped the whole machine is, and the other CPU is between two instructions too:
// its GDB is answered as well. Attached and not yet run on, or stopped by Ctrl-C now, it reads and
// writes; when it continues or steps, its CPU goes on once the machine does.
static void serveOther(struct NDS* nds, int which) {
	struct Target* const t = targetOf(which);
	acceptOn(t);
	if (t->conn < 0 || !receive(t, false)) {
		return;
	}
	char body[BUFFER];
	while (takePacket(t, body, sizeof(body))) {
		if (body[0] == 3) {
			if (t->running) {
				t->running = false;
				t->stopNext = false;
				sendPacket(t, "S02");
			}
		} else if (!t->running) {
			command(nds, which, t, body);
		}
	}
}

// The CPU stopped: says why, then answers its GDB until it runs on.
static void stopped(struct NDS* nds, int which) {
	struct Target* const t = targetOf(which);
	int const otherWhich = which == 9 ? 7 : 9;
	t->stopNext = false;
	if (t->running) {
		t->running = false;
		sendPacket(t, t->reply[0] ? t->reply : "S05");
	}
	char body[BUFFER];
	while (t->conn >= 0) {
		while (takePacket(t, body, sizeof(body))) {
			if (body[0] == 3) {
				continue;
			}
			if (command(nds, which, t, body)) {
				return;
			}
		}
		if (!receive(t, true)) {
			return;
		}
		serveOther(nds, otherWhich);
	}
}

static void acceptOn(struct Target* t) {
	if (t->listener < 0 || t->conn >= 0) {
		return;
	}
	int const fd = accept(t->listener, NULL, NULL);
	if (fd < 0) {
		return;
	}
	int one = 1;
	setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
	t->conn = fd;
	t->inCount = 0;
	// GDB takes a target it attaches to as stopped.
	t->stopNext = true;
	t->running = false;
	snprintf(t->reply, sizeof(t->reply), "S05");
}

void debugFrame(struct NDS* nds) {
	for (int i = 0; i < 2; ++i) {
		struct Target* const t = &targets[i];
		acceptOn(t);
		watchRunning(t);
		// A halted CPU runs no instructions to stop before: it stops here, between frames.
		int const which = i == 0 ? 9 : 7;
		if (t->stopNext && t->conn >= 0 && cpuOf(nds, which)->halted) {
			stopped(nds, which);
		}
	}
}

void debugStep(struct NDS* nds, const struct ArmCpu* cpu, int which) {
	struct Target* const t = targetOf(which);
	if (t->conn < 0) {
		return;
	}
	if (t->stopNext) {
		stopped(nds, which);
		return;
	}
	for (int i = 0; i < t->watchCount; ++i) {
		struct Watch* const w = &t->watches[i];
		bool changed = false;
		for (uint32_t b = 0; b < w->length; ++b) {
			uint8_t const now = peek(nds, which, w->address + b);
			changed |= now != w->was[b];
			w->was[b] = now;
		}
		if (changed) {
			snprintf(t->reply, sizeof(t->reply), "T05watch:%08x;", w->address);
			stopped(nds, which);
			return;
		}
	}
	uint32_t const pc = pcOf(cpu);
	for (int i = 0; i < t->breakCount; ++i) {
		if (t->breaks[i] == pc) {
			snprintf(t->reply, sizeof(t->reply), "T05swbreak:;");
			stopped(nds, which);
			return;
		}
	}
}

#endif
