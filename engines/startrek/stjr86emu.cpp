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


#include "engines/startrek/stjr86.h"
#include "engines/startrek/stjr86jit.h"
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

// MIDI music via the game's MPU-401 output at ports 0x330/0x331.  STJR selects
// its music driver from trek2.cfg; on builds that select MT-32/MIDI
// (music=A001 / MT32MPU) the game drives the MPU-401.  Here we model the
// MPU-401 with DOSBox semantics (every command queues ACK 0xfe; status = 0x3f
// when a reply is queued else 0xbf; UART-mode writes to 0x330 are raw MIDI, as
// is intelligent-mode "send data" 0xd0-0xd7) and feed the resulting MIDI byte
// stream through ScummVM's standard MidiDriver interface
// (MidiDriver::detectDevice / createMidi / send), so the user's music_driver
// selection, ROM lookup and synth rendering are handled by core audio code.
#include "audio/mididrv.h"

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
// Per-frame instruction CAP. The frame loop runs the guest in slices until it
// parks on the next tick, so this is a ceiling, not a budget: a real 486 does far
// more than 50000 instructions per 16.6ms, and a fixed 50000 starved the guest
// when sound was on (the music driver needed more per tick).
static const int kInstrPerFrame = 300000;
// VGA host-clock scale: instructions executed per FRAME_MS of retrace time.
// Kept independent of the cap so the 0x3DA retrace bit still toggles at the
// right virtual rate when the guest runs far less (or more) than the cap.
static const int kVgaInstrPerFrame = 150000;

static uint64_t instrExec = 0;  // cumulative instructions run (fps report)

// ScummVM's mixer output sample rate (fetched at init). Audio streams are fed at
// THIS rate so ScummVM's channel resampler (low-quality linear) never has to
// resample them. Resampling the MT-32 stream (native ~32000 Hz) down to the mixer
// rate introduced broadband aliasing that sounded like garble/distortion; feeding
// at the mixer rate lets mt32emu (which has a high-quality SampleRateConverter)
// do the conversion and eliminates the artifact.
static int mixerRate = 22050;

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
// headroom factor keeps the sum in range.
static const int kStreamVol = 150;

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

// DOSBox's INT8_Handler work that the F000 stub does on top of the trap is
// Stjr86Kernel::romTimerTick() (shared with the interrupt dispatch).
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

// ROM callback intercept: when the program FAR-CALLs a BIOS handler address
// in CS=0xF000 (e.g. vec 8's IVT target at F000:FEA5), the stub bytes would
// execute as zeros. Dispatch the C++ handler and IRET back to the caller.
// Returns true if a stub was handled (the caller should re-examine CS:IP).
static bool handleRomStub(Stjr86Cpu &cpu, Stjr86Kernel &kern) {
	if (cpu.r.cs != 0xF000) return false;
	uint16_t ip = (uint16_t)cpu.ip;
	uint8_t vec = lookupRomStubVec(ip, cpu);
	if (vec == 0xFF) return false;
	if (vec == 0x08) kern.romTimerTick();
	else if (vec == 0x09) romKbdIrq1(cpu, kern);
	// DOSBox's CB_IRQ*/default-handler raw callbacks at F000:xxxx always end in
	// IRET (CORE_IRQRET), popping IP, CS and FLAGS (6 bytes) - even when the
	// caller reached them via a far CALL that pushed only 4.  Popping just 4
	// desyncs the stack by 2 bytes; when the caller's next instruction is itself
	// a RETF this corrupts control flow (observed: TREKJR quits via a spurious
	// INT 20h right after the Interplay logo).  Match DOSBox: pop 6.
	uint32_t ssp = cpu.segOff(cpu.r.ss, cpu.r.sp);
	uint16_t rip = cpu.readMem16(ssp + 0);
	uint16_t rcs = cpu.readMem16(ssp + 2);
	uint16_t rfl = cpu.readMem16(ssp + 4);
	cpu.r.sp += 6;
	cpu.r.cs = rcs;
	cpu.ip = rip;
	cpu.flags = rfl;
	return true;
}

// Run up to maxInstr instructions, advancing the VGA host clock proportionally
// to the frame's running instruction total (same kInstrPerFrame scale;
// the retrace status wraps, so overshoot past FRAME_MS is harmless).  Tracks the
// span of linear IPs executed so the frame loop can tell a busy-wait loop (a
// handful of bytes, e.g. polling the BIOS tick counter at 0x46C) from real work.
// Returns the number of instructions executed; *stopped is set if the CPU halted
// (HLT) or hit an unsupported opcode before maxInstr was reached.
// With the JIT enabled, blocks run through the code cache; -1 (declined) falls
// back to the interpreter loop below for the remainder of the slice.
static int runSlice(Stjr86Cpu &cpu, Stjr86Kernel &kern, double frameStartMs,
                    uint64_t &frameExecuted, int maxInstr,
                    uint32_t &ipMin, uint32_t &ipMax, bool *stopped, Stjr86Jit *jit) {
	ipMin = 0xFFFFFFFFu; ipMax = 0;
	if (jit) {
		int total = 0;
		while (total < maxInstr) {
			uint32_t m2 = ipMin, M2 = ipMax;
			bool s2 = false;
			int ran = jit->run(cpu, maxInstr - total, m2, M2, &s2);
			if (ran == -1) break;  // declined: interpreter loop below
			if (ran == -2) {       // reached CS=0xF000: run the stub, re-enter
				if (!handleRomStub(cpu, kern)) break;
				continue;
			}
			if (m2 < ipMin) ipMin = m2;
			if (M2 > ipMax) ipMax = M2;
			total += ran;
			frameExecuted += (uint64_t)ran;
			if (s2) { if (stopped) *stopped = true; instrExec += (uint64_t)total; return total; }
			if (ran == 0) break;
		}
		if (total > 0) { instrExec += (uint64_t)total; return total; }
	}
	int n = 0;
	for (; n < maxInstr; n++) {
		if (handleRomStub(cpu, kern)) continue;
		uint32_t la = ((uint32_t)cpu.r.cs << 4) + (uint16_t)cpu.ip;
		if (la < ipMin) ipMin = la;
		if (la > ipMax) ipMax = la;
		if (!cpu.step()) {
			if (stopped) *stopped = true;
			break;
		}
		frameExecuted++;
		double frac = (double)frameExecuted / (double)kVgaInstrPerFrame;
		kern.vga().setHostMs(frameStartMs + frac * FRAME_MS);
	}
	instrExec += (uint64_t)n;
	return n;
}

// --- MPU-401 device model + MT-32 synth -------------------------------------
// A compact MPU-401 emulation matching DOSBox's externally observable behaviour
// for the two modes STJR-style MIDI drivers use:
//   * UART mode        - every write to 0x330 is a raw MIDI byte.
//   * send data (0xd#) - subsequent 0x330 writes are MIDI message bytes.
// Command writes (0x331) always queue an ACK (0xfe) so the driver's reset poll
// terminates.  The MIDI bytes are buffered and fed to the MidiDriver once
// per frame (see the MPU-401 init block in bootAndRun).

// The game emits General MIDI over the MPU-401 (it sends SC-55 + XG init and
// General MIDI program numbers, and writes no OPL).  When the selected driver
// is an MT-32, GM program numbers fed straight through select MT-32 patch #N
// directly (e.g. GM 41 lands on "Ice Rain"), so program-change data bytes are
// rewritten through MidiDriver::_gmToMt32 before reaching the driver -- the
// same remap other engines use.  Entries above 127 (unmapped drum kits) are
// left untouched.
struct StjrMpu401 {
	bool gmToMt32 = false;      // selected driver is MT-32: remap GM programs
	bool uart = false;          // DOSBox default: reset leaves intelligent off; 0x3f -> UART
	uint8_t commandByte = 0;    // 0xe# intelligent command awaiting one data byte
	bool wsd = false;           // intelligent "send data" (0xd0-0xd7) active
	bool wsm = false;           // intelligent "send system message" (0xdf)
	uint8_t runningStatus = 0;  // MIDI running status for the GM->MT-32 program remap
	bool inSysex = false;       // inside a 0xF0..0xF7 system-exclusive block
	std::vector<uint8_t> ackQueue;   // bytes the host may read back (ACK/responses)
	std::vector<uint8_t> midiBuf;    // MIDI bytes to feed to the MidiDriver this frame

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
		if (gmToMt32) {
			if (inSysex) {
				if (v == 0xF7) inSysex = false;
			} else if (v == 0xF0) {
				inSysex = true;
			} else if (v >= 0xF8) {
				// system realtime: interleaves, does not alter running status
			} else if (v >= 0x80) {
				runningStatus = v;                               // channel voice mode / status
			} else if ((runningStatus & 0xF0) == 0xC0) {
				uint8_t m = MidiDriver::_gmToMt32[v & 0x7F];     // program number -> MT-32 patch
				if (m <= 127) v = m;
			}
		}
		midiBuf.push_back(v);
	}
};

// MidiDriver::send() takes a PACKED message (status in the low byte, then the
// data bytes), not single bytes -- feeding raw bytes would turn every note-on
// into "note 0, velocity 0" and SysEx would never be assembled.  This state
// machine reassembles the MPU-401 byte stream into messages (handling running
// status and SysEx fragments across frames) and dispatches them via
// send(status, d1, d2) / sysEx(framed).
struct StjrMidiFeed {
	uint8_t runningStatus = 0;   // last channel-voice status (running status)
	uint8_t status = 0;          // status of the message being assembled
	uint8_t data[2] = {0, 0};
	int got = 0;                 // data bytes collected for current message
	int need = 0;                // data bytes required to complete it
	bool inSysex = false;
	std::vector<uint8_t> sysex;  // framed SysEx being assembled (includes F0)

	void feed(MidiDriver *drv, const std::vector<uint8_t> &bytes) {
		for (uint8_t b : bytes) {
			if (inSysex) {
				sysex.push_back(b);
				if (b == 0xF7) {
					if (drv && sysex.size() >= 2) drv->sysEx(sysex.data(), (uint16)sysex.size());
					sysex.clear(); inSysex = false; runningStatus = 0;
				}
				continue;
			}
			if (b >= 0x80) {
				if (b == 0xF0) { inSysex = true; sysex.clear(); sysex.push_back(b); continue; }
				if (b >= 0xF8) { if (drv) drv->send(b, 0, 0); continue; }   // realtime: single byte
				if (b >= 0xF0) {                                            // system common
					int n = (b == 0xF2) ? 2 : ((b == 0xF1 || b == 0xF3) ? 1 : 0);
					status = b; got = 0; need = n; runningStatus = 0;
					if (need == 0 && drv) drv->send(b, 0, 0);
					continue;
				}
				status = b; runningStatus = b; got = 0;                       // channel voice
				need = ((b & 0xF0) == 0xC0 || (b & 0xF0) == 0xD0) ? 1 : 2;
				continue;
			}
			// Data byte.
			if (need == 0) {
				if (!runningStatus) continue;                               // stray data byte
				status = runningStatus; got = 0;
				need = ((status & 0xF0) == 0xC0 || (status & 0xF0) == 0xD0) ? 1 : 2;
			}
			if (got < 2) data[got] = b;
			got++;
			if (got >= need && drv) {
				drv->send(status, data[0], need > 1 ? data[1] : 0);
				need = 0; got = 0;                                            // ready for running-status continuation
			}
		}
	}
};

Common::Error Stjr86Emu::bootAndRun(const std::string &dataDir,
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
	// x86-64 JIT (Phase 2a): blocks run through the code cache; untranslated
	// opcodes fall back to the interpreter.  On non-x86-64 hosts the JIT
	// declines and the interpreter loop runs unchanged.
	Startrek::Stjr86Jit jit;
	cpu.jitWriteHook = Startrek::stjr86JitWriteHook;
	// The kernel maps guest C:\<path> to <root>/...; C:\TREK2 is the install dir, so
	// _root must be the directory that contains TREK2.
	kern.init(&cpu, rootForC.c_str());
	if (!isoPath.empty()) kern.setIsoPath(isoPath);

	// Both accepted host layouts map the install dir to the same guest path
	// (the kernel's C: root is the directory holding TREK2/), so the guest
	// always sees the program launched from C:\TREK2.
	const std::string canonName = "C:\\TREK2\\TREKJR.EXE";
	if (!kern.bootExe(&cpu, exeStr, canonName)) {
		debug("STJR86: bootExe failed for '%s' (lastUnknown=[%s])", exeStr.c_str(), kern.lastUnknown());
		return Common::kPathNotFile;
	}
	cpu.interruptHook = [&](int vec, Startrek::Stjr86Cpu &c) -> bool {
		return kern.interrupt(vec, c);
	};
	// Determine the mixer's output rate so all our audio streams are fed at it.
	{
		Audio::Mixer *mix0 = g_system->getMixer();
		if (mix0) { uint r = mix0->getOutputRate(); if (r >= 8000 && r <= 192000) mixerRate = (int)r; }
		debug("STJR86: mixer output rate = %d Hz, stream channel volume = %d", mixerRate, kStreamVol);
	}
	// --- SB16 FM (OPL3) music emulation -------------------------------------
	// STJR selects its music driver from trek2.cfg (music=A002 => Sound Blaster
	// FM / OPL3).  The shared kernel models SB DSP (digital) + PC speaker but NOT
	// the OPL3 FM chip, so music would be silent.  We drive the raw DOSBox dbopl
	// Chip here from the game's writes to 0x388-0x38D and mix its output into a
	static const int kOplRate = 22050;
	OPL::DOSBox::DBOPL::Chip *oplChip = nullptr;
	Audio::QueuingAudioStream *oplStream = nullptr;
	Audio::SoundHandle oplHandle;
	StjrSincResampler *oplResL = nullptr, *oplResR = nullptr;  // 22050 -> mixerRate band-limit
	uint oplSel = 0;
	double oplSampleCarry = 0.0;
#ifndef DISABLE_DOSBOX_OPL
{
		OPL::DOSBox::DBOPL::InitTables();
		oplChip = new OPL::DOSBox::DBOPL::Chip();
		oplChip->Setup(kOplRate);
		Audio::Mixer *mixerEarly = g_system->getMixer();
		// OPL renders natively at 22050 but the mixer runs at mixerRate (e.g. 44100);
		// queueing at 22050 made the mixer LINEARLY resample it (no low-pass) ->
		// spectral images -> harsh static. Band-limit here instead; mixer then copies.
		oplStream = Audio::makeQueuingAudioStream(mixerRate, true /*stereo*/);
		oplResL = new StjrSincResampler((double)kOplRate, (double)mixerRate);
		oplResR = new StjrSincResampler((double)kOplRate, (double)mixerRate);
		if (mixerEarly && oplStream)
			mixerEarly->playStream(Audio::Mixer::kMusicSoundType, &oplHandle, oplStream, -1,
			                        kStreamVol);
		else if (oplStream)
			delete oplStream;
	}
#endif

	// --- MPU-401 MIDI music ----------------------------------------------------
	// Model the MPU-401 (see StjrMpu401) and feed its byte stream through
	// ScummVM's standard MidiDriver interface.  The user's music_driver
	// selection, ROM lookup and synth rendering are handled by core audio
	// code; if no driver is available the port model still answers ACKs so
	// the game's MIDI probe completes and it falls back to SB digital audio.
	StjrMpu401 mpu;
	MidiDriver *midiDriver = nullptr;
	StjrMidiFeed midiFeed;
	{
		MidiDriver::DeviceHandle dev = MidiDriver::detectDevice(MDT_PREFER_MT32 | MDT_MIDI);
		if (dev) {
			midiDriver = MidiDriver::createMidi(dev);
			if (midiDriver && midiDriver->open() != 0) {
				debug("STJR86: MIDI driver open failed (music type %d)", (int)MidiDriver::getMusicType(dev));
				delete midiDriver;
				midiDriver = nullptr;
			} else if (midiDriver) {
				mpu.gmToMt32 = (MidiDriver::getMusicType(dev) == MT_MT32);
				debug("STJR86: MIDI driver ready (music type %d, GM->MT-32 remap %s)",
				      (int)MidiDriver::getMusicType(dev), mpu.gmToMt32 ? "on" : "off");
			}
		} else {
			debug("STJR86: no MIDI driver selected; MPU-401 answers ACKs only");
		}
	}
	cpu.portHook = [&](uint16_t port, uint8_t val, bool write, Startrek::Stjr86Cpu &) -> uint8_t {
		// MPU-401 (MIDI) at 0x330 (data) / 0x331 (command/status).  Handle in the
		// glue and do NOT forward to the kernel stub, so the game's reset/ACK
		// handshake completes and its MIDI bytes reach the MidiDriver.
		if (port == 0x330 || port == 0x331) {
			if (write) {
				if (port == 0x331) mpu.writeCommand(val);
				else               mpu.writeData(val);
				return 0;
			}
			if (port == 0x331) return mpu.statusEmpty() ? 0xbf : 0x3f;   // 0x80 set when queue empty
			return mpu.readData();                                       // 0x330: queued reply or ACK
		}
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

	// STJR draws its own software cursor from the INT 33h position (AX=03).  Hide the
	// system cursor so there is a single pointer; the guest position is driven from
	// the desktop pointer (hostMouseScreen).
	CursorMan.showMouse(false);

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
	uint64_t fpsReportInstr = 0;                            // instrExec snapshot for avg instr/frame
	uint8_t palBuf[256 * 3];
	uint32_t palHash = 0;
	uint32_t fbHash = 0;

	// M4 mouse motion tracking: ScummVM gives absolute (x,y); we feed deltas to
	// hostMouseMotion.  Initial cursor at (0,0); first delta is the absolute.

	// M6: SB DMA audio mixer hookup.  A QueuingAudioStream at mixer-native rate
	// (22050 Hz mono, 16-bit signed) is started once; each frame we drain the
	// kernel's SB sample ring and queueBuffer it.  The kernel does the linear
	// interpolation from the SB rate (11111 Hz etc.) to 22050 Hz.
	static const int kMixerRate = 22050;   // SB+SPK generated internally at 22050 (SPK native)
	// Feed the mixer at mixerRate: we band-limit-upsample the 22050 Hz SB+SPK stream
	// below so the mixer copyConverts it (no lossy linear resample -> no HF images).
	Audio::QueuingAudioStream *sbStream = Audio::makeQueuingAudioStream(mixerRate, false /*stereo*/);
	// Each source gets its own mixer-rate stream + persistent band-limited resampler.
	Audio::QueuingAudioStream *spkStream = Audio::makeQueuingAudioStream(mixerRate, false /*stereo*/);
	StjrSincResampler *sbDmaRes = nullptr; int sbDmaResRate = -1;
	StjrSincResampler *spkRes = nullptr;
	Audio::SoundHandle sbHandle, spkHandle;
	Audio::Mixer *mixer = g_system->getMixer();
	if (mixer && sbStream) {
		mixer->playStream(Audio::Mixer::kSFXSoundType, &sbHandle, sbStream, -1,
		                  kStreamVol);
	}
	if (mixer && spkStream) {
		mixer->playStream(Audio::Mixer::kSFXSoundType, &spkHandle, spkStream, -1,
		                  kStreamVol);
	} else if (spkStream) {
		delete spkStream;
	}
	// M16: track CT mixer master volume changes and reflect them on the SB stream.
	// DOSBox's CT mixer uses 0..31 (4-bit).  ScummVM per-channel volume is 0..255.
	int sbLastMasterVol = -1;
	while (!Engine::shouldQuit() && !kern.terminated()) {
		double frameStartMs = hostMs;
		vga.beginFrame(frameStartMs);

		// Advance virtual time one frame and count how many IRQ0s came due.
		// They are delivered interleaved with the CPU run (one per slice, see
		// below) so a guest that reprogrammed counter 0 faster than 60 Hz loses
		// no ticks -- the old single drainIrq0() delivered at most one per frame.
		uint64_t irqBefore = kern.pit().irq0Count;
		kern.pitTick(FRAME_MS);
		uint64_t irqDue = kern.pit().irq0Count - irqBefore;
		kern.pitIrqPending();   // clear the pending flag; delivery is count-based

		// M6: drain SB DMA at the frame boundary; this also raises IRQ7 on DMA complete.
		kern.sbAudioDrain((uint64_t)(frameStartMs + FRAME_MS));

		// M16: track CT mixer master volume; applied as a multiplier when samples
		// are mixed below.  (ScummVM Mixer has no public per-handle volume API;
		// we scale in our own mix step so we don't touch the user's SFX setting.)
		int sbMaster = kern.sbMasterVolume();   // 0..31
		(void)sbLastMasterVol;

		// Run the guest in slices until it parks or the per-frame caps bite.
		// A fixed instruction budget starves the guest when sound is on: the
		// music driver needs more instructions per tick than the budget, so the
		// guest falls behind in work (sluggish game + drawn-out music) even
		// though the tick rate itself is correct.  Instead, give the guest as
		// much CPU as it needs per tick and stop early when it is waiting for
		// the next tick: HLT, or a full slice inside a tiny IP window (a poll
		// loop on the BIOS tick counter).  The frame then sleeps until the next
		// deadline, so the wait costs no host CPU.  The instruction cap and
		// the wall-clock guard bound the damage of a genuinely CPU-bound guest
		// (host speed is then the limit, as it must be).
		uint64_t frameExecuted = 0;
		bool cpuStopped = false;
		uint32_t frameWallStart = g_system->getMillis();
		const int kSliceInstr = 2048;
		const int kFrameCap = kInstrPerFrame;   // STJR86_INSTR overrides the cap
		while (frameExecuted < (uint64_t)kFrameCap) {
			if (irqDue > 0) { stjrInjectIrq(cpu, 0x08); irqDue--; }   // also resumes a HLT idle loop
			int want = (int)std::min<uint64_t>((uint64_t)kSliceInstr, (uint64_t)kFrameCap - frameExecuted);
			uint32_t ipMin, ipMax;
			bool stopped = false;
			uint64_t writesBefore = g_memWrites;
			uint64_t readsBefore = g_portReads;
			int ran = runSlice(cpu, kern, frameStartMs, frameExecuted, want, ipMin, ipMax, &stopped, nullptr);
			// Parked until the next tick: a full slice inside a tiny IP window
			// that wrote nothing to memory AND read no ports is a memory poll
			// (tick counter / input flag), whose condition the frame loop advances
			// independently (pitTick, IRQ delivery), so parking is safe.  A work
			// loop (memset, table fill) writes constantly and keeps running.
			// Port polls are NOT parked: the VGA retrace bit is driven by hostMs,
			// which only advances as instructions execute -- parking there would
			// freeze the guest in a retrace wait forever (observed: boot stuck at
			// 2048 instr/frame in an IN 0x3DA / TEST 08h loop).  Mis-detection is
			// harmless: the guest pauses for one frame and resumes; it never hangs.
			if (ipMax - ipMin <= 64 && g_memWrites == writesBefore && g_portReads == readsBefore) break;
			if (g_system->getMillis() - frameWallStart >= 14) break;   // host-time guard
		}
		if (cpuStopped) {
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

		// Framebuffer: linear 320x200 at 0xA0000 (mode 13h).
		const uint8_t *fb = &cpu._mem[0xA0000];
		uint32_t fh = 2166136261u;
		for (int i = 0; i < 320 * 200; i++) fh = (fh ^ fb[i]) * 16777619u;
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
			int sbRate = kern.sbAudioRate();
			if (sbRate <= 0) sbRate = 11111;
			// SB digital: band-limit-resample DIRECTLY from the native DSP rate to the mixer
			// rate (persistent kernel, recreated when the DSP rate changes). The previous
			// two-stage path linearly interpolated the DSP rate up to 22050 first, which folded
			// spectral images into the audible band -> harsh static on SB music (interplay-logo
			// intro). One band-limited step to mixerRate lets the mixer copy it cleanly.
			if (sbGot > 0 && sbStream) {
				if (!sbDmaRes || sbDmaResRate != sbRate) {
					delete sbDmaRes;
					sbDmaRes = new StjrSincResampler((double)sbRate, (double)mixerRate);
					sbDmaResRate = sbRate;
				}
				int16_t sbin2[1024];
				for (int i = 0; i < sbGot; i++)
					sbin2[i] = (int16_t)(((int32_t)sbIn[i] * sbMaster) / 62);
				sbDmaRes->push(sbin2, sbGot);
				int maxUp = (int)((int64_t)sbGot * mixerRate / sbRate) + 4 * StjrSincResampler::HW + 32;
				// Pool of rotating buffers, DisposeAfterUse::NO: queued buffers are
				// never freed/reused while the mixer may still be reading them.
				// (Test for heap-lifetime corruption of queued SB buffers.)
				static int16_t *sbPool[16]; static int sbPoolNext = 0;
				if (!sbPool[0]) { for (int i = 0; i < 16; i++) sbPool[i] = new int16_t[8192]; }
				int16_t *upbuf = sbPool[sbPoolNext]; sbPoolNext = (sbPoolNext + 1) & 15;
				int gotUp = sbDmaRes->pull(upbuf, maxUp < 8192 ? maxUp : 8192);
				if (gotUp > 0) {
					sbStream->queueBuffer((byte *)upbuf, gotUp * sizeof(int16_t), DisposeAfterUse::NO, Audio::FLAG_16BITS | Audio::FLAG_LITTLE_ENDIAN);
				} else {
					// pool slot reused next round; nothing to free
				}
			}
			// PC speaker (native 22050 Hz): own band-limited stream to the mixer rate.
			if (spkGot > 0 && spkStream) {
				if (!spkRes) spkRes = new StjrSincResampler((double)kMixerRate, (double)mixerRate);
				int16_t spin2[1024];
				for (int i = 0; i < spkGot; i++)
					spin2[i] = (int16_t)(((int32_t)spkIn[i] * sbMaster) / 62);
				spkRes->push(spin2, spkGot);
				int maxUp = (int)((int64_t)spkGot * mixerRate / kMixerRate) + 4 * StjrSincResampler::HW + 32;
				int16_t *upbuf = new int16_t[maxUp];   // delete[]-safe: see SB note above
				int gotUp = spkRes->pull(upbuf, maxUp);
				if (gotUp > 0) {
					spkStream->queueBuffer((byte *)upbuf, gotUp * sizeof(int16_t), DisposeAfterUse::YES, Audio::FLAG_16BITS | Audio::FLAG_LITTLE_ENDIAN);
				} else {
					delete[] upbuf;
				}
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
				if (oplResL && oplResR) {
					std::vector<int16_t> lIn(need), rIn(need);
					for (int i = 0; i < need; i++) { lIn[i] = o16[2*i]; rIn[i] = o16[2*i + 1]; }
					oplResL->push(lIn.data(), need); oplResR->push(rIn.data(), need);
					int cap = (int)((double)need * mixerRate / (double)kOplRate) + 64;
					std::vector<int16_t> lOut(cap), rOut(cap);
					int gl = oplResL->pull(lOut.data(), cap); int gr = oplResR->pull(rOut.data(), cap);
					int gn = (gl < gr) ? gl : gr;
					if (gn > 0) {
						int16_t *sbuf = new int16_t[gn * 2];
						for (int i = 0; i < gn; i++) { sbuf[2*i] = lOut[i]; sbuf[2*i + 1] = rOut[i]; }
						oplStream->queueBuffer((byte *)sbuf, gn * 2 * sizeof(int16_t),
						                     DisposeAfterUse::YES, Audio::FLAG_16BITS | Audio::FLAG_STEREO | Audio::FLAG_LITTLE_ENDIAN);
					}
					delete[] out2;   // resampled path queues sbuf; free the native render buffer ourselves
				} else {
					oplStream->queueBuffer(out2, need * 2 * sizeof(int16_t),
					                     DisposeAfterUse::YES, Audio::FLAG_16BITS | Audio::FLAG_STEREO | Audio::FLAG_LITTLE_ENDIAN);
				}
			}
		}
#endif

		// Feed buffered MIDI bytes to the MidiDriver.  Rendering into the
		// mixer is handled by the driver itself (MidiDriver_Emulated).
		if (!mpu.midiBuf.empty()) {
			midiFeed.feed(midiDriver, mpu.midiBuf);
			mpu.midiBuf.clear();
		}

		g_system->updateScreen();

		// Periodic effective-fps report: fps well below 60 means the host cannot
		// keep up (interpreter- or device-bound); avg instr/frame pinned at the
		// cap means the guest is starving for CPU; well below the cap means the
		// guest parks on ticks and the host is idle between frames.
		frameCount++;
		{
			uint32_t fn = g_system->getMillis();
			if (fn - fpsReportMs >= 3000) {
				uint32_t el = fn - fpsReportMs;
				// Average instructions actually executed per frame: pinned at
				// the cap means the guest is still starving (raise STJR86_INSTR
				// or the wall-clock guard is the binding constraint); well below
				// it means the guest parks on ticks and the host is idle.
				uint64_t dInstr = instrExec - fpsReportInstr;
				debug("STJR86 perf: %u frames in %ums => %.1f fps (cap=%d, avg %llu instr/frame)",
				      frameCount, el, frameCount * 1000.0 / (el ? el : 1), kInstrPerFrame,
				      (unsigned long long)(frameCount ? dInstr / frameCount : 0));
				frameCount = 0; fpsReportMs = fn; fpsReportInstr = instrExec;
			}
		}

		// M4: forward host input to the kernel.  Keyboard events go to the
		// 8042 model + IRQ1 (vec 9); mouse motion/buttons go straight to the
		// INT 33h state (no IRQ12 -- STJR polls AX=03).
		Common::Event ev;
		while (g_system->getEventManager()->pollEvent(ev)) {
			switch (ev.type) {
			case Common::EVENT_KEYDOWN:
				hostKey(cpu, kern, ev.kbd.keycode, true);
				break;
			case Common::EVENT_KEYUP:
				hostKey(cpu, kern, ev.kbd.keycode, false);
				break;
			case Common::EVENT_MOUSEMOVE:
				kern.hostMouseScreen((float)ev.mouse.x, (float)ev.mouse.y, 320, 200);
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

	if (oplChip) {
		delete oplChip;
		oplChip = nullptr;
	}
	if (midiDriver) {
		midiDriver->close();
		delete midiDriver;
		midiDriver = nullptr;
	}
	delete oplResL; oplResL = nullptr;
	delete oplResR; oplResR = nullptr;
	delete sbDmaRes; sbDmaRes = nullptr;
	delete spkRes; spkRes = nullptr;

	debug("STJR86: exiting frame loop (terminated=%d quit=%d int21=%llu)",
	      (int)kern.terminated(), (int)Engine::shouldQuit(),
	      (unsigned long long)kern.callCount(0x21));

	return Common::kNoError;
}

} // namespace Startrek
