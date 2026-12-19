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

// DOSBox-derived OPL3 (dbopl) emulator, used to synthesize the SB16's FM music
// (ports 0x388-0x38D).  The shared kernel deliberately does NOT model the FM
// chip, so we drive the raw DBOPL::Chip here and mix its output into a separate
// music stream.  Guarded so the build still links if DOSBox OPL is disabled.
#ifndef DISABLE_DOSBOX_OPL
#include "audio/softsynth/opl/dbopl.h"
#endif

#include <cstdio>
#include <map>
#include <string>

namespace Startrek {

// Frame pacing: 60 Hz target wall-clock; 50000 CPU instructions per virtual
// frame is a coarse budget that comfortably covers DOS games of this era.
// We advance vga.hostMs proportionally within each frame so the retrace bit
// at 0x3DA toggles at the right virtual times.
static const double   FRAME_MS         = 1000.0 / 60.0;
static const int      INSTR_PER_FRAME  = 50000;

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
	cpu.injectInterrupt(0x09);
}

// Run the CPU for one virtual frame, advancing hostMs proportionally.
// Returns false if the CPU halted or hit an unsupported opcode.
static bool runOneFrame(Stjr86Cpu &cpu, Stjr86Kernel &kern,
                        double frameStartMs) {
	for (int i = 0; i < INSTR_PER_FRAME; i++) {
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
		if (!cpu.step()) return false;
		double frac = (double)i / (double)INSTR_PER_FRAME;
		kern.vga().setHostMs(frameStartMs + frac * FRAME_MS);
	}
	return true;
}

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
	// STJR86_AUDIO_DEBUG=1: histogram audio-device port traffic + count samples produced
	// by the SB/PC-speaker pipeline, printed every ~3s and at exit.  Lets us tell, in
	// gameplay, whether the game drives SB DMA, MPU-401 (MIDI), AdLib/OPL, PC speaker,
	// or none (Redbook CD audio) - and whether our mixer is actually getting samples.
	const bool aDbg = getenv("STJR86_AUDIO_DEBUG") != nullptr;
	std::map<uint16_t,uint64_t> aWr, aRd;
	uint64_t totSbSamples = 0, totSpkSamples = 0;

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
		oplStream = Audio::makeQueuingAudioStream(kOplRate, true /*stereo*/);
		if (mixerEarly && oplStream)
			mixerEarly->playStream(Audio::Mixer::kMusicSoundType, &oplHandle, oplStream, -1,
			                        Audio::Mixer::kMaxChannelVolume);
		else if (oplStream)
			delete oplStream;
	}
#else
	(void)oplEnabled;
#endif

	cpu.portHook = [&](uint16_t port, uint8_t val, bool write, Startrek::Stjr86Cpu &) -> uint8_t {
		if (aDbg) { if (write) aWr[port]++; else aRd[port]++; }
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
	uint32_t frameDeadlineMs = wallStartMs;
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
	static const int kMixerRate = 22050;
	Audio::QueuingAudioStream *sbStream = Audio::makeQueuingAudioStream(kMixerRate, false /*stereo*/);
	Audio::SoundHandle sbHandle;
	Audio::Mixer *mixer = g_system->getMixer();
	if (mixer && sbStream) {
		mixer->playStream(Audio::Mixer::kSFXSoundType, &sbHandle, sbStream, -1,
		                  Audio::Mixer::kMaxChannelVolume);
	}
	// M16: track CT mixer master volume changes and reflect them on the SB stream.
	// DOSBox's CT mixer uses 0..31 (4-bit).  ScummVM per-channel volume is 0..255.
	int sbLastMasterVol = -1;

	uint32_t audioLastReportMs = 0;
	auto audioReport = [&](const char *tag) {
		if (!aDbg) return;
		struct R { const char*nm; uint16_t lo, hi; } rr[] = {
			{"SB_DSP",0x220,0x22F},{"SB_MIX",0x22C,0x22D},{"OPL",0x388,0x38B},
			{"MPU401",0x330,0x331},{"GAME",0x201,0x201},{"SPKR61",0x61,0x61}};
		std::string s = "[audio "; s += tag; s += "] sbMaster=";
		s += std::to_string(kern.sbMasterVolume());
		s += " totSBsamp="; s += std::to_string((unsigned long long)totSbSamples);
		s += " totSPKsamp="; s += std::to_string((unsigned long long)totSpkSamples);
		s += " totOPLsamp="; s += std::to_string((unsigned long long)totOplSamples); s += " |";
		for (auto &x : rr) { uint64_t w=0,r=0;
			for (auto &k : aWr) if (k.first>=x.lo && k.first<=x.hi) w+=k.second;
			for (auto &k : aRd) if (k.first>=x.lo && k.first<=x.hi) r+=k.second;
			s += " "; s += x.nm; s += "(w="; s += std::to_string((unsigned long long)w);
			s += ",r="; s += std::to_string((unsigned long long)r); s += ")"; }
		debug("%s", s.c_str());
	};

	while (!Engine::shouldQuit() && !kern.terminated()) {
		double frameStartMs = hostMs;
		vga.beginFrame(frameStartMs);

		kern.pitTick(FRAME_MS);
		if (kern.pitIrqPending()) {
			cpu.injectInterrupt(0x08);
		}

		// M6: drain SB DMA at the frame boundary; this also raises IRQ7 on DMA complete.
		kern.sbAudioDrain((uint64_t)(frameStartMs + FRAME_MS));

		// M16: track CT mixer master volume; applied as a multiplier when samples
		// are mixed below.  (ScummVM Mixer has no public per-handle volume API;
		// we scale in our own mix step so we don't touch the user's SFX setting.)
		int sbMaster = kern.sbMasterVolume();   // 0..31
		(void)sbLastMasterVol;

		if (!runOneFrame(cpu, kern, frameStartMs)) {
			debug("STJR86: CPU halted or unsupported at frame hostMs=%.1f lastUnknown=[%s]",
			      hostMs, kern.lastUnknown());
			break;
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
			totSbSamples += sbGot; totSpkSamples += spkGot;
			int sbRate = kern.sbAudioRate();
			if (sbRate <= 0) sbRate = 11111;
			int sbOut = sbGot > 0 ? (int)((int64_t)sbGot * kMixerRate / sbRate) : 0;
			int total = sbOut > spkGot ? sbOut : spkGot;   // mix to the longer stream
			if (total > 0) {
				byte *out = (byte *)malloc(total * sizeof(int16_t));
				int16_t *out16 = (int16_t *)out;
				for (int i = 0; i < total; i++) {
					int32_t v = 0;
					if (i < sbOut) {
						int64_t srcPos = (int64_t)i * sbRate;
						int j = (int)(srcPos / kMixerRate);
						int frac = (int)(srcPos % kMixerRate);
						int16_t a = sbIn[j < sbGot ? j : sbGot - 1];
						int16_t b = sbIn[(j + 1) < sbGot ? (j + 1) : sbGot - 1];
						v += a + ((int32_t)(b - a) * frac) / kMixerRate;
					}
					if (i < spkGot) v += spkIn[i];
					// M16: scale by CT mixer master volume (0..31) before clipping.
					v = v * sbMaster / 31;
					if (v >  32767) v =  32767;
					if (v < -32768) v = -32768;
					out16[i] = (int16_t)v;
				}
				sbStream->queueBuffer(out, total * sizeof(int16_t),
				                      DisposeAfterUse::YES, Audio::FLAG_16BITS);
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
				byte *out2 = (byte *)malloc(need * 2 * sizeof(int16_t));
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
				oplStream->queueBuffer(out2, need * 2 * sizeof(int16_t),
				                      DisposeAfterUse::YES,
				                      Audio::FLAG_16BITS | Audio::FLAG_STEREO);
			}
		}
#endif

		g_system->updateScreen();

		if (aDbg && g_system->getMillis() - audioLastReportMs > 3000) {
			audioLastReportMs = g_system->getMillis();
			audioReport("periodic");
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
		if (frameDeadlineMs > nowMs) {
			g_system->delayMillis(frameDeadlineMs - nowMs);
		} else if ((int)(nowMs - frameDeadlineMs) > 100) {
			frameDeadlineMs = nowMs;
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

	debug("STJR86: exiting frame loop (terminated=%d quit=%d int21=%llu)",
	      (int)kern.terminated(), (int)Engine::shouldQuit(),
	      (unsigned long long)kern.callCount(0x21));

	return Common::kNoError;
}

} // namespace Startrek
