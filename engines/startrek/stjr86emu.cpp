// ScummVM - Graphic Adventure Engine
// Copyright (C) 2026 ScummVM contributors
// SPDX-License-Identifier: GPL-2.0-or-later
//
// stjr86emu.cpp - ScummVM glue for the built-in 8086 emulator (P8).
//
// M1: live tree linked into ScummVM.
// M2: MZ loader (bootExe) - no RAM snapshots; ship-ready from GOG files.
// M3: frame loop - PIT tick, IRQ0 at 18.2 Hz, VGA retrace, framebuffer blit,
//     DAC palette. CPU runs in lockstep with virtual hostMs so the game's
//     0x3DA retrace wait loops see correct bit transitions.
// M4+: input (IRQ1/INT 33h), fs (C:/D: mounts), audio (SB + PC speaker).

#define FORBIDDEN_SYMBOL_EXCEPTION_FILE
#define FORBIDDEN_SYMBOL_EXCEPTION_fopen
#define FORBIDDEN_SYMBOL_EXCEPTION_fclose
#define FORBIDDEN_SYMBOL_EXCEPTION_fwrite
#define FORBIDDEN_SYMBOL_EXCEPTION_fprintf
#define FORBIDDEN_SYMBOL_EXCEPTION_FPRINTF
#define FORBIDDEN_SYMBOL_EXCEPTION_GETENV
#define FORBIDDEN_SYMBOL_EXCEPTION_getenv
#define FORBIDDEN_SYMBOL_EXCEPTION_stderr
#define FORBIDDEN_SYMBOL_EXCEPTION_SNPRINTF
#define FORBIDDEN_SYMBOL_EXCEPTION_STD_FIND

#include "engines/startrek/stjr86.h"
#include "engines/startrek/stjr86kern.h"
#include "engines/startrek/stjr86vga.h"
#include "engines/startrek/stjr86kbd.h"
#include "engines/startrek/stjr86pit.h"
#include "engines/startrek/stjr86emu.h"
#include "common/debug.h"
#include "common/error.h"
#include "common/events.h"
#include "common/keyboard.h"
#include "common/path.h"
#include "common/fs.h"
#include "common/system.h"
#include "graphics/cursorman.h"
#include "graphics/paletteman.h"
#include "graphics/pixelformat.h"
#include "graphics/palette.h"
#include "engines/engine.h"
#include "engines/util.h"
#include "audio/audiostream.h"
#include "audio/mixer.h"
#include "audio/decoders/raw.h"
#include <cmath>

// DOSBox-derived OPL3 (dbopl) emulator, used to synthesize the SB16's FM music
// (ports 0x388-0x38D).  The shared kernel deliberately does NOT model the FM
// chip, so we drive the raw DBOPL::Chip here and mix its output into a separate
// music stream.  Guarded so the build still links if DOSBox OPL is disabled.
#ifndef DISABLE_DOSBOX_OPL
#include "audio/softsynth/opl/dbopl.h"
#endif

// MT-32 (MT32Emu) synthesizer, driven by the game's MPU-401 (MIDI) output at
// ports 0x330/0x331.  STJR selects its music driver from trek2.cfg; on builds
// that select MT-32/MIDI (music=A001 / MT32MPU) the game drives the MPU-401; the
// shared kernel's stub queues ACKs so the reset/ACK handshake completes (the SB
// digital path depends on it) but swallows the MIDI data, so music is silent.
// Here we model
// the MPU-401 with DOSBox semantics (every command queues ACK 0xfe; status = 0x3f
// when a reply is queued else 0xbf; UART-mode writes to 0x330 are raw MIDI, as is
// intelligent-mode "send data" 0xd0-0xd7) and feed the resulting MIDI stream to
// MT32Emu, mixing stereo output into a dedicated music stream.  Needs
// MT32_CONTROL.ROM + MT32_PCM.ROM (or CM32L_*) on ScummVM's extra path, or set
// STJR86_MT32_DIR.  TEMPORARILY DISABLED by default (SB-only audio bring-up);
// set STJR86_MPU=1 to enable, STJR86_NOMPU=1 overrides.  Guarded so the build links when
// MT32Emu is disabled.
#ifdef USE_MT32EMU
#include "audio/softsynth/mt32/c_interface/cpp_interface.h"
#include "common/file.h"
#include "common/archive.h"   // SearchMan
#include <vector>
#endif

#include <cstdio>
#include <vector>
#include <map>
#include <string>

namespace Startrek {

// Frame pacing: 60 Hz target wall-clock; 50000 CPU instructions per virtual
// frame is a coarse budget that comfortably covers DOS games of this era.
// We advance vga.hostMs proportionally within each frame so the retrace bit
// at 0x3DA toggles at the right virtual times.
static const double   FRAME_MS         = 1000.0 / 60.0;
// Instructions executed per virtual frame.  A real 486 does far more than this
// per 16.6ms; too low a value starves the guest of CPU work so its animation and
// MIDI sequencer run slower than real time (sluggish game + drawn-out music).
// Tunable via STJR86_INSTR; the frame loop also logs effective fps so we can tell
// whether we are budget-bound (raise this) or interpreter-bound (fps stays low).
static int g_instrPerFrame = 50000;

// --- STJR86_STALL=1 ------------------------------------------------------------
// Stall diagnostic.  When the guest goes quiet (black screen after the intro movie,
// ~800 INT 21h calls in a whole minute) the frame loop reports nothing about *what the
// guest is waiting on*.  This samples CS:IP as the CPU runs and, every few seconds,
// prints the hot spots plus INT traffic, keyboard-ring, VGA and framebuffer state, so
// the wait can be identified: an idle HLT loop (instr/frame ~ 0), a keyboard poll
// (INT 16h AH=01 with an empty BDA ring), a retrace wait (0x3DA), a disk wait, ...
// Everything here is inert unless STJR86_STALL is set in the environment.
static bool g_stallDbg = false;
static std::map<uint32_t, uint64_t> g_ipHist;   // (cs<<16)|ip -> samples
static uint64_t g_ipSamples = 0;
static uint64_t g_instrExec = 0;                // instructions actually run (cumulative)
static uint64_t g_haltCount = 0;                // frames where the CPU parked on HLT
static bool g_ramDumped = false;                // STJR86_RAMDUMP: dumped once
static uint64_t g_fbNonzero = 0;                // non-zero bytes in the 320x200 fb
static uint64_t g_stallLastInstr = 0, g_stallLastHalts = 0, g_stallLastSamples = 0;
static uint64_t g_stallLastResync = 0;
static std::map<uint32_t, uint64_t> g_stallLastVec;
static uint64_t g_stallFrames = 0, g_stallLastFrames = 0;
static uint32_t g_stallPalHash = 0;

// Top-N scan over a counter map.  Deliberately not std::sort: pulling <algorithm>
// into a ScummVM TU drags in headers that trip common/forbidden.h (std::rand).
struct StallEntry { uint64_t count; uint32_t key; };

static bool stallPickTop(const std::map<uint32_t, uint64_t> &m, const StallEntry *skip,
                         int nskip, uint64_t &outCount, uint32_t &outKey) {
	uint64_t best = 0;
	bool found = false;
	for (std::map<uint32_t, uint64_t>::const_iterator it = m.begin(); it != m.end(); ++it) {
		if (!it->second) continue;
		bool seen = false;
		for (int i = 0; i < nskip; i++)
			if (skip[i].key == it->first) { seen = true; break; }
		if (seen) continue;
		if (it->second > best) { best = it->second; outKey = it->first; found = true; }
	}
	outCount = best;
	return found;
}

static void stallTopIps(Stjr86Cpu &cpu, int topN) {
	const uint64_t den = g_ipSamples ? g_ipSamples : 1;
	StallEntry picked[16];
	int npick = 0;
	for (int rank = 0; rank < topN && rank < 16; rank++) {
		uint64_t c; uint32_t csip;
		if (!stallPickTop(g_ipHist, picked, npick, c, csip)) break;
		picked[npick].count = c; picked[npick].key = csip; npick++;
		const uint16_t cs = (uint16_t)((csip >> 16) & 0xFFFF);
		const uint16_t ip = (uint16_t)(csip & 0xFFFF);
		const uint32_t la = cpu.segOff(cs, ip);
		debug("  ip %04X:%04X (lin %06X)  %6.2f%% (%llu)  bytes %02X %02X %02X %02X",
		      cs, ip, la, 100.0 * (double)c / (double)den, (unsigned long long)c,
		      cpu.readMem8(la), cpu.readMem8(la + 1), cpu.readMem8(la + 2), cpu.readMem8(la + 3));
	}
}

// --- STJR86_WATCH=<hex> ----------------------------------------------------------
// Instruction pipe + register watchpoint.  The post-intro spin seeks DOS handle 0x18,
// which the kernel never handed out (handles 5..11 are live, 12..31 free), so something
// in the guest is inventing it.  This records the most recent instructions and reports
// every instruction that *changes BX to the watched value*, which identifies the code
// that loads the bogus handle.  Inert unless STJR86_WATCH is set.
static uint32_t g_watchVal = 0xFFFFFFFF;
struct StjrPipeEnt {
	uint16_t cs, ip, ax, bx, cx, dx, si, di, bp, sp, ds, es, ss;
	uint8_t fb;      // first fetched byte, recorded at the time (memory may change later)
};
static const uint32_t kStjrPipeSize = 65536;   // power of two
static StjrPipeEnt g_stjrPipe[kStjrPipeSize];
static uint32_t g_stjrPipePos = 0;
static uint16_t g_watchPrevBx = 0xFFFF, g_watchPrevCs = 0, g_watchPrevIp = 0;
static int g_watchHits = 0;
static bool g_watchDumped = false;
// The guest wandering into unfilled (0x15) memory is the root of the post-intro spin:
// it slides over the filler (`15 15 15` = adc ax,1515h, with the occasional 43 = inc bx
// that invents the bogus DOS handle) until it lands in a real `int 21h AH=42h` retry loop.
// Count consecutive 0x15 fetches and, once a long slide is confirmed, dump the lead-up so
// the very instruction that jumped into the hole is visible.
static bool g_clobberDumped = false;
static uint8_t g_run15Win[256];
static uint32_t g_run15WinPos = 0, g_run15WinSum = 0;
static bool g_run15Dumped = false;

static void watchDumpPipe(Stjr86Cpu &cpu, uint32_t count, const char *tag) {
	debug("STJR86 watch: %s (%u entries, oldest first):", tag, count);
	for (uint32_t i = count; i > 0; i--) {
		const uint32_t p = (g_stjrPipePos + kStjrPipeSize - i) & (kStjrPipeSize - 1);
		const StjrPipeEnt &e = g_stjrPipe[p];
		const uint32_t la = cpu.segOff(e.cs, e.ip);
		debug("  %04X:%04X AX=%04X BX=%04X CX=%04X DX=%04X SI=%04X DI=%04X BP=%04X SP=%04X DS=%04X ES=%04X SS=%04X  %02X %02X %02X %02X%c",
		      e.cs, e.ip, e.ax, e.bx, e.cx, e.dx, e.si, e.di, e.bp, e.sp, e.ds, e.es, e.ss,
		      e.fb, cpu.readMem8(la + 1), cpu.readMem8(la + 2), cpu.readMem8(la + 3),
		      e.fb == 0x15 ? '*' : ' ');
	}
}

static void watchStep(Stjr86Cpu &cpu, Stjr86Kernel &kern) {
	const uint16_t b16 = (uint16_t)g_watchVal;
	StjrPipeEnt &ent = g_stjrPipe[g_stjrPipePos];
	ent.cs = cpu.r.cs;
	ent.ip = (uint16_t)cpu.ip;
	ent.ax = cpu.r.ax;
	ent.bx = cpu.r.bx;
	ent.cx = cpu.r.cx;
	ent.dx = cpu.r.dx;
	ent.si = cpu.r.si;
	ent.di = cpu.r.di;
	ent.bp = cpu.r.bp;
	ent.sp = cpu.r.sp;
	ent.ds = cpu.r.ds;
	ent.es = cpu.r.es;
	ent.ss = cpu.r.ss;
	g_stjrPipePos = (g_stjrPipePos + 1) & (kStjrPipeSize - 1);

	// STJR86_ALLOC=1: trace the game's private heap manager.  It lives in segment 0x0D78
	// (linear base 0xD780): F102 = alloc(size) returning a far pointer into one of the two
	// heaps whose heads sit at DGROUP:5E9E/5EA0 (conventional, seg 0x9020) and 5EA2/5EA4
	// (expanded, seg 0xE000); F1BE = free(farptr).  Those free-list links decide where the
	// game's file-read buffers land, so a bogus link is what makes a movie read scribble on
	// the game's own code.  This traces arguments in and pointers out.
	if (g_allocTrace && cpu.r.cs == 0x0D78) {
		const uint16_t ip16 = (uint16_t)cpu.ip;
		// Free-list walk: F156 = `lds bx,[bx]` in alloc (reads the next link with DS),
		// F20A = `mov ax,es:[bx]` in free (reads the next link with ES).  Logging the
		// record being read plus its four words shows exactly which link goes bad.
		if (ip16 == 0xF156 || ip16 == 0xF20A) {
			const uint16_t seg = ip16 == 0xF156 ? cpu.r.ds : cpu.r.es;
			const uint32_t lin = ((uint32_t)seg << 4) + cpu.r.bx;
			fprintf(stderr, "STJR86 heap walk %s rec=%04X:%04X lin=%05X next=%04X:%04X size=%04X flag=%u ax=%04X dx=%04X\n",
			        ip16 == 0xF156 ? "alloc" : "free ", seg, cpu.r.bx, lin,
			        cpu.readMem16((lin + 2) & 0xFFFFFu), cpu.readMem16(lin & 0xFFFFFu),
			        cpu.readMem16((lin + 4) & 0xFFFFFu), cpu.readMem16((lin + 6) & 0xFFFFFu),
			        cpu.r.ax, cpu.r.dx);
			fflush(stderr);
		}
		const uint16_t *argsAt = nullptr;
		uint16_t argBase = 0;
		bool isEntry = false;
		if (ip16 == 0xF102 || ip16 == 0xF1BE) {          // routine entry: args above the lcall frame
			argBase = (uint16_t)(cpu.r.sp + 6);
			isEntry = true;
		} else if (ip16 == 0xF1AB || ip16 == 0xF1BD || ip16 == 0xF295 || ip16 == 0xF2A4 || ip16 == 0xF2D2) {
			argBase = (uint16_t)(cpu.r.bp + 6);
		}
		if (argBase) {
			const uint16_t a0 = cpu.readMem16(cpu.segOff(cpu.r.ss, argBase));
			const uint16_t a1 = cpu.readMem16(cpu.segOff(cpu.r.ss, argBase + 2));
			const uint16_t rOff = cpu.readMem16(cpu.segOff(cpu.r.ss, (uint16_t)(cpu.r.sp + 2)));
			const uint16_t rSeg = cpu.readMem16(cpu.segOff(cpu.r.ss, (uint16_t)(cpu.r.sp + 4)));
			const char *what = ip16 == 0xF102 ? "alloc  in " : ip16 == 0xF1BE ? "free   in "
		                       : ip16 == 0xF1AB ? "alloc  out" : ip16 == 0xF1BD ? "alloc  FAIL"
		                       : ip16 == 0xF295 ? "free   out" : ip16 == 0xF2A4 ? "free2  out" : "free3  out";
			if (isEntry)
				fprintf(stderr, "STJR86 heap %s arg0=%04X arg1=%04X | sp=%04X bp=%04X ds=%04X es=%04X ret=%04X:%04X headA=%04X:%04X headB=%04X:%04X\n",
				        what, a0, a1, cpu.r.sp, cpu.r.bp, cpu.r.ds, cpu.r.es, rSeg, rOff,
				        cpu.readMem16(cpu.segOff(cpu.r.ds, 0x5E9E)), cpu.readMem16(cpu.segOff(cpu.r.ds, 0x5EA0)),
				        cpu.readMem16(cpu.segOff(cpu.r.ds, 0x5EA2)), cpu.readMem16(cpu.segOff(cpu.r.ds, 0x5EA4)));
			else
				fprintf(stderr, "STJR86 heap %s arg0=%04X arg1=%04X | AX=%04X BX=%04X CX=%04X DX=%04X ds=%04X es=%04X sp=%04X\n",
				        what, a0, a1, cpu.r.ax, cpu.r.bx, cpu.r.cx, cpu.r.dx, cpu.r.ds, cpu.r.es, cpu.r.sp);
			fflush(stderr);
			(void)argsAt;
		}
	}

	// The kernel flagged a DOS file read whose destination sits inside the guest's own
	// .EXE image: the guest is about to execute overwritten code.  Dump the instructions
	// that led up to the read, which is where the bogus destination address was computed.
	if (g_readClobber) {
		g_readClobber = 0;
		if (!g_clobberDumped) {
			g_clobberDumped = true;
			watchDumpPipe(cpu, 40000, "file read into program image - lead-up");
		}
	}

	// Detect the slide into unfilled memory: the filler is mostly 0x15 (`adc ax,1515h`,
	// 3 bytes) with the occasional 0x16/0x43/0x45/0x06 in it, so a strict "all 0x15" run
	// never triggers.  Fire once 180 of the last 256 fetched bytes are 0x15, and dump the
	// 400 instructions that led up to it - the last non-0x15 entry is the control transfer
	// that left real code.
	{
		const uint8_t fb = cpu.readMem8(cpu.segOff(cpu.r.cs, (uint16_t)cpu.ip));
		ent.fb = fb;
		g_run15WinSum -= g_run15Win[g_run15WinPos];
		g_run15Win[g_run15WinPos] = fb == 0x15 ? 1 : 0;
		g_run15WinSum += g_run15Win[g_run15WinPos];
		g_run15WinPos = (g_run15WinPos + 1) & 0xFF;
		if (g_run15WinSum >= 180 && !g_run15Dumped) {
			g_run15Dumped = true;
			watchDumpPipe(cpu, 400, "guest entered unfilled 0x15 memory - lead-up");
		}
	}

	// Only report transitions that are still in effect right before an INT 21h: BX as an
	// arithmetic intermediate (adc/add) is noise, BX as a *DOS handle* is what matters.
	const uint32_t nla0 = cpu.segOff(cpu.r.cs, (uint16_t)cpu.ip);
	const bool beforeInt = cpu.readMem8(nla0) == 0xCD && cpu.readMem8(nla0 + 1) == 0x21;
	if (beforeInt && cpu.r.bx == b16 && g_watchPrevBx != b16 && g_watchHits < 12) {
		g_watchHits++;
		const uint32_t la = cpu.segOff(g_watchPrevCs, g_watchPrevIp);
		debug("STJR86 watch#%d: BX %04X -> %04X set by %04X:%04X bytes %02X %02X %02X %02X | AX=%04X CX=%04X DX=%04X SI=%04X DI=%04X BP=%04X DS=%04X ES=%04X SS=%04X SP=%04X",
		      g_watchHits, g_watchPrevBx, cpu.r.bx, g_watchPrevCs, g_watchPrevIp,
		      cpu.readMem8(la), cpu.readMem8(la + 1), cpu.readMem8(la + 2), cpu.readMem8(la + 3),
		      cpu.r.ax, cpu.r.cx, cpu.r.dx, cpu.r.si, cpu.r.di, cpu.r.bp, cpu.r.ds, cpu.r.es,
		      cpu.r.ss, cpu.r.sp);
		// If the setting instruction was a load from [si+disp] / [di+disp] / [bp+disp],
		// dump the record so we can see the whole table entry the handle came from.
		const uint8_t op = cpu.readMem8(la);
		const uint8_t rm = cpu.readMem8(la + 1);
		if (op == 0x8B || op == 0x8A) {
			const int mod = rm >> 6, reg = (rm >> 3) & 7, base = rm & 7;
			int disp = 0;
			if (mod == 0 && base == 6) disp = cpu.readMem16(la + 2);
			else if (mod == 1) disp = (int8_t)cpu.readMem8(la + 2);
			else if (mod == 2) disp = (int)cpu.readMem16(la + 2);
			uint16_t segv = cpu.r.ds, off = 0;
			switch (base) {
			case 0: off = cpu.r.bx + cpu.r.si; break;
			case 1: off = cpu.r.bx + cpu.r.di; break;
			case 2: off = cpu.r.bp + cpu.r.si; segv = cpu.r.ss; break;
			case 3: off = cpu.r.bp + cpu.r.di; segv = cpu.r.ss; break;
			case 4: off = cpu.r.si; break;
			case 5: off = cpu.r.di; break;
			case 6: off = disp; disp = 0; break;
			case 7: off = cpu.r.bx; break;
			}
			const uint32_t rl = cpu.segOff(segv, (uint16_t)(off + disp));
			debug("STJR86 watch#%d:   load %04X:[SI=%04X DI=%04X BX=%04X base=%d disp=%d] -> lin %05X:",
			      g_watchHits, segv, cpu.r.si, cpu.r.di, cpu.r.bx, base, disp, rl);
			for (int row = 0; row < 2; row++) {
				debug("    %05X:", rl - 8 + row * 16);
				for (int c = 0; c < 16; c++) debug(" %02X", cpu.readMem8(rl - 8 + row * 16 + c));
				debug("\n");
			}
		}
	}
	g_watchPrevBx = cpu.r.bx;
	g_watchPrevCs = cpu.r.cs;
	g_watchPrevIp = (uint16_t)cpu.ip;

	// Dump the lead-up once, at the first failed seek, so we can read the pipe backwards
	// to the instruction that produced the handle.
	if (!g_watchDumped && kern.seekFailDiagCount() > 0) {
		g_watchDumped = true;
		watchDumpPipe(cpu, 1500, "first failed seek seen - instruction pipe");
	}
}

static void stallReport(Stjr86Cpu &cpu, Stjr86Kernel &kern, const char *tag) {
	const uint64_t dInstr = g_instrExec - g_stallLastInstr;
	const uint64_t dFrames = g_stallFrames - g_stallLastFrames ? g_stallFrames - g_stallLastFrames : 1;
	debug("STJR86 stall[%s]: instr %llu/frame of budget %d | halts %llu | samples %llu | fb nonzero bytes %llu | resync %llu | lastUnknown=[%s]",
	      tag, (unsigned long long)(dInstr / dFrames), g_instrPerFrame,
	      (unsigned long long)(g_haltCount - g_stallLastHalts),
	      (unsigned long long)(g_ipSamples - g_stallLastSamples),
	      (unsigned long long)g_fbNonzero,
	      (unsigned long long)kern.resyncCount(), kern.lastUnknown());
	g_stallLastInstr = g_instrExec; g_stallLastHalts = g_haltCount;
	g_stallLastSamples = g_ipSamples; g_stallLastResync = kern.resyncCount();
	g_stallLastFrames = g_stallFrames;

	// INT traffic, delta over the report window: this is what the guest is asking for.
	// Delta the kernel's vec/AH histogram so the report shows current traffic, not totals.
	std::map<uint32_t, uint64_t> dvec;
	const std::map<uint32_t, uint64_t> &vh = kern.vecHist();
	for (std::map<uint32_t, uint64_t>::const_iterator it = vh.begin(); it != vh.end(); ++it) {
		std::map<uint32_t, uint64_t>::const_iterator p = g_stallLastVec.find(it->first);
		const uint64_t d = it->second - (p == g_stallLastVec.end() ? 0 : p->second);
		if (d) dvec[it->first] = d;
	}
	StallEntry picked[16];
	int npick = 0;
	for (int rank = 0; rank < 12 && rank < 16; rank++) {
		uint64_t c; uint32_t k;
		if (!stallPickTop(dvec, picked, npick, c, k)) break;
		picked[npick].count = c; picked[npick].key = k; npick++;
		debug("  int %02Xh AH=%02X  %llu calls", k & 0xFF, (k >> 8) & 0xFF, (unsigned long long)c);
	}
	g_stallLastVec = vh;

	// Guest-side input + video state: an empty ring with a hot INT 16h AH=01 means the
	// guest is waiting for a key the host never delivered.
	StjrKbd &kb = kern.kbd();
	debug("  kbd ring head=%d tail=%d p60=%02X st64=%02X cmd=%d active=%d | int16=%llu int10=%llu int33=%llu int21=%llu int2f=%llu",
	      (int)kb.ringHead(), (int)kb.ringTail(), kb.port60(), kb.status64(), (int)kb.command(),
	      (int)kb.active(),
	      (unsigned long long)kern.callCount(0x16), (unsigned long long)kern.callCount(0x10),
	      (unsigned long long)kern.callCount(0x33), (unsigned long long)kern.callCount(0x21),
	      (unsigned long long)kern.callCount(0x2F));
	debug("  vga mode=0x%02X cols=%d lines=%d mouse=(%.0f,%.0f) btn=%02X palHash=%08X",
	      (int)cpu.readMem8(0x449), (int)cpu.readMem16(0x44A), (int)cpu.readMem16(0x484),
	      kern.mX(), kern.mY(), kern.mButtons(), g_stallPalHash);
	stallTopIps(cpu, 10);
}

// ScummVM's mixer output sample rate (fetched at init). Audio streams are fed at
// THIS rate so ScummVM's channel resampler (low-quality linear) never has to
// resample them. Resampling the MT-32 stream (native ~32000 Hz) down to the mixer
// rate introduced broadband aliasing that sounded like garble/distortion; feeding
// at the mixer rate lets mt32emu (which has a high-quality SampleRateConverter)
// do the conversion and eliminates the artifact. Overridable via STJR86_MIXRATE.
static int g_mixerRate = 22050;

// Band-limited (Lanczos3) resampler used to feed the SB + PC-speaker stream to the
// mixer at the mixer's output rate. ScummVM's per-channel resampler is plain linear
// interpolation with no low-pass, so linearly upsampling the 22050 Hz SB stream to
// 44100 left spectral images -- a harsh high-frequency "static" that corrupted both
// SFX and (by summation) music. Upsampling here with a proper windowed-sinc kernel
// removes those images; the QueuingAudioStream is then created at the mixer rate so
// the mixer simply copies it (no resample, no images). Stateful across frames.
struct StjrSincResampler {
	double inRate, outRate, ratio;
	std::vector<int16_t> buf;   // persistent input history for inter-frame continuity
	double pos;                 // fractional source index of the next output sample
	enum { HW = 4 };            // kernel half-width (taps around the read position)
	StjrSincResampler(double ir, double or_) : inRate(ir), outRate(or_), ratio(ir / or_), pos(0.0) {}
	void push(const int16_t *s, int n) { buf.insert(buf.end(), s, s + n); }
	static double kern(double x) {           // Lanczos3 windowed sinc, radius 3
		if (x == 0.0) return 1.0;
		if (x >= 3.0 || x <= -3.0) return 0.0;
		const double pi = 3.14159265358979323846;
		double px = pi * x;
		return (std::sin(px / 3.0) * std::sin(px)) / ((px / 3.0) * px);
	}
	int pull(int16_t *out, int maxOut) {     // emit output from buffered input
		int produced = 0;
		while (produced < maxOut) {
			int base = (int)std::floor(pos);
			int i0 = base - HW + 1;
			int i1 = base + HW;
			if (i1 >= (int)buf.size()) break;        // need more trailing input
			double acc = 0.0, wsum = 0.0;
			for (int i = i0; i <= i1; i++) {
				double w = kern(pos - (double)i);
				double s = (i >= 0) ? (double)buf[i] : 0.0;   // silence before start
				acc += w * s; wsum += w;
			}
			double v = acc / (wsum > 0.0 ? wsum : 1.0);
			if (v > 32767.0) v = 32767.0;
			if (v < -32768.0) v = -32768.0;
			out[produced++] = (int16_t)(v >= 0.0 ? v + 0.5 : v - 0.5);
			pos += ratio;
		}
		size_t drop = 0;                            // bound memory, keep HW context
		if (pos > (double)HW) drop = (size_t)(std::floor(pos) - (double)HW);
		if (drop > 0) { buf.erase(buf.begin(), buf.begin() + drop); pos -= (double)drop; }
		return produced;
	}
};

// Per-channel volume (0..255) we use when starting our audio streams. ScummVM's
// mixer sums every active stream into a single signed 16-bit bus and clips the
// result. MT-32 music is modest (peak ~12k) but SB digital SFX sit near full
// scale, so SB+OPL+MT-32 summed together overflowed int16 -> hard clipping on
// the live mix (harsh fuzz on music AND effects). Giving every stream a common
// headroom factor keeps the sum in range. Overridable via STJR86_VOL.
static int g_streamVol = 150;

// Known BIOS_DEFAULT_*_LOCATION addresses (DOSBox's include/bios.h): when the
// game does a FAR CALL into these (e.g. vec 8's IVT target at F000:FEA5),
// intercept and dispatch the C++ handler instead of executing zeros.
struct RomStub {
	uint16_t ip;
	uint8_t  vec;
};
static const RomStub kRomStubs[] = {
	{ 0xFEA5, 0x08 },   // BIOS_DEFAULT_IRQ0_LOCATION (timer)
	{ 0xE987, 0x09 },   // BIOS_DEFAULT_IRQ1_LOCATION (keyboard)
	{ 0xFF55, 0x0A },   // BIOS_DEFAULT_IRQ2_LOCATION (cascade)
	{ 0xFF53, 0xFF },   // BIOS_DEFAULT_HANDLER_LOCATION (default)
};

static uint8_t lookupRomStubVec(uint16_t ip, Stjr86Cpu &cpu) {
	for (const auto &s : kRomStubs) if (s.ip == ip) return s.vec;
	// Fallback: any IVT entry pointing to F000:<this IP>.
	for (int v = 0; v < 0x100; v++) {
		uint32_t la = (uint32_t)v * 4;
		if (cpu.readMem16(la + 2) == 0xF000 && cpu.readMem16(la) == ip) return (uint8_t)v;
	}
	return 0xFF;   // not found
}

// DOSBox's INT8_Handler work that the F000 stub does on top of the trap.
static void romTimerTick(Stjr86Cpu &cpu) {
	uint32_t t = cpu.readMem32(0x46C) + 1;
	cpu.writeMem32(0x46C, t);
	uint8_t mv = cpu.readMem8(0x48C);
	if (mv) cpu.writeMem8(0x48C, (uint8_t)(mv - 1));
	cpu.writeMem8(0x48E, cpu.readMem8(0x48E) & 0xF0);
}

// DOSBox's CB_IRQ1 work that the F000 stub does on top of the trap: read the
// 8042 output buffer (port 0x60) and run the BIOS keyboard translation (BDA
// ring + shift flags).  Same path the kernel uses for the IVT vec 9 case
// (>= 0xC000).
static void romKbdIrq1(Stjr86Cpu &cpu, Stjr86Kernel &kern) {
	kern.kbd().irq1(kern.kbd().readPort60());
}

// M4: KeyCode -> PC AT set-1 scan code.  High byte = 0xE0 prefix when the
// key is an extended-encoding key (arrows, navigation pad, RCtrl/RAlt, KP
// Enter, KP Divide, etc.).  0 = unmapped (ignored).
static uint16_t keycodeToATScan(Common::KeyCode kc) {
	if (kc >= Common::KEYCODE_a && kc <= Common::KEYCODE_z) {
		static const uint8_t tbl[26] = {
			0x1E,0x30,0x2E,0x20,0x12,0x21,0x22,0x23,0x17,0x24, // a..j
			0x25,0x26,0x32,0x31,0x18,0x19,0x10,0x13,0x1F,0x14, // k..t
			0x16,0x2F,0x11,0x2D,0x15,0x2C                       // u..z
		};
		return tbl[kc - Common::KEYCODE_a];
	}
	if (kc >= Common::KEYCODE_1 && kc <= Common::KEYCODE_9)
		return (uint16_t)(kc - Common::KEYCODE_1) + 0x02;
	if (kc == Common::KEYCODE_0) return 0x0B;
	switch (kc) {
	case Common::KEYCODE_ESCAPE:       return 0x01;
	case Common::KEYCODE_BACKSPACE:    return 0x0E;
	case Common::KEYCODE_TAB:          return 0x0F;
	case Common::KEYCODE_RETURN:       return 0x1C;
	case Common::KEYCODE_SPACE:        return 0x39;
	case Common::KEYCODE_MINUS:        return 0x0C;
	case Common::KEYCODE_EQUALS:       return 0x0D;
	case Common::KEYCODE_LEFTBRACKET:  return 0x1A;
	case Common::KEYCODE_RIGHTBRACKET: return 0x1B;
	case Common::KEYCODE_SEMICOLON:    return 0x27;
	case Common::KEYCODE_QUOTE:        return 0x28;
	case Common::KEYCODE_BACKQUOTE:    return 0x29;
	case Common::KEYCODE_COMMA:        return 0x33;
	case Common::KEYCODE_PERIOD:       return 0x34;
	case Common::KEYCODE_SLASH:        return 0x35;
	case Common::KEYCODE_BACKSLASH:    return 0x2B;
	case Common::KEYCODE_CAPSLOCK:     return 0x3A;
	case Common::KEYCODE_LSHIFT:       return 0x2A;
	case Common::KEYCODE_RSHIFT:       return 0x36;
	case Common::KEYCODE_LCTRL:        return 0x1D;
	case Common::KEYCODE_RCTRL:        return 0xE01D;
	case Common::KEYCODE_LALT:         return 0x38;
	case Common::KEYCODE_RALT:         return 0xE038;
	case Common::KEYCODE_F1:           return 0x3B;
	case Common::KEYCODE_F2:           return 0x3C;
	case Common::KEYCODE_F3:           return 0x3D;
	case Common::KEYCODE_F4:           return 0x3E;
	case Common::KEYCODE_F5:           return 0x3F;
	case Common::KEYCODE_F6:           return 0x40;
	case Common::KEYCODE_F7:           return 0x41;
	case Common::KEYCODE_F8:           return 0x42;
	case Common::KEYCODE_F9:           return 0x43;
	case Common::KEYCODE_F10:          return 0x44;
	case Common::KEYCODE_KP0:          return 0x52;
	case Common::KEYCODE_KP1:          return 0x4F;
	case Common::KEYCODE_KP2:          return 0x50;
	case Common::KEYCODE_KP3:          return 0x51;
	case Common::KEYCODE_KP4:          return 0x4B;
	case Common::KEYCODE_KP5:          return 0x4C;
	case Common::KEYCODE_KP6:          return 0x4D;
	case Common::KEYCODE_KP7:          return 0x47;
	case Common::KEYCODE_KP8:          return 0x48;
	case Common::KEYCODE_KP9:          return 0x49;
	case Common::KEYCODE_KP_PERIOD:    return 0x53;
	case Common::KEYCODE_KP_MULTIPLY:  return 0x37;
	case Common::KEYCODE_KP_MINUS:     return 0x4A;
	case Common::KEYCODE_KP_PLUS:      return 0x4E;
	case Common::KEYCODE_KP_ENTER:     return 0xE01C;
	case Common::KEYCODE_KP_DIVIDE:    return 0xE035;
	case Common::KEYCODE_UP:           return 0xE048;
	case Common::KEYCODE_DOWN:         return 0xE050;
	case Common::KEYCODE_RIGHT:        return 0xE04D;
	case Common::KEYCODE_LEFT:         return 0xE04B;
	case Common::KEYCODE_INSERT:       return 0xE052;
	case Common::KEYCODE_HOME:         return 0xE047;
	case Common::KEYCODE_END:          return 0xE04F;
	case Common::KEYCODE_PAGEUP:       return 0xE049;
	case Common::KEYCODE_PAGEDOWN:     return 0xE051;
	case Common::KEYCODE_DELETE:       return 0xE053;
	default:                           return 0;
	}
}

// Inject a hardware IRQ.  DOSBox semantics: a CPU that executed HLT (idle loop) is
// resumed by the next maskable hardware IRQ *when interrupts are enabled* (IF set);
// our Cpu::doInterrupt() does NOT clear the halted flag, so we clear it here so the
// ISR actually runs.  If IF is clear a HLT is a true halt (wait for NMI) -- ignore the
// IRQ, matching DOSBox.
static void stjrInjectIrq(Stjr86Cpu &cpu, uint8_t vec) {
	if (cpu.halted) {
		if (!(cpu.flags & Stjr86Cpu::fIF)) return;
		cpu.halted = false;
	}
	cpu.injectInterrupt(vec);
}

// Push a host key event onto the 8042 queue and fire IRQ1 (vec 9).  For
// extended keys, push 0xE0 then the primary code, then fire IRQ1 once -- the
// kernel's irq1() tracks the 0xE0 prefix via flags3 bit 1.
static void hostKey(Stjr86Cpu &cpu, Stjr86Kernel &kern, Common::KeyCode kc, bool down) {
	uint16_t sc16 = keycodeToATScan(kc);
	if (g_stallDbg)
		debug("STJR86 kbd: kc=%d %s -> sc=%04X %s (ring head=%d tail=%d)", (int)kc, down ? "down" : "up",
		      sc16, sc16 == 0 ? "UNMAPPED" : "", (int)kern.kbd().ringHead(), (int)kern.kbd().ringTail());
	if (sc16 == 0) return;   // unmapped
	uint8_t hi = (uint8_t)(sc16 >> 8);
	uint8_t lo = (uint8_t)(sc16 & 0xFF);
	if (down) {
		if (hi) kern.kbd().pushKey(hi);   // typically 0xE0
		kern.kbd().pushKey(lo);
	} else {
		if (hi) kern.kbd().pushKey(hi);
		kern.kbd().pushKey(lo | 0x80);    // AT release byte
	}
	stjrInjectIrq(cpu, 0x09);
}

// Run the CPU for one virtual frame, advancing hostMs proportionally.
// Returns false if the CPU halted or hit an unsupported opcode.
static bool runOneFrame(Stjr86Cpu &cpu, Stjr86Kernel &kern,
                        double frameStartMs) {
	for (int i = 0; i < g_instrPerFrame; i++) {
		// ROM callback intercept: when the program FAR-CALLs a BIOS handler
		// address in CS=0xF000 (e.g. vec 8's IVT target at F000:FEA5), the
		// stub bytes would execute as zeros. Dispatch the C++ handler and
		// IRETF back to the FAR CALL's caller (matching the 2-word push).
		if (cpu.r.cs == 0xF000) {
			uint16_t ip = (uint16_t)cpu.ip;
			uint8_t vec = lookupRomStubVec(ip, cpu);
			if (vec != 0xFF) {
				if (vec == 0x08) romTimerTick(cpu);
				else if (vec == 0x09) romKbdIrq1(cpu, kern);
				// DOSBox's CB_IRQ*/default-handler raw callbacks at F000:xxxx always
				// end in IRET (CORE_IRQRET), popping IP, CS and FLAGS (6 bytes) - even
				// when the caller reached them via a far CALL that pushed only 4.  Popping
				// just 4 desyncs the stack by 2 bytes; when the caller's next instruction
				// is itself a RETF this corrupts control flow (observed: TREKJR quits via
				// a spurious INT 20h right after the Interplay logo).  Match DOSBox: pop 6.
				uint32_t ssp = cpu.segOff(cpu.r.ss, cpu.r.sp);
				uint16_t rip = cpu.readMem16(ssp + 0);
				uint16_t rcs = cpu.readMem16(ssp + 2);
				uint16_t rfl = cpu.readMem16(ssp + 4);
				cpu.r.sp += 6;
				cpu.r.cs = rcs;
				cpu.ip = rip;
				cpu.flags = rfl;
				continue;
			}
		}
		if (g_stallDbg && (i & 0x3FF) == 0)
			g_ipHist[((uint32_t)cpu.r.cs << 16) | (uint16_t)cpu.ip]++, g_ipSamples++;
		if (!cpu.step()) {
			g_instrExec += (uint64_t)i;
			if (g_stallDbg && cpu.halted) g_haltCount++;
			return false;
		}
		double frac = (double)i / (double)g_instrPerFrame;
		kern.vga().setHostMs(frameStartMs + frac * FRAME_MS);
	}
	g_instrExec += (uint64_t)g_instrPerFrame;
	return true;
}

// --- MPU-401 device model + MT-32 synth -------------------------------------
// A compact MPU-401 emulation matching DOSBox's externally observable behaviour
// for the two modes STJR-style MIDI drivers use:
//   * UART mode        - every write to 0x330 is a raw MIDI byte.
//   * send data (0xd#) - subsequent 0x330 writes are MIDI message bytes.
// Command writes (0x331) always queue an ACK (0xfe) so the driver's reset poll
// terminates.  The MIDI bytes are buffered and fed to MT32Emu once per frame.
#ifdef USE_MT32EMU
static FILE *g_mpuLog = nullptr;   // STJR86_MPU_LOG=/abs/path.txt raw 0x330/0x331 protocol trace
static FILE *g_sbRateLog = nullptr;   // STJR86_SB_RATE_LOG=/abs/path.txt SB DMA mode/rate trace
static const bool g_fakeMusic = getenv("STJR86_FAKE") != nullptr;   // synthetic queue-path self-test

// The game emits General MIDI over the MPU-401 (it sends SC-55 + XG init and
// General MIDI program numbers, and writes no OPL).  The bundled MT-32 emulator
// has no GM mode, so feeding GM program numbers straight to it selects MT-32
// patch #N directly - e.g. GM 41 (Viola) lands on MT-32 "Ice Rain" (noise) and
// GM 3 (Honky-tonk Pno) on "AcouMidTom" (a tom-tom drum) - which is the buzzing,
// wrong-instrument music.  The real MT-32 has a General MIDI mode that remaps
// each GM program to the MT-32 patch that best matches it; this table is that
// remap (derived by inverting ScummVM's MT-32->GM table, with hand-picked
// fallbacks for the few GM programs it does not cover).  Program-change data
// bytes are rewritten through it before reaching the synth.  Set STJR86_GMMAP=0
// to feed the raw GM numbers straight through (reproduces the old behaviour).
static bool g_gmmap = true;
static const uint8_t kGmToMt32[128] = {
	  0,   1,   0,   7,   3,   4,  16,  19,  22, 101,  22,  97, 104, 103, 102,  99,
	  8,   9,  10,  12,  14,  15,  87,  15,  59,  60,  61,  62,  61,  61,  61,  59,
	 64,  65,  66,  70,  68,  69,  28,  29,  52,  52,  54,  56,  48,  51,  57, 112,
	 48,  50,  48,  48,  34,  34,  34, 122,  88,  90,  94,  92,  92,  95,  24,  25,
	 78,  79,  80,  81,  42,  85,  86,  82,  74,  72,  76,  77, 110, 107, 108,  47,
	 47,  99,  47,  61,  34,  39,  44,  43,  32,  33,  32,  37,  37,  41,  36, 126,
	 37,  36,  35,  37,  44,  41,  59,  45,  63,  22,  76, 105,  84, 101, 112, 106,
	121,  48, 115, 115, 117, 113, 116,  37, 124, 111,  37, 124, 123, 101, 126, 127
};

struct StjrMpu401 {
	MT32Emu::Service svc;
	bool opened = false;
	bool uart = false;          // DOSBox default: reset leaves intelligent off; 0x3f -> UART
	uint8_t commandByte = 0;    // 0xe# intelligent command awaiting one data byte
	bool wsd = false;           // intelligent "send data" (0xd0-0xd7) active
	bool wsm = false;           // intelligent "send system message" (0xdf)
	uint8_t runningStatus = 0;  // MIDI running status for the GM->MT-32 program remap
	bool inSysex = false;       // inside a 0xF0..0xF7 system-exclusive block
	std::vector<uint8_t> ackQueue;   // bytes the host may read back (ACK/responses)
	std::vector<uint8_t> midiBuf;    // MIDI bytes to feed to the synth this frame

	void reset() { uart = false; commandByte = 0; wsd = wsm = false; ackQueue.clear(); runningStatus = 0; inSysex = false; }
	void queueByte(uint8_t b) { if (ackQueue.size() < 16) ackQueue.push_back(b); }
	bool statusEmpty() const { return ackQueue.empty(); }
	uint8_t readData() {
		if (!ackQueue.empty()) { uint8_t b = ackQueue.front(); ackQueue.erase(ackQueue.begin()); return b; }
		return 0xfe;   // MSG_MPU_ACK
	}
	void writeCommand(uint8_t v) {
		if (v == 0xff) { reset(); queueByte(0xfe); return; }              // reset -> ACK
		if (v == 0x3f) { uart = true; wsd = wsm = false; queueByte(0xfe); return; } // UART mode
		if (v >= 0xd0 && v <= 0xd7) { wsd = true;  wsm = false; queueByte(0xfe); return; } // send data
		if (v == 0xdf)            { wsm = true;  wsd = false; queueByte(0xfe); return; } // send system message
		switch (v) {
		case 0xe0: case 0xe1: case 0xe2: case 0xe4: case 0xe6:
		case 0xe7: case 0xec: case 0xed: case 0xee: case 0xef:
			commandByte = v; queueByte(0xfe); return;   // intelligent command with one data byte
		case 0xac: queueByte(0xfe); queueByte(0x01); return;  // request version -> ACK, 1
		case 0xad: queueByte(0xfe); queueByte(0x00); return;  // request revision -> ACK, 0
		case 0xaf: queueByte(0xfe); queueByte(100);  return;  // request tempo -> ACK, tempo
		default:   queueByte(0xfe); return;                   // ACK everything else (matches DOSBox)
		}
	}
	void writeData(uint8_t v) {
		if (commandByte) { commandByte = 0; return; }            // consume intelligent command data
		if (!(uart || wsd || wsm)) return;                       // intelligent data-buffer modes: ignore
		// Emulate MT-32 GM mode: rewrite General MIDI program-change numbers to the
		// matching MT-32 patch.  Only the data byte of a Program Change (0xCn, one
		// data byte) is touched; SysEx and running status are tracked so nothing else
		// is corrupted.
		if (g_gmmap) {
			if (inSysex) {
				if (v == 0xF7) inSysex = false;
			} else if (v == 0xF0) {
				inSysex = true;
			} else if (v >= 0xF8) {
				// system realtime: interleaves, does not alter running status
			} else if (v >= 0x80) {
				runningStatus = v;                               // channel voice mode / status
			} else if ((runningStatus & 0xF0) == 0xC0) {
				v = kGmToMt32[v & 0x7F];                         // program number -> MT-32 patch
			}
		}
		midiBuf.push_back(v);
	}
};

// Locate + load the MT-32 ROMs and open the synth.  ROMs are taken from
// STJR86_MT32_DIR if set, else ScummVM's configured extra/default path (the same
// Common::File search the built-in MT-32 driver uses).  Prefers MT32, falls back
// to CM32L, matching ScummVM's MidiDriver_MT32.
static bool stjrMpuInitSynth(StjrMpu401 &mpu) {
	const char *dir = getenv("STJR86_MT32_DIR");
	const char *gm = getenv("STJR86_GMMAP");
	if (gm) g_gmmap = (*gm != '0');
	debug("STJR86 MT32: GM->MT-32 program remap %s (STJR86_GMMAP)", g_gmmap ? "ON" : "OFF");
	// ScummVM's Common::File resolves paths against the SearchSet, NOT the raw
	// filesystem, so an arbitrary STJR86_MT32_DIR is not found unless it is first
	// registered as a search directory (previously it only worked when the cwd
	// happened to be the ROM dir).  Register it, then use the normal Common::File search
	// which also covers ScummVM's configured extra/default path.
	if (dir && *dir)
		SearchMan.addDirectory(Common::Path(dir));
	auto loadFile = [&](const char *name) -> std::vector<uint8_t> {
		std::vector<uint8_t> out;
		Common::File f;
		if (f.open(name)) {
			out.resize((size_t)f.size());
			if (f.read(out.data(), out.size()) != (uint32_t)out.size()) out.clear();
		}
		return out;
	};
	std::vector<uint8_t> ctrl = loadFile("MT32_CONTROL.ROM");
	if (ctrl.empty()) ctrl = loadFile("CM32L_CONTROL.ROM");
	std::vector<uint8_t> pcm = loadFile("MT32_PCM.ROM");
	if (pcm.empty()) pcm = loadFile("CM32L_PCM.ROM");
	if (ctrl.empty() || pcm.empty()) {
		debug("STJR86 MT32: MT32_CONTROL.ROM/MT32_PCM.ROM (or CM32L_*) not found "
		      "- set ScummVM's extra path to the ROM dir or STJR86_MT32_DIR; MPU-401 music disabled");
		return false;
	}
	mpu.svc.createContext();
	if (mpu.svc.addROMData(ctrl.data(), ctrl.size()) != MT32EMU_RC_ADDED_CONTROL_ROM) {
		debug("STJR86 MT32: adding control ROM failed"); mpu.svc.freeContext(); return false;
	}
	if (mpu.svc.addROMData(pcm.data(), pcm.size()) != MT32EMU_RC_ADDED_PCM_ROM) {
		debug("STJR86 MT32: adding PCM ROM failed"); mpu.svc.freeContext(); return false;
	}
	// Render the synth at ScummVM's mixer output rate. This MUST be set BEFORE
	// openSynth() (mt32emu applies it on the next open). mt32emu's internal
	// SincResampler (MT32EMU_WITH_INTERNAL_RESAMPLER=1) then produces g_mixerRate
	// directly, so the QueuingAudioStream equals the mixer rate and ScummVM's
	// mixer uses copyConvert -- no resampling. ScummVM's own upsample is plain
	// linear interpolation (no low-pass), which left spectral images (harsh hash)
	// when upsampling the native 32000 Hz stream to 44100. Setting the rate here
	// eliminates that entirely.
	mpu.svc.setStereoOutputSampleRate((double)g_mixerRate);
	if (mpu.svc.openSynth() != MT32EMU_RC_OK) {
		debug("STJR86 MT32: openSynth failed"); mpu.svc.freeContext(); return false;
	}
	mpu.svc.setOutputGain(1.0f);
	mpu.svc.setReverbOutputGain(1.0f);
	// Immediate playback: our MIDI feeding is synchronous to sample generation.
	mpu.svc.setMIDIDelayMode(MT32Emu::MIDIDelayMode_IMMEDIATE);
	mpu.opened = true;
	debug("STJR86 MT32: synth opened, stereo rate %u Hz", (unsigned)mpu.svc.getActualStereoOutputSamplerate());
	return true;
}
#endif

Common::Error Stjr86EmuStub::bootAndRun(const std::string &dataDir,
                                       const std::string &isoPath) {
	// Locate TREKJR.EXE. The user may have added either the game root directory
	// (the "Star Trek: Judgment Rites" folder that holds the TREK2 install plus the
	// CD data), or the TREK2 install directory itself. Resolve the install directory
	// (the folder containing TREKJR.EXE) and the C: root that maps to C:\TREK2.
	const Common::Path base(dataDir.c_str());
	const Common::Path exeInTrek2 = base / "TREK2" / "TREKJR.EXE";
	const Common::Path exeInBase  = base / "TREKJR.EXE";

	Common::Path exe;
	std::string rootForC;   // host dir such that <rootForC>/TREK2 == install dir
	if (Common::FSNode(exeInTrek2).exists()) {
		exe = exeInTrek2;
		rootForC = dataDir;
	} else if (Common::FSNode(exeInBase).exists()) {
		// dataDir is already the TREK2 install dir; its parent is the C: root.
		exe = exeInBase;
		rootForC = Common::FSNode(base).getParent().getPath().toString(Common::Path::kNativeSeparator).c_str();
	} else {
		debug("STJR86: TREKJR.EXE not found under '%s' (tried TREK2/ and directly)", dataDir.c_str());
		return Common::kPathDoesNotExist;
	}

	const std::string exeStr = exe.toString(Common::Path::kNativeSeparator).c_str();
	debug("STJR86: TREKJR.EXE='%s'  C: root='%s'  ISO='%s'",
	      exeStr.c_str(), rootForC.c_str(), isoPath.c_str());

	Startrek::Stjr86Cpu cpu;
	Startrek::Stjr86Kernel kern;
	// The kernel maps guest C:\<path> to <root>/...; C:\TREK2 is the install dir, so
	// _root must be the directory that contains TREK2.
	kern.init(&cpu, rootForC.c_str());
	if (!isoPath.empty()) kern.setIsoPath(isoPath);

	const std::string canonName = "C:\\TREK2\\TREKJR.EXE";
	if (!kern.bootExe(&cpu, exeStr, canonName, "", false)) {
		debug("STJR86: bootExe failed for '%s' (lastUnknown=[%s])", exeStr.c_str(), kern.lastUnknown());
		return Common::kPathNotFile;
	}
	cpu.interruptHook = [&](int vec, Startrek::Stjr86Cpu &c) -> bool {
		return kern.interrupt(vec, c);
	};
	// STJR86_WWATCH=<hex linear>: log writes into that 32-byte window (CPU side).
	if (const char *w = getenv("STJR86_WWATCH")) {
		uint32_t v = 0;
		while (*w) {
			if (*w >= '0' && *w <= '9') v = v * 16 + (uint32_t)(*w - '0');
			else if (*w >= 'a' && *w <= 'f') v = v * 16 + (uint32_t)(*w - 'a' + 10);
			else if (*w >= 'A' && *w <= 'F') v = v * 16 + (uint32_t)(*w - 'A' + 10);
			else break;
			w++;
		}
		g_watchWrtAddr = v;
		if (*w == ':') {
			w++;
			uint32_t sz = 0;
			while (*w >= '0' && *w <= '9') { sz = sz * 10 + (uint32_t)(*w - '0'); w++; }
			if (sz) g_watchWrtSize = sz;
		}
		debug("STJR86: write watchpoint on linear %05X..%05X (STJR86_WWATCH)", v, v + g_watchWrtSize - 1);
	}
	// STJR86_WVAL=<hex>[:lo-hi]: value watch on guest writes (see stjr86.h).
	if (const char *w = getenv("STJR86_WVAL")) {
		auto hexv = [](const char *&p) { uint32_t v = 0;
			while (*p && *p != '-') {
				if (*p >= '0' && *p <= '9') v = v * 16 + (uint32_t)(*p - '0');
				else if (*p >= 'a' && *p <= 'f') v = v * 16 + (uint32_t)(*p - 'a' + 10);
				else if (*p >= 'A' && *p <= 'F') v = v * 16 + (uint32_t)(*p - 'A' + 10);
				else break;
				p++;
			}
			return v; };
		g_watchWval = hexv(w);
		g_watchWvalLo = 0, g_watchWvalHi = 0xFFFFF;
		if (*w == ':') {
			w++;
			g_watchWvalLo = hexv(w);
			if (*w == '-') { w++; g_watchWvalHi = hexv(w); }
		}
		debug("STJR86: value watch %04X in %05X..%05X (STJR86_WVAL)", g_watchWval, g_watchWvalLo, g_watchWvalHi);
	}
	// STJR86_IMGWATCH=1: flag DOS reads that land inside the guest's loaded .EXE image.
	g_imgWatch = getenv("STJR86_IMGWATCH") != nullptr;
	// STJR86_WATCH=<hex>: watch BX (16-bit, hex) and keep an instruction pipe.
	if (const char *w = getenv("STJR86_WATCH")) {
		uint32_t v = 0;
		while (*w) {
			if (*w >= '0' && *w <= '9') v = v * 16 + (uint32_t)(*w - '0');
			else if (*w >= 'a' && *w <= 'f') v = v * 16 + (uint32_t)(*w - 'a' + 10);
			else if (*w >= 'A' && *w <= 'F') v = v * 16 + (uint32_t)(*w - 'A' + 10);
			else break;
			w++;
		}
		g_watchVal = v & 0xFFFF;
		debug("STJR86: BX watchpoint = %04X + %u-entry instruction pipe (STJR86_WATCH)",
		      g_watchVal, kStjrPipeSize);
	}
	// STJR86_ALLOC=1: trace the guest's private heap manager (see watchStep).
	g_allocTrace = getenv("STJR86_ALLOC") != nullptr;
	if (g_allocTrace)
		debug("STJR86: heap-manager trace ON (STJR86_ALLOC)");
	// The instruction pipe and the image-clobber detector live in the step hook.
	if (getenv("STJR86_WATCH") || g_imgWatch || g_allocTrace)
		cpu.stepHook = [&](Startrek::Stjr86Cpu &c) { watchStep(c, kern); };
	// STJR86_AUDIO_DEBUG=1: histogram audio-device port traffic + count samples produced
	// by the SB/PC-speaker pipeline, printed every ~3s and at exit.  Lets us tell, in
	// gameplay, whether the game drives SB DMA, MPU-401 (MIDI), AdLib/OPL, PC speaker,
	// or none (Redbook CD audio) - and whether our mixer is actually getting samples.
	const bool aDbg = getenv("STJR86_AUDIO_DEBUG") != nullptr;
	// STJR86_INSTR=<n> overrides the per-frame instruction budget (default 50000).
	if (const char *e = getenv("STJR86_INSTR")) {
		int v = 0; while (*e >= '0' && *e <= '9') { v = v * 10 + (*e - '0'); e++; }
		if (v > 0) g_instrPerFrame = v;
	}
	g_stallDbg = getenv("STJR86_STALL") != nullptr;
	if (g_stallDbg)
		debug("STJR86: stall diagnostic ON (STJR86_STALL) - CS:IP hot spots + INT/kbd/VGA state every 3s");
	debug("STJR86: per-frame instruction budget = %d (STJR86_INSTR)", g_instrPerFrame);
	// Determine the mixer's output rate so all our audio streams are fed at it.
	{
		Audio::Mixer *mix0 = g_system->getMixer();
		if (mix0) { uint r = mix0->getOutputRate(); if (r >= 8000 && r <= 192000) g_mixerRate = (int)r; }
		if (const char *e = getenv("STJR86_MIXRATE")) {
			int v = 0; while (*e >= '0' && *e <= '9') { v = v * 10 + (*e - '0'); e++; }
			if (v >= 8000 && v <= 192000) g_mixerRate = v;
		}
		if (const char *e = getenv("STJR86_VOL")) {
			int v = 0; while (*e >= '0' && *e <= '9') { v = v * 10 + (*e - '0'); e++; }
			if (v >= 0 && v <= 255) g_streamVol = v;
		}
		debug("STJR86: mixer output rate = %d Hz, stream channel volume = %d (STJR86_VOL)", g_mixerRate, g_streamVol);
	}
	std::map<uint16_t,uint64_t> aWr, aRd;
	uint64_t totSbSamples = 0, totSpkSamples = 0;
	// Optional SB WAV dump (driver-only diagnostic): STJR86_SB_WAV=/abs/path.wav writes
	// the mono 16-bit @22050 stream actually queued to the SB SFX stream, so the real
	// sample data can be inspected/played offline.  No effect when the env is unset.
	std::vector<int16_t> sbWav; const int sbWavRate = g_mixerRate;   // dumped stream is now upsampled
	const bool sbWavOn = getenv("STJR86_SB_WAV") != nullptr;
	std::vector<int16_t> spkWav; const int spkWavRate = 22050;   // native 22050 speaker (kSpkMixerRate)
	const bool spkWavOn = getenv("STJR86_SPK_WAV") != nullptr;
	if (const char *rl = getenv("STJR86_SB_RATE_LOG")) g_sbRateLog = fopen(rl, "wb");
	// Optional MT-32 WAV dump (driver-only diagnostic): STJR86_MT32_WAV=/abs/path.wav writes
	// the stereo 16-bit @mt32Rate music stream actually queued, so the music path can be
	// inspected/played offline (independent of SB).  No effect when the env is unset.
	std::vector<int16_t> mt32Wav; int mt32WavRate = 22050;
	const bool mt32WavOn = getenv("STJR86_MT32_WAV") != nullptr;
	// Raw MIDI byte stream fed to the synth (STJR86_MIDI_FILE=/abs/path.bin) to inspect framing.
	std::vector<uint8_t> midiAll; const bool midiDumpOn = getenv("STJR86_MIDI_FILE") != nullptr;
	int sbRunMin = 32767, sbRunMax = -32768;   // running SB sample amplitude over the whole run
	std::string sbTrace; int sbGapRun = 0, sbGapMax = 0, sbActiveFrames = 0, sbTotalFrames = 0;
	// Queue-depth estimate: the mixer consumes the QueuingAudioStream in real time
	// (g_mixerRate samples/s); we produce at virtual time. depth = queued - consumed;
	// depth < 0 means the mixer ran the queue dry -> silence dropout + resume click
	// (the live-only artifact sb.wav cannot show). sbDepthMin records the worst case.
	double sbQueuedUp = 0.0, sbDepthMin = 1e18;

	// --- SB16 FM (OPL3) music emulation -------------------------------------
	// STJR selects its music driver from trek2.cfg (music=A002 => Sound Blaster
	// FM / OPL3).  The shared kernel models SB DSP (digital) + PC speaker but NOT
	// the OPL3 FM chip, so music would be silent.  We drive the raw DOSBox dbopl
	// Chip here from the game's writes to 0x388-0x38D and mix its output into a
	// dedicated music QueuingAudioStream.  STJR86_NOOPL=1 disables it.
	static const int kOplRate = 22050;
	OPL::DOSBox::DBOPL::Chip *oplChip = nullptr;
	Audio::QueuingAudioStream *oplStream = nullptr;
	Audio::SoundHandle oplHandle;
	// Optional OPL (FM music) pre-mixer WAV dump (driver-only diagnostic).
	std::vector<int16_t> oplWav; int oplWavRate = kOplRate;
	StjrSincResampler *oplResL = nullptr, *oplResR = nullptr;  // 22050 -> g_mixerRate band-limit
	const bool oplWavOn = getenv("STJR86_OPL_WAV") != nullptr;
	uint oplSel = 0;
	uint64_t totOplSamples = 0;
	double oplSampleCarry = 0.0;
	const bool oplEnabled = getenv("STJR86_NOOPL") == nullptr;
#ifndef DISABLE_DOSBOX_OPL
	if (oplEnabled) {
		OPL::DOSBox::DBOPL::InitTables();
		oplChip = new OPL::DOSBox::DBOPL::Chip();
		oplChip->Setup(kOplRate);
		Audio::Mixer *mixerEarly = g_system->getMixer();
		// OPL renders natively at 22050 but the mixer runs at g_mixerRate (e.g. 44100);
		// queueing at 22050 made the mixer LINEARLY resample it (no low-pass) ->
		// spectral images -> harsh static. Band-limit here instead; mixer then copies.
		oplStream = Audio::makeQueuingAudioStream(g_mixerRate, true /*stereo*/);
		oplResL = new StjrSincResampler((double)kOplRate, (double)g_mixerRate);
		oplResR = new StjrSincResampler((double)kOplRate, (double)g_mixerRate);
		if (mixerEarly && oplStream)
			mixerEarly->playStream(Audio::Mixer::kMusicSoundType, &oplHandle, oplStream, -1,
			                        g_streamVol);
		else if (oplStream)
			delete oplStream;
	}
#else
	(void)oplEnabled;
#endif

	// --- MPU-401 + MT-32 music (MIDI) ----------------------------------------
	// See StjrMpu401 / stjrMpuInitSynth above.  Only active when MT32Emu is built
	// in and the ROMs load; otherwise MPU reads/writes fall through to the kernel
	// stub exactly as before (no regression when no ROMs are present).
#ifdef USE_MT32EMU
	StjrMpu401 mpu;
	Audio::QueuingAudioStream *mt32Stream = nullptr;
	Audio::SoundHandle mt32Handle;
	int mt32Rate = 0;
	uint64_t totMidiBytes = 0, totMidiSamples = 0;
	double mt32Carry = 0.0;
	// Stereo band-limited resamplers (L/R) that upsample the synth's native output
	// rate to the mixer rate. Declared at function scope so the render loop can use
	// them; allocated in the init block below once mt32Rate is known.
	StjrSincResampler *mtResL = nullptr, *mtResR = nullptr;
	// TEMPORARY: the MIDI (MPU-401 + MT-32) music path is DISABLED by default so
	// only the Sound Blaster digital SFX + PC speaker drive the mixer while we
	// stabilize SB output.  When disabled, 0x330/0x331 fall through to the kernel
	// stub (DOSBox-style ACK 0xfe / status 0xbf), so the game's MIDI driver
	// handshake still completes and music is simply silent -- no hang, no static.
	// Set STJR86_MPU=1 to re-enable the synth (STJR86_NOMPU=1 still overrides).
	const bool mpuEnabled = getenv("STJR86_MPU") != nullptr &&
	                        getenv("STJR86_NOMPU") == nullptr;
	if (!mpuEnabled)
		debug("STJR86: MIDI/MT-32 disabled (Sound Blaster only); set STJR86_MPU=1 to re-enable.");
	if (mpuEnabled && stjrMpuInitSynth(mpu)) {
		// Render the synth at the mixer's output rate so ScummVM never resamples the
		// music stream (mt32emu's own SampleRateConverter is high quality; ScummVM's
		// per-channel linear resampler is not, and aliasing sounded like garble).
		// Rate was already requested in stjrMpuInitSynth (before openSynth).
		mt32Rate = (int)mpu.svc.getActualStereoOutputSamplerate();
		if (mt32Rate <= 0) mt32Rate = g_mixerRate;
		debug("STJR86 MT32: synth native rate %d Hz, mixer rate %d -> band-limiting in glue to mixer rate", mt32Rate, g_mixerRate);
		if (getenv("STJR86_NOREVERB")) { mpu.svc.setReverbEnabled(false); debug("STJR86 MT32: reverb disabled"); }
		// mt32emu's internal resampler is not always available (build-dependent), so
		// getActualStereoOutputSamplerate() may report the synth's native ~32000 Hz.
		// Handing that to the mixer makes ScummVM linearly upsample it to the mixer
		// rate -- plain linear interpolation, no low-pass -- which folds spectral
		// images above the source Nyquist back into band and sounds like harsh static.
		// So we band-limit (Lanczos3) the music ourselves from mt32Rate to g_mixerRate
		// and create the stream at the mixer rate; the mixer then simply copies it.
		mtResL = new StjrSincResampler((double)mt32Rate, (double)g_mixerRate);
		mtResR = new StjrSincResampler((double)mt32Rate, (double)g_mixerRate);
		mt32Stream = Audio::makeQueuingAudioStream(g_mixerRate, true /*stereo*/);
		Audio::Mixer *mixerMpu = g_system->getMixer();
		if (const char *ml = getenv("STJR86_MPU_LOG")) g_mpuLog = fopen(ml, "wb");
		if (mixerMpu && mt32Stream)
			mixerMpu->playStream(Audio::Mixer::kMusicSoundType, &mt32Handle, mt32Stream, -1,
			                     g_streamVol);
		else if (mt32Stream)
			delete mt32Stream;
	}
#endif

	cpu.portHook = [&](uint16_t port, uint8_t val, bool write, Startrek::Stjr86Cpu &) -> uint8_t {
		if (aDbg) { if (write) aWr[port]++; else aRd[port]++; }
#ifdef USE_MT32EMU
		// MPU-401 (MT-32/MIDI) at 0x330 (data) / 0x331 (command/status).  Handle in
		// the glue and do NOT forward to the kernel stub, so the game's reset/ACK
		// handshake completes and its MIDI bytes reach the MT-32 synth.
		if (mpu.opened && (port == 0x330 || port == 0x331)) {
			if (g_mpuLog) fprintf(g_mpuLog, "%c %03X %02X  [uart=%d wsd=%d wsm=%d cmd=%02X ackq=%d]\n",
			                      write?'W':'R', port, val, (int)mpu.uart, (int)mpu.wsd, (int)mpu.wsm,
			                      mpu.commandByte, (int)mpu.ackQueue.size());
			if (write) {
				if (port == 0x331) mpu.writeCommand(val);
				else               mpu.writeData(val);
				return 0;
			}
			if (port == 0x331) return mpu.statusEmpty() ? 0xbf : 0x3f;   // 0x80 set when queue empty
			return mpu.readData();                                       // 0x330: queued reply or ACK
		}
#endif
		if (write) {
#ifndef DISABLE_DOSBOX_OPL
			// SB16 AdLib-compatible FM ports: 0x388 addr (bank0), 0x389 data, 0x38C addr
			// (bank1 / OPL3 high), 0x38D data.  Feed dbopl directly; the kernel does not
			// model these so we don't forward them there.
			if (oplChip && (port == 0x388 || port == 0x38C)) {
				oplSel = oplChip->WriteAddr((port == 0x38C) ? 2 : 0, val);
				return 0;
			}
			if (oplChip && (port == 0x389 || port == 0x38D)) {
				oplChip->WriteReg(oplSel, val);
				return 0;
			}
#endif
			kern.portWrite(port, val);
			return 0;
		}
		return kern.portRead(port);
	};

	debug("STJR86: booted CS=%04X:%04X PSP=%04X ENV=%04X; ISO=%s",
	      cpu.r.cs, (uint16_t)cpu.ip, kern.psp(), kern.env(), isoPath.c_str());

	// Set up 320x200 8bpp indexed framebuffer (matches mode 13h output).
	::Graphics::PixelFormat fmt = ::Graphics::PixelFormat::createFormatCLUT8();
	initGraphics(320, 200, &fmt);

	// STJR draws its own software cursor from the INT 33h position (AX=03).  Show only
	// that one and hide the system cursor, so there is a single pointer.  We then drive
	// the guest position from the desktop pointer (hostMouseScreen) so the in-game
	// cursor sits exactly under where the user's pointer is.  STJR86_HOSTCURSOR=1 keeps
	// the system cursor visible (e.g. for debugging the two-cursor offset).
	if (!getenv("STJR86_HOSTCURSOR")) CursorMan.showMouse(false);

	StjrVga &vga = kern.vga();

	// Frame loop: virtual time runs at FRAME_MS per iteration. We track
	// elapsed virtual ms and use g_system->getMillis() only for quit-event
	// polling cadence.
	double hostMs = 0.0;
	// M7 wall-clock pacing: track real (host) time so we sleep enough per frame
	// to advance FRAME_MS virtual ms in FRAME_MS real ms.
	uint32_t wallStartMs = g_system->getMillis();
	double frameDeadlineMs = (double)wallStartMs;   // double: uint32 += 16.67 truncated to +16 (62.5fps pacing bug)
	uint32_t frameCount = 0, fpsReportMs = wallStartMs;   // effective-fps diagnostics
	uint8_t palBuf[256 * 3];
	uint32_t palHash = 0;
	uint32_t fbHash = 0;

	// M4 mouse motion tracking: ScummVM gives absolute (x,y); we feed deltas to
	// hostMouseMotion.  Initial cursor at (0,0); first delta is the absolute.
	int lastMX = 0, lastMY = 0;

	// M6: SB DMA audio mixer hookup.  A QueuingAudioStream at mixer-native rate
	// (22050 Hz mono, 16-bit signed) is started once; each frame we drain the
	// kernel's SB sample ring and queueBuffer it.  The kernel does the linear
	// interpolation from the SB rate (11111 Hz etc.) to 22050 Hz.
	static const int kMixerRate = 22050;   // SB+SPK generated internally at 22050 (SPK native)
	// Feed the mixer at g_mixerRate: we band-limit-upsample the 22050 Hz SB+SPK stream
	// below so the mixer copyConverts it (no lossy linear resample -> no HF images).
	Audio::QueuingAudioStream *sbStream = Audio::makeQueuingAudioStream(g_mixerRate, false /*stereo*/);
	// Each source gets its own mixer-rate stream + persistent band-limited resampler.
	Audio::QueuingAudioStream *spkStream = Audio::makeQueuingAudioStream(g_mixerRate, false /*stereo*/);
	StjrSincResampler *sbDmaRes = nullptr; int sbDmaResRate = -1;
	StjrSincResampler *spkRes = nullptr;
	Audio::SoundHandle sbHandle, spkHandle;
	Audio::Mixer *mixer = g_system->getMixer();
	if (mixer && sbStream) {
		mixer->playStream(Audio::Mixer::kSFXSoundType, &sbHandle, sbStream, -1,
		                  g_streamVol);
	}
	if (mixer && spkStream) {
		mixer->playStream(Audio::Mixer::kSFXSoundType, &spkHandle, spkStream, -1,
		                  g_streamVol);
	} else if (spkStream) {
		delete spkStream;
	}
	// Anchor for the queue-depth estimate: mixer real-time consumption starts here.
	uint32_t sbT0 = g_system->getMillis();
	// M16: track CT mixer master volume changes and reflect them on the SB stream.
	// DOSBox's CT mixer uses 0..31 (4-bit).  ScummVM per-channel volume is 0..255.
	int sbLastMasterVol = -1;
	// Driver-only A/B toggles to isolate the source of garbled intro audio: drop the PC
	// speaker contribution (STJR86_NOSPK) or the SB digital contribution (STJR86_NOSB)
	// from the mixed SFX stream.  Still pop/drain the rings so the kernel stays in sync.
	int stjrSbDumped = 0;
	int stjrSbHiDumped = 0;
	int stjrMtDumped = 0;
	int stjrMidiDumped = 0;
	const bool noSpk = getenv("STJR86_NOSPK") != nullptr;
	const bool noSb  = getenv("STJR86_NOSB")  != nullptr;
	if (noSpk) debug("STJR86: PC speaker audio muted (STJR86_NOSPK)");
	if (noSb)  debug("STJR86: SB digital audio muted (STJR86_NOSB)");

	uint32_t audioLastReportMs = 0;
	auto audioReport = [&](const char *tag) {
		if (!aDbg) return;
		struct R { const char*nm; uint16_t lo, hi; } rr[] = {
			{"SB_DSP",0x220,0x22F},{"SB_MIX",0x22C,0x22D},{"OPL",0x388,0x38B},
			{"MPU401",0x330,0x331},{"GAME",0x201,0x201},{"SPKR61",0x61,0x61}};
		std::string s = "[audio "; s += tag; s += "] sbMaster=";
		s += std::to_string(kern.sbMasterVolume());
		s += " totSBsamp="; s += std::to_string((unsigned long long)totSbSamples);
		s += " sbAmp=["; s += std::to_string(sbRunMin); s += ","; s += std::to_string(sbRunMax); s += "]";
		s += " sbFrames="; s += std::to_string((unsigned)sbActiveFrames); s += "/"; s += std::to_string((unsigned)sbTotalFrames);
		s += " sbGapMax="; s += std::to_string((unsigned)sbGapMax);
		{ double consumed = (double)(g_system->getMillis() - sbT0) * (double)g_mixerRate / 1000.0;
		  s += " sbQdepth="; s += std::to_string((int)(sbQueuedUp - consumed));
		  s += " sbQdepthMin="; s += std::to_string(sbDepthMin > 1e17 ? 0 : (int)sbDepthMin); }
		s += " totSPKsamp="; s += std::to_string((unsigned long long)totSpkSamples);
		s += " totOPLsamp="; s += std::to_string((unsigned long long)totOplSamples);
#ifdef USE_MT32EMU
		s += " midiBytes="; s += std::to_string((unsigned long long)totMidiBytes);
		s += " totMT32samp="; s += std::to_string((unsigned long long)totMidiSamples);
#endif
		s += " |";
		for (auto &x : rr) { uint64_t w=0,r=0;
			for (auto &k : aWr) if (k.first>=x.lo && k.first<=x.hi) w+=k.second;
			for (auto &k : aRd) if (k.first>=x.lo && k.first<=x.hi) r+=k.second;
			s += " "; s += x.nm; s += "(w="; s += std::to_string((unsigned long long)w);
			s += ",r="; s += std::to_string((unsigned long long)r); s += ")"; }
		s += " sbTrace="; s += sbTrace;
		debug("%s", s.c_str());
	};

	// STJR86_FORCE: ignore quit events (headless test rigs get a spurious
	// EVENT_QUIT during launcher->game handoff and the loop never runs).
	static const bool g_forceLoop = getenv("STJR86_FORCE") != nullptr;
	while ((!Engine::shouldQuit() || g_forceLoop) && !kern.terminated()) {
		if (getenv("STJR86_LOOPTRACE")) { fprintf(stderr, "[loop] iter hostMs=%.1f\n", hostMs); fflush(stderr); }
		double frameStartMs = hostMs;
		vga.beginFrame(frameStartMs);

		kern.pitTick(FRAME_MS);
		if (kern.pitIrqPending()) {
			stjrInjectIrq(cpu, 0x08);   // also resumes a HLT idle loop (DOSBox)
		}

		// M6: drain SB DMA at the frame boundary; this also raises IRQ7 on DMA complete.
		kern.sbAudioDrain((uint64_t)(frameStartMs + FRAME_MS));

		// M16: track CT mixer master volume; applied as a multiplier when samples
		// are mixed below.  (ScummVM Mixer has no public per-handle volume API;
		// we scale in our own mix step so we don't touch the user's SFX setting.)
		int sbMaster = kern.sbMasterVolume();   // 0..31
		(void)sbLastMasterVol;

		// STJR86_RAMDUMP=<path>: dump the 1 MB guest RAM once, at the first failed seek
		// (or after STJR86_RAMFRAMES frames when no failure occurs), for offline diffing
		// against the DOSBox reference snapshots in /workspace/tmp.
		if (!g_ramDumped) {
			const char *rd = getenv("STJR86_RAMDUMP");
			const uint32_t wantFrames = rd ? (uint32_t)(getenv("STJR86_RAMFRAMES") ? atoi(getenv("STJR86_RAMFRAMES")) : 0) : 0;
			if (rd && (kern.seekFailDiagCount() > 0 || (wantFrames && g_stallFrames >= wantFrames))) {
				g_ramDumped = true;
				FILE *f = fopen(rd, "wb");
				if (f) {
					for (uint32_t a = 0; a < 0x100000; a += 4096) {
						uint8_t page[4096];
						for (uint32_t i = 0; i < 4096; i++) page[i] = cpu.readMem8(a + i);
						fwrite(page, 1, 4096, f);
					}
					fclose(f);
					debug("STJR86: RAM dump written to %s (frame %u, seekfails=%u)", rd, (unsigned)g_stallFrames,
					      kern.seekFailDiagCount());
				} else {
					debug("STJR86: cannot open RAM dump file %s", rd);
				}
			}
		}

		if (!runOneFrame(cpu, kern, frameStartMs)) {
			// Distinguish a resumable HLT idle (IF set) from a real stop.  DOSBox keeps
			// the machine running through HLT, waking it on the next IRQ; only exit when
			// it is an unsupported opcode or a true halt (IF clear / keyboard-wait that no
			// IRQ can clear).  Wake the idle with a timer tick so we make forward progress.
			if (cpu.halted && (cpu.flags & Stjr86Cpu::fIF)) {
				stjrInjectIrq(cpu, 0x08);
			} else {
				const uint32_t laddr = cpu.segOff(cpu.r.cs, (uint16_t)cpu.ip);
				debug("STJR86: CPU halted or unsupported at frame hostMs=%.1f lastUnknown=[%s]",
				      hostMs, kern.lastUnknown());
				debug("STJR86 halt-diag: CS=%04X IP=%04X op=%02X%02X%02X flags=%04X IF=%d halted=%d "
				      "unimp=%llu AX=%04X BX=%04X CX=%04X DX=%04X SI=%04X DI=%04X BP=%04X SP=%04X DS=%04X SS=%04X",
				      cpu.r.cs, (uint16_t)cpu.ip,
				      cpu.readMem8(laddr + 0), cpu.readMem8(laddr + 1), cpu.readMem8(laddr + 2),
				      cpu.flags, (int)((cpu.flags & Stjr86Cpu::fIF) != 0), (int)cpu.halted,
				      (unsigned long long)cpu.unsupportedCount,
				      cpu.r.ax, cpu.r.bx, cpu.r.cx, cpu.r.dx, cpu.r.si, cpu.r.di, cpu.r.bp, cpu.r.sp,
				      cpu.r.ds, cpu.r.ss);
				break;
			}
		}

		hostMs = frameStartMs + FRAME_MS;
		vga.setHostMs(hostMs);

		// Palette: hash first to skip redundant setPalette calls.
		uint32_t ph = 2166136261u;
		for (int i = 0; i < 256 * 3; i++) {
			ph = (ph ^ vga.rgb[i / 3][i % 3]) * 16777619u;
			palBuf[i] = (uint8_t)(vga.rgb[i / 3][i % 3] << 2);   // 6-bit DAC -> 8-bit
		}
		if (ph != palHash) {
			g_system->getPaletteManager()->setPalette(palBuf, 0, 256);
			palHash = ph;
		}
		if (g_stallDbg) g_stallPalHash = ph;

		// Framebuffer: linear 320x200 at 0xA0000 (mode 13h).
		const uint8_t *fb = &cpu._mem[0xA0000];
		uint32_t fh = 2166136261u;
		for (int i = 0; i < 320 * 200; i++) fh = (fh ^ fb[i]) * 16777619u;
		if (g_stallDbg) {
			// "is the guest actually drawing?" - a black screen shows up as ~0 here even
			// though the host window may be showing a stale/blank surface.
			uint64_t n = 0;
			for (int i = 0; i < 320 * 200; i++) n += (fb[i] != 0);
			g_fbNonzero = n;
		}
		if (fh != fbHash) {
			g_system->copyRectToScreen(fb, 320, 0, 0, 320, 200);
			fbHash = fh;
		}

		// M6/M6b: drain SB DMA samples + PC speaker samples, sum them, queue.
		// SB samples come at SB rate and are linearly upsampled to kMixerRate (22050 Hz).
		// PC speaker samples are already at 22050 Hz (kernel kSpkMixerRate).
		kern.spkAudioDrain((uint64_t)(frameStartMs + FRAME_MS));
		if (sbStream) {
			int16_t sbIn[1024];
			int16_t spkIn[1024];
			int sbGot = kern.sbAudioPop(sbIn, 1024);
			int spkGot = kern.spkAudioPop(spkIn, 1024);
			totSbSamples += sbGot; totSpkSamples += spkGot;
			for (int i = 0; i < sbGot; i++) { if (sbIn[i] < sbRunMin) sbRunMin = sbIn[i]; if (sbIn[i] > sbRunMax) sbRunMax = sbIn[i]; }
			// One-shot raw-sample dump (driver-only diagnostic) to tell PCM from noise and
			// to confirm which stream is producing the garble.  Prints the DSP DMA mode +
			// freq, whether the PC speaker is truly active, and the first samples of each.
			// Dump the SB stream the first times it actually has samples (and a few more),
			// so we see the DSP mode/freq and whether the samples are sane PCM or noise.
			if (aDbg && sbGot > 0 && (stjrSbDumped < 4 || stjrSbHiDumped < 3)) {
				int nz = 0; int mn = 32767, mx = -32768;
				for (int i = 0; i < sbGot; i++) { if (sbIn[i]) nz++; if (sbIn[i] < mn) mn = sbIn[i]; if (sbIn[i] > mx) mx = sbIn[i]; }
				bool hi = (mn < -8000 && mx > 8000);
				bool doDump = (stjrSbDumped < 4) || hi;
				if (doDump) {
					int dumpN = stjrSbDumped < 4 ? 24 : 64;
					std::string sd = stjrSbDumped < 4 ? ("STJR86 SBdump#" + std::to_string(++stjrSbDumped))
					                                   : ("STJR86 SBhiDump#" + std::to_string(++stjrSbHiDumped));
					sd += " mode="; sd += std::to_string(kern.sbMode());
					sd += " freq="; sd += std::to_string(kern.sbAudioRate());
					sd += " dmaLeft="; sd += std::to_string(kern.sbDmaLeft());
					sd += " dmaChan="; sd += std::to_string(kern.sbDmaChan());
					sd += " dmaLin=0x"; { char hb[16]; uint32_t L = kern.sbDmaLin(); for (int i = 7; i >= 0; i--) { hb[i] = "0123456789ABCDEF"[L & 0xF]; L >>= 4; } hb[8] = 0; sd += hb; }
					sd += " page=0x"; { char hb[4]; uint16_t P = kern.sbDmaPage(); for (int i = 1; i >= 0; i--) { hb[i] = "0123456789ABCDEF"[P & 0xF]; P >>= 4; } hb[2] = 0; sd += hb; }
					sd += " addr=0x"; { char hb[8]; uint16_t A = kern.sbDmaAddr(); for (int i = 3; i >= 0; i--) { hb[i] = "0123456789ABCDEF"[A & 0xF]; A >>= 4; } hb[4] = 0; sd += hb; }
					sd += " got="; sd += std::to_string(sbGot);
					sd += " nz="; sd += std::to_string(nz);
					sd += " min="; sd += std::to_string(mn);
					sd += " max="; sd += std::to_string(mx);
					sd += " SB["; for (int i = 0; i < sbGot && i < dumpN; i++) { sd += std::to_string(sbIn[i]); sd += ','; }
					sd += "]";
					debug("%s", sd.c_str());
				}
			}
			// Per-frame SB delivery trace (driver-only): reveal whether SB arrives as
			// continuous audio or as bursts separated by silent gaps (mixer underrun).
			if (aDbg) {
				sbTotalFrames++;
				if (sbGot > 0) {
					sbActiveFrames++;
					if (sbGapRun > sbGapMax) sbGapMax = sbGapRun;
					sbGapRun = 0;
				} else {
					sbGapRun++;
				}
				if ((int)sbTrace.size() < 240)
					sbTrace += (sbGot == 0) ? '.' : (sbGot < 100 ? '-' : (sbGot < 300 ? '+' : '#'));
			}
			int sbRate = kern.sbAudioRate();
			if (sbRate <= 0) sbRate = 11111;
			if (noSb) sbGot = 0;
			if (noSpk) spkGot = 0;
			// SB digital: band-limit-resample DIRECTLY from the native DSP rate to the mixer
			// rate (persistent kernel, recreated when the DSP rate changes). The previous
			// two-stage path linearly interpolated the DSP rate up to 22050 first, which folded
			// spectral images into the audible band -> harsh static on SB music (interplay-logo
			// intro). One band-limited step to g_mixerRate lets the mixer copy it cleanly.
			if (g_sbRateLog && sbGot > 0) { fprintf(g_sbRateLog, "t=%6d mode=%d rate=%5d n=%d\n", (int)frameStartMs, kern.sbMode(), sbRate, sbGot); fflush(g_sbRateLog); }
			if (sbGot > 0 && sbStream) {
				if (!sbDmaRes || sbDmaResRate != sbRate) {
					delete sbDmaRes;
					sbDmaRes = new StjrSincResampler((double)sbRate, (double)g_mixerRate);
					sbDmaResRate = sbRate;
				}
				int16_t sbin2[1024];
				for (int i = 0; i < sbGot; i++)
					sbin2[i] = (int16_t)(((int32_t)sbIn[i] * sbMaster) / 62);
				sbDmaRes->push(sbin2, sbGot);
				int maxUp = (int)((int64_t)sbGot * g_mixerRate / sbRate) + 4 * StjrSincResampler::HW + 32;
				// Pool of rotating buffers, DisposeAfterUse::NO: queued buffers are
				// never freed/reused while the mixer may still be reading them.
				// (Test for heap-lifetime corruption of queued SB buffers.)
				static int16_t *sbPool[16]; static int sbPoolNext = 0;
				if (!sbPool[0]) { for (int i = 0; i < 16; i++) sbPool[i] = new int16_t[8192]; }
				int16_t *upbuf = sbPool[sbPoolNext]; sbPoolNext = (sbPoolNext + 1) & 15;
				int gotUp = sbDmaRes->pull(upbuf, maxUp < 8192 ? maxUp : 8192);
				if (gotUp > 0) {
					if (sbWavOn) sbWav.insert(sbWav.end(), upbuf, upbuf + gotUp);
					{ static FILE *qf = nullptr; static bool qchecked = false;
						if (!qchecked) { qchecked = true; const char *p = getenv("STJR86_QTRACE"); if (p && *p) qf = fopen(p, "w"); }
						if (qf) { uint32_t c = (uint32_t)gotUp; for (int i = 0; i < gotUp; i++) c = c * 31u + (uint16_t)upbuf[i];
							fprintf(qf, "QUEUE n=%d first=%d last=%d cksum=%u\n", gotUp, (int)upbuf[0], (int)upbuf[gotUp - 1], c); fflush(qf); } }
					sbStream->queueBuffer((byte *)upbuf, gotUp * sizeof(int16_t), DisposeAfterUse::NO, Audio::FLAG_16BITS | Audio::FLAG_LITTLE_ENDIAN);
					sbQueuedUp += (double)gotUp;
					{
						double consumed = (double)(g_system->getMillis() - sbT0) * (double)g_mixerRate / 1000.0;
						double depth = sbQueuedUp - consumed;
						if (depth < sbDepthMin) sbDepthMin = depth;
					}
				} else {
					// pool slot reused next round; nothing to free
				}
			}
			// PC speaker (native 22050 Hz): own band-limited stream to the mixer rate.
			if (spkGot > 0 && spkStream) {
				if (!spkRes) spkRes = new StjrSincResampler((double)kMixerRate, (double)g_mixerRate);
				int16_t spin2[1024];
				for (int i = 0; i < spkGot; i++)
					spin2[i] = (int16_t)(((int32_t)spkIn[i] * sbMaster) / 62);
				if (spkWavOn) spkWav.insert(spkWav.end(), spin2, spin2 + spkGot);
				spkRes->push(spin2, spkGot);
				int maxUp = (int)((int64_t)spkGot * g_mixerRate / kMixerRate) + 4 * StjrSincResampler::HW + 32;
				int16_t *upbuf = new int16_t[maxUp];   // delete[]-safe: see SB note above
				int gotUp = spkRes->pull(upbuf, maxUp);
				if (gotUp > 0) {
					spkStream->queueBuffer((byte *)upbuf, gotUp * sizeof(int16_t), DisposeAfterUse::YES, Audio::FLAG_16BITS | Audio::FLAG_LITTLE_ENDIAN);
				} else {
					delete[] upbuf;
				}
			}

		}

		// STJR86_FAKE: synthetic audio injection through the exact live queue
		// pattern (malloc'd small int16 buffers + DisposeAfterUse::YES).  Used
		// with STJR86_CHAN_DUMP to test whether the stream/mixer chain preserves
		// sample values.  A clean 440 Hz sine must come out of chan_ch1.raw clean.
		if (g_fakeMusic && sbStream) {
			static int16_t kSine[64];
			static bool kSineInit = false;
			if (!kSineInit) {
				for (int i = 0; i < 64; i++)
					kSine[i] = (int16_t)(getenv("STJR86_FAKE_DC") ? 10000 : 30000.0 * sin(2.0 * 3.14159265358979 * i / 64.0));
				kSineInit = true;
			}
			static int fakePhase = 0;
			static int fakeCount = 0;
			const int N = getenv("STJR86_FAKE_VAR") ? 100 + ((fakeCount * 37) % 900) : 735;
			int16_t *fbuf = new int16_t[N];   // delete[]-safe: see SB note
			for (int i = 0; i < N; i++) fbuf[i] = kSine[fakePhase = (fakePhase + 1) & 63];
			sbStream->queueBuffer((byte *)fbuf, N * sizeof(int16_t), DisposeAfterUse::YES, Audio::FLAG_16BITS | Audio::FLAG_LITTLE_ENDIAN);
			if ((++fakeCount % 60) == 0) debug("STJR86 FAKE: queued %d bufs", fakeCount);
			// Drive the mixer manually: dummy SDL audio never fires callbacks.
			// One frame's worth of stereo 16-bit output per engine frame.
			// STJR86_NOPUMP=1 disables (test dummy-driver-only path).
			if (mixer && !getenv("STJR86_NOPUMP")) {
				static byte pumpBuf[8192];
				const int pumpLen = (int)(g_mixerRate / 60) * 4;
				//mixer->mixFramesForTest(pumpBuf, pumpLen);
			}
		}

#ifndef DISABLE_DOSBOX_OPL
		// Generate one frame of SB16 FM (OPL3) music and queue it to the music
		// stream.  dbopl output is already in 16-bit range; clip defensively.
		if (oplStream && oplChip) {
			oplSampleCarry += (double)kOplRate * FRAME_MS / 1000.0;
			int need = (int)oplSampleCarry;
			oplSampleCarry -= need;
			if (need > 512) need = 512;
			if (need > 0) {
				static int32_t obuf32[1024];   // up to 512 stereo frames (1024 int32)
				if (oplChip->opl3Active)
					oplChip->GenerateBlock3(need, obuf32);
				else
					oplChip->GenerateBlock2(need, obuf32);
				byte *out2 = new byte[need * 2 * sizeof(int16_t)];   // delete[]-safe: see SB note
				int16_t *o16 = (int16_t *)out2;
				if (oplChip->opl3Active) {
					for (int i = 0; i < need * 2; i++) {
						int32_t v = obuf32[i];
						if (v >  32767) v =  32767;
						if (v < -32768) v = -32768;
						o16[i] = (int16_t)v;
					}
				} else {
					for (int i = 0; i < need; i++) {
						int32_t v = obuf32[i];
						if (v >  32767) v =  32767;
						if (v < -32768) v = -32768;
						o16[i * 2] = o16[i * 2 + 1] = (int16_t)v;
					}
				}
				totOplSamples += need;
				if (oplResL && oplResR) {
					std::vector<int16_t> lIn(need), rIn(need);
					for (int i = 0; i < need; i++) { lIn[i] = o16[2*i]; rIn[i] = o16[2*i + 1]; }
					oplResL->push(lIn.data(), need); oplResR->push(rIn.data(), need);
					int cap = (int)((double)need * g_mixerRate / (double)kOplRate) + 64;
					std::vector<int16_t> lOut(cap), rOut(cap);
					int gl = oplResL->pull(lOut.data(), cap); int gr = oplResR->pull(rOut.data(), cap);
					int gn = (gl < gr) ? gl : gr;
					if (gn > 0) {
						int16_t *sbuf = new int16_t[gn * 2];
						for (int i = 0; i < gn; i++) { sbuf[2*i] = lOut[i]; sbuf[2*i + 1] = rOut[i]; }
						if (oplWavOn) { oplWavRate = g_mixerRate; oplWav.insert(oplWav.end(), sbuf, sbuf + gn * 2); }
						oplStream->queueBuffer((byte *)sbuf, gn * 2 * sizeof(int16_t),
						                     DisposeAfterUse::YES, Audio::FLAG_16BITS | Audio::FLAG_STEREO | Audio::FLAG_LITTLE_ENDIAN);
					}
					delete[] out2;   // resampled path queues sbuf; free the native render buffer ourselves
				} else {
					oplStream->queueBuffer(out2, need * 2 * sizeof(int16_t),
					                     DisposeAfterUse::YES, Audio::FLAG_16BITS | Audio::FLAG_STEREO | Audio::FLAG_LITTLE_ENDIAN);
					if (oplWavOn) oplWav.insert(oplWav.end(), o16, o16 + need * 2);
				}
			}
		}
#endif

#ifdef USE_MT32EMU
		// Feed buffered MIDI bytes to MT32Emu and render one frame of stereo music.
		if (mpu.opened && mt32Stream) {
			if (!mpu.midiBuf.empty()) {
				if (aDbg && stjrMidiDumped < 2) {
					stjrMidiDumped++;
					std::string hx = "STJR86 midiDump#"; hx += std::to_string(stjrMidiDumped);
					hx += " len="; hx += std::to_string((int)mpu.midiBuf.size()); hx += " [";
					for (size_t i = 0; i < mpu.midiBuf.size() && i < 48; i++) {
						uint8_t v = mpu.midiBuf[i];
						const char *hexd = "0123456789ABCDEF";
						hx += hexd[(v >> 4) & 0xF]; hx += hexd[v & 0xF]; hx += ' ';
					}
					hx += "]";
					debug("%s", hx.c_str());
				}
				if (midiDumpOn) midiAll.insert(midiAll.end(), mpu.midiBuf.begin(), mpu.midiBuf.end());
				mpu.svc.parseStream(mpu.midiBuf.data(), (uint32_t)mpu.midiBuf.size());
				totMidiBytes += mpu.midiBuf.size();
				mpu.midiBuf.clear();
			}
			mt32Carry += (double)mt32Rate * FRAME_MS / 1000.0;
			int need = (int)mt32Carry;
			mt32Carry -= need;
			if (need > 1024) need = 1024;
			if (need > 0) {
				byte *mbuf = new byte[need * 2 * sizeof(int16_t)];   // delete[]-safe: see SB note
				mpu.svc.renderBit16s((int16_t *)mbuf, (uint32_t)need);
				if (aDbg && stjrMtDumped < 8) {
					int16_t *m16 = (int16_t *)mbuf;
					int mn = 32767, mx = -32768, nz = 0;
					for (int i = 0; i < need * 2; i++) { if (m16[i]) nz++; if (m16[i] < mn) mn = m16[i]; if (m16[i] > mx) mx = m16[i]; }
					if (nz > 0) {   // capture the first few frames that actually contain music
						stjrMtDumped++;
						std::string sd = "STJR86 MTdump#"; sd += std::to_string(stjrMtDumped);
						sd += " rate="; sd += std::to_string(mt32Rate);
						sd += " need="; sd += std::to_string(need);
						sd += " nz="; sd += std::to_string(nz);
						sd += " min="; sd += std::to_string(mn);
						sd += " max="; sd += std::to_string(mx);
						sd += " ["; for (int i = 0; i < need * 2 && i < 20; i++) { sd += std::to_string(m16[i]); sd += ','; }
						sd += "]";
						debug("%s", sd.c_str());
					}
				}
				totMidiSamples += need;
#ifdef USE_MT32EMU
				// Band-limit the music from the synth's native rate to the mixer rate
				// (see init): de-interleave stereo, Lanczos3-resample L and R, re-interleave,
				// and queue at g_mixerRate so the mixer copies it (no linear images).
				std::vector<int16_t> lIn(need), rIn(need);
				int16_t *m16 = (int16_t *)mbuf;
				for (int i = 0; i < need; i++) { lIn[i] = m16[2 * i]; rIn[i] = m16[2 * i + 1]; }
				if (mtResL && mtResR) {
					mtResL->push(lIn.data(), need);
					mtResR->push(rIn.data(), need);
					int cap = (int)((double)need * g_mixerRate / (mt32Rate > 0 ? mt32Rate : g_mixerRate)) + 64;
					std::vector<int16_t> lOut(cap), rOut(cap);
					int gl = mtResL->pull(lOut.data(), cap);
					int gr = mtResR->pull(rOut.data(), cap);
					int gn = (gl < gr) ? gl : gr;
					int16_t *sbuf = new int16_t[gn > 0 ? gn * 2 : 1];
					for (int i = 0; i < gn; i++) { sbuf[2 * i] = lOut[i]; sbuf[2 * i + 1] = rOut[i]; }
					if (gn > 0) {
						if (mt32WavOn) { mt32WavRate = g_mixerRate;
							mt32Wav.insert(mt32Wav.end(), sbuf, sbuf + gn * 2); }
						mt32Stream->queueBuffer((byte *)sbuf, gn * 2 * sizeof(int16_t),
						                          DisposeAfterUse::YES, Audio::FLAG_16BITS | Audio::FLAG_STEREO | Audio::FLAG_LITTLE_ENDIAN);
					} else {
						delete[] sbuf;
					}
				}
				delete[] mbuf;
#endif
			}
		}
#endif

		g_system->updateScreen();

		// Periodic effective-fps report: if this is well below 60 the guest is
		// interpreter-bound (raising STJR86_INSTR will NOT help and may worsen it);
		// if it is ~60 but the game still feels slow, the budget is too low (raise it).
		frameCount++;
		g_stallFrames++;
		{
			uint32_t fn = g_system->getMillis();
			if (fn - fpsReportMs >= 3000) {
				uint32_t el = fn - fpsReportMs;
				debug("STJR86 perf: %u frames in %ums => %.1f fps (budget=%d)",
				      frameCount, el, frameCount * 1000.0 / (el ? el : 1), g_instrPerFrame);
				frameCount = 0; fpsReportMs = fn;
			}
		}

		if (aDbg && g_system->getMillis() - audioLastReportMs > 3000) {
			audioLastReportMs = g_system->getMillis();
			audioReport("periodic");
		}

		// Stall diagnostic: what is the guest actually doing/waiting on right now?
		if (g_stallDbg) {
			static uint32_t stallReportMs = 0;
			uint32_t nowR = g_system->getMillis();
			if (!stallReportMs) stallReportMs = nowR;
			if (nowR - stallReportMs >= 3000) {
				stallReportMs = nowR;
				stallReport(cpu, kern, "periodic");
			}
		}

		// M4: forward host input to the kernel.  Keyboard events go to the
		// 8042 model + IRQ1 (vec 9); mouse motion/buttons go straight to the
		// INT 33h state (no IRQ12 -- STJR polls AX=03).
		Common::Event ev;
		while (g_system->getEventManager()->pollEvent(ev)) {
			if (getenv("STJR86_INPUTTRACE"))
				fprintf(stderr, "[input] type=%d mouse=(%d,%d) kbd=%d\n", (int)ev.type,
				        ev.mouse.x, ev.mouse.y, (int)ev.kbd.keycode);
			switch (ev.type) {
			case Common::EVENT_KEYDOWN:
				hostKey(cpu, kern, ev.kbd.keycode, true);
				break;
			case Common::EVENT_KEYUP:
				hostKey(cpu, kern, ev.kbd.keycode, false);
				break;
			case Common::EVENT_MOUSEMOVE:
				// Drive the guest cursor to the desktop pointer (proportional mapping into
				// the guest's INT 33h range) so the two coincide.  STJR86_RELMOUSE=1 falls
				// back to the old relative-delta feeding.
				if (getenv("STJR86_RELMOUSE")) {
					kern.hostMouseMotion((float)(ev.mouse.x - lastMX),
					                     (float)(ev.mouse.y - lastMY));
				} else {
					kern.hostMouseScreen((float)ev.mouse.x, (float)ev.mouse.y, 320, 200);
				}
				lastMX = ev.mouse.x;
				lastMY = ev.mouse.y;
				break;
			case Common::EVENT_LBUTTONDOWN: kern.hostMouseButton(0, true);  break;
			case Common::EVENT_LBUTTONUP:   kern.hostMouseButton(0, false); break;
			case Common::EVENT_RBUTTONDOWN: kern.hostMouseButton(1, true);  break;
			case Common::EVENT_RBUTTONUP:   kern.hostMouseButton(1, false); break;
			case Common::EVENT_MBUTTONDOWN: kern.hostMouseButton(2, true);  break;
			case Common::EVENT_MBUTTONUP:   kern.hostMouseButton(2, false); break;
			default:
				break;
			}
		}

		// M7: wall-clock pacing.  Sleep until the deadline for this frame, then
		// bump the deadline by FRAME_MS.  If we fall behind by more than 100ms
		// (e.g. debugger pause / host stall), re-sync the deadline to avoid
		// bursty catch-up frames.
		frameDeadlineMs += FRAME_MS;
		uint32_t nowMs = g_system->getMillis();
		if (frameDeadlineMs > (double)nowMs) {
			// Sleep to 2 ms before the deadline, then spin-wait the remainder.
			// Pure-sleep pacing ran virtual time ~4% fast (62.5 fps observed):
			// the old uint32 deadline truncated 16.67 ms to 16 ms and
			// delayMillis() truncates too. That made us produce audio ~4% faster
			// than the mixer consumes, growing queue latency without bound.
			// Spin-to-deadline pins virtual time to the real wall clock.
			double d = frameDeadlineMs - (double)nowMs;
			if (d > 2.0) g_system->delayMillis((uint32_t)(d - 2.0));
			while ((double)g_system->getMillis() < frameDeadlineMs) { }
		} else if ((int)((double)nowMs - frameDeadlineMs) > 100) {
			frameDeadlineMs = (double)nowMs;
		}
	}

	if (aDbg) {
		audioReport("final");
		debug("[audio final] port writes (by port number):");
		int _pc = 0;
		for (auto &k : aWr) { if (++_pc > 48) break;
			debug("  wr 0x%03X : %llu", k.first, (unsigned long long)k.second); }
	}

	if (oplChip) {
		delete oplChip;
		oplChip = nullptr;
	}
#ifdef USE_MT32EMU
	if (mpu.opened) {
		mpu.svc.closeSynth();
		mpu.svc.freeContext();
		mpu.opened = false;
	}
	delete mtResL; mtResL = nullptr;
	delete mtResR; mtResR = nullptr;
	delete oplResL; oplResL = nullptr;
	delete oplResR; oplResR = nullptr;
if (g_sbRateLog) { fclose(g_sbRateLog); g_sbRateLog = nullptr; }
	delete sbDmaRes; sbDmaRes = nullptr;
	delete spkRes; spkRes = nullptr;
#endif

	if (sbWavOn && !sbWav.empty()) {
		const char *wp = getenv("STJR86_SB_WAV");
		FILE *wf = fopen(wp, "wb");
		if (wf) {
			uint32_t dataBytes = (uint32_t)(sbWav.size() * 2);
			uint32_t riffSz    = 36 + dataBytes;
			uint32_t byteRate  = (uint32_t)sbWavRate * 2;   // mono 16-bit
			auto w32 = [&](uint32_t v){ fwrite(&v, 1, 4, wf); };
			auto w16 = [&](uint16_t v){ fwrite(&v, 1, 2, wf); };
			fwrite("RIFF", 1, 4, wf); w32(riffSz); fwrite("WAVE", 1, 4, wf);
			fwrite("fmt ", 1, 4, wf); w32(16); w16(1); w16(1); w32((uint32_t)sbWavRate);
			w32(byteRate); w16(2); w16(16);
			fwrite("data", 1, 4, wf); w32(dataBytes);
			fwrite(sbWav.data(), 1, dataBytes, wf);
			fclose(wf);
			debug("STJR86: wrote SB WAV '%s' (%u samples @ %d Hz mono)", wp, (unsigned)sbWav.size(), sbWavRate);
		} else {
			debug("STJR86: could not open SB WAV '%s' for writing", wp);
		}
	}
	if (spkWavOn && !spkWav.empty()) {
		const char *wp = getenv("STJR86_SPK_WAV");
		FILE *wf = fopen(wp, "wb");
		if (wf) {
			uint32_t dataBytes = (uint32_t)(spkWav.size() * 2);
			uint32_t riffSz    = 36 + dataBytes;
			uint32_t byteRate  = (uint32_t)spkWavRate * 2;
			auto w32 = [&](uint32_t v){ fwrite(&v, 1, 4, wf); };
			auto w16 = [&](uint16_t v){ fwrite(&v, 1, 2, wf); };
			fwrite("RIFF", 1, 4, wf); w32(riffSz); fwrite("WAVE", 1, 4, wf);
			fwrite("fmt ", 1, 4, wf); w32(16); w16(1); w16(1); w32((uint32_t)spkWavRate);
			w32(byteRate); w16(2); w16(16);
			fwrite("data", 1, 4, wf); w32(dataBytes);
			fwrite(spkWav.data(), 1, dataBytes, wf);
			fclose(wf);
			debug("STJR86: wrote SPK WAV '%s' (%u samples @ %d Hz mono)", wp, (unsigned)spkWav.size(), spkWavRate);
		}
	}


	if (oplWavOn && !oplWav.empty()) {
		const char *wp = getenv("STJR86_OPL_WAV");
		FILE *wf = fopen(wp, "wb");
		if (wf) {
			uint32_t dataBytes = (uint32_t)(oplWav.size() * 2);
			uint32_t riffSz    = 36 + dataBytes;
			uint32_t byteRate  = (uint32_t)oplWavRate * 4;   // stereo 16-bit
			auto w32 = [&](uint32_t v){ fwrite(&v, 1, 4, wf); };
			auto w16 = [&](uint16_t v){ fwrite(&v, 1, 2, wf); };
			fwrite("RIFF", 1, 4, wf); w32(riffSz); fwrite("WAVE", 1, 4, wf);
			fwrite("fmt ", 1, 4, wf); w32(16); w16(1); w16(2); w32((uint32_t)oplWavRate);
			w32(byteRate); w16(4); w16(16);
			fwrite("data", 1, 4, wf); w32(dataBytes);
			fwrite(oplWav.data(), 1, dataBytes, wf);
			fclose(wf);
			debug("STJR86: wrote OPL WAV '%s' (%u samples @ %d Hz stereo)", wp, (unsigned)oplWav.size(), oplWavRate);
		}
	}
	if (mt32WavOn && !mt32Wav.empty()) {
		const char *wp = getenv("STJR86_MT32_WAV");
		FILE *wf = fopen(wp, "wb");
		if (wf) {
			uint32_t dataBytes = (uint32_t)(mt32Wav.size() * 2);
			uint32_t riffSz    = 36 + dataBytes;
			uint32_t byteRate  = (uint32_t)mt32WavRate * 4;   // stereo 16-bit
			auto w32 = [&](uint32_t v){ fwrite(&v, 1, 4, wf); };
			auto w16 = [&](uint16_t v){ fwrite(&v, 1, 2, wf); };
			fwrite("RIFF", 1, 4, wf); w32(riffSz); fwrite("WAVE", 1, 4, wf);
			fwrite("fmt ", 1, 4, wf); w32(16); w16(1); w16(2); w32((uint32_t)mt32WavRate);
			w32(byteRate); w16(4); w16(16);
			fwrite("data", 1, 4, wf); w32(dataBytes);
			fwrite(mt32Wav.data(), 1, dataBytes, wf);
			fclose(wf);
			debug("STJR86: wrote MT32 WAV '%s' (%u samples @ %d Hz stereo)", wp, (unsigned)mt32Wav.size(), mt32WavRate);
		} else {
			debug("STJR86: could not open MT32 WAV '%s' for writing", wp);
		}
	}

	if (midiDumpOn && !midiAll.empty()) {
		const char *mp = getenv("STJR86_MIDI_FILE");
		FILE *mf = fopen(mp, "wb");
		if (mf) { fwrite(midiAll.data(), 1, midiAll.size(), mf); fclose(mf);
			debug("STJR86: wrote raw MIDI stream '%s' (%u bytes)", mp, (unsigned)midiAll.size()); }
	}

	if (g_stallDbg) { g_stallLastVec.clear(); stallReport(cpu, kern, "final-cumulative"); }

	debug("STJR86: exiting frame loop (terminated=%d quit=%d int21=%llu)",
	      (int)kern.terminated(), (int)Engine::shouldQuit(),
	      (unsigned long long)kern.callCount(0x21));

	return Common::kNoError;
}

} // namespace Startrek
