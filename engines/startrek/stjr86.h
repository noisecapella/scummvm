// ScummVM - Graphic Adventure Engine
// Copyright (C) 2026 ScummVM contributors
// SPDX-License-Identifier: GPL-2.0-or-later
//
// stjr86.h — a correct 8086/8088 real-mode CPU core for running TREKJR.EXE.
//
// This is the "emulate the EXE" path (exact fidelity). From-scratch 8086:
// 1 MB real-mode memory, 16-bit GP registers, 16-bit flags, and a complete
// base-ISA decoder/executor (no 80186+/32-bit). The game is a plain real-mode
// Borland Pascal DOS program (see STJR_NOTES.md "X86 EMULATION RECON"), so no
// protected mode / DPMI / 386 is needed.
//
// The core is validated by a known-answer test harness (stjr86_test.cpp).

#ifndef STARTREK_STJR86_H
#define STARTREK_STJR86_H

#include <cstdint>
#include <cstddef>
#include <functional>
#include <vector>
#include <tuple>
// Standalone type aliases matching ScummVM's common/types.h
using uint8  = uint8_t;
using uint16 = uint16_t;
using uint32 = uint32_t;
using int8   = int8_t;
using int16  = int16_t;
using int32  = int32_t;

namespace Startrek {

// Optional memory-write log used to compare memory side effects against the
// reference run. Entry: linear address, size, value, CS, IP of the writing
// instruction.
extern bool g_logWrites;

// STJR86_WWATCH=<hex linear address>: report the first writes that touch a 32-byte
// window at that address, with the writing CS:IP.  Used to find who fills an area the
// guest later executes as code (a module/overlay that never got loaded).
extern uint32_t g_watchWrtAddr;
#include <cstdint>
extern uint64_t g_watchWrtCalls;   // total writeMem8/16 calls (diagnostic)
extern uint64_t g_portReads;       // total inPort8/16 calls (frame loop: port polls are not parked)
extern uint32_t g_watchWrtHits;

// STJR86_IMGWATCH=1: flag every DOS read (INT 21h AH=3Fh) whose destination overlaps the
// guest's own loaded .EXE image - that destroys the program's code.  The kernel prints the
// file and sets g_readClobber; the emulator then dumps the instructions that led to it.
extern bool g_imgWatch;
// With STJR86_IMGWATCH: one bit per 4K page of guest RAM, set whenever the CPU fetches
// an instruction from that page.  Lets the kernel's "file read overwrote the program"
// check tell real code from the program's own data/BSS (which is inside the .EXE image
// too, so a plain range test fires on innocent save-game reads).
extern uint8_t g_execPage[256];
extern int g_readClobber;

// STJR86_WVAL=<hex value>[:<lo>-<hi>]: report every guest write of that 16-bit value
// (or of a byte pair forming it) inside the given linear range.  Finds who stores a bogus
// segment into a data structure, without knowing the structure's address in advance.
extern bool g_allocTrace;         // STJR86_ALLOC=1: trace the guest's private heap manager
extern uint32_t g_watchWrtSize;   // STJR86_WWATCH window width (default 32)
extern uint32_t g_watchWval;      // value to match, 0xFFFFFFFF = off
extern uint32_t g_watchWvalLo;   // first linear address
extern uint32_t g_watchWvalHi;   // last linear address

// Ring buffer of the most recent writes into the STJR86_WWATCH window (post-mortem:
// who clobbered an area that the guest later executes or reads).
#define WWATCH_RING 64
struct WWatchHit {
	uint32_t n;      // hit ordinal
	uint32_t addr;   // linear address
	int size;        // 1 or 2
	uint32_t v;      // value written
	uint16_t cs, ip, ds, es, si, di;
	uint16_t bp, ax, cx, dx, sp;
	uint8_t op[6];   // bytes at CS:IP (the storing instruction)
};
extern WWatchHit g_watchWrtRing[WWATCH_RING];
extern uint32_t g_watchWrtRingN;
extern std::vector<std::tuple<uint32_t, int, uint32_t, uint16_t, uint16_t>> g_writes;

struct Reg16 {
	uint16 ax, bx, cx, dx, si, di, bp, sp;
	uint16 cs, ds, es, ss;
	// FS/GS: the 386 segment registers.  They are 0 after reset (as in DOSBox) and
	// TrekJR's movie decoder addresses its globals through GS and its control table
	// through FS, so they must be modelled, not folded into DS.
	uint16 fs, gs;
};

// 32-bit register view (for 66 prefix operand-size override)
struct Reg32 {
	uint32 eax, ebx, ecx, edx, esi, edi, ebp, esp;
};

class Stjr86Cpu {
public:
	// 1 MB guest RAM plus an EMS/expansion backing store from 0x100000 up (the
	// guest only ever sees the first 1 MB; the EMS window below redirects into it).
	static const size_t MEM_SIZE = 32u << 20; // 32 MB

	Stjr86Cpu();

	uint8_t *_mem;
	Reg16 r;
	Reg32 e; // 32-bit register view (for 66 prefix)
	uint32_t ip;       // offset within CS (low 16 bits meaningful)
	uint16_t flags;

	// Segment-override prefix state for the instruction being decoded.
	bool curSegOv = false;
	uint8_t curSegOvId = 0; // 0=ES 1=SS 2=DS 3=CS 4=FS 5=GS
	uint16_t segById(uint8_t id) const {
		switch (id) {
		case 0: return r.es;
		case 1: return r.ss;
		case 3: return r.cs;
		case 4: return r.fs;
		case 5: return r.gs;
		default: return r.ds;
		}
	}

	// EMS page redirect: the 4K pages of the 0xA0000-0xFFFFF window can be mapped
	// onto EMS backing store (linear >= 0x100000).  emsTarget[(a>>12)-0xA0] holds
	// the linear target of the page's start, or 0xFFFFFFFF for identity (plain RAM).
	// Mirrors DOSBox's PAGING_MapPage() of the E000 page frame (and of the segments
	// AH=50/4F segment mapping is allowed to map).
	uint64_t traceSeq = 0;   // current oracle record index (set by the driver)

	uint32_t emsTarget[0x100];
	uint32_t emsXlat(uint32_t a) const {
		if (a < 0xA0000u || a >= 0x100000u) return a;
		uint32_t t = emsTarget[(a >> 12) - 0xA0u];
		return t == 0xFFFFFFFFu ? a : t + (a & 0xFFFu);
	}

	// IVT helpers (the IVT lives at linear 0x0000).
	uint16_t ivtOffset(int vec) const;
	uint16_t ivtSegment(int vec) const;
	void setIvt(int vec, uint16_t offset, uint16_t segment);

	// Deliver a hardware interrupt at an instruction boundary (used by the replay
	// drivers to inject the oracle's recorded IRQs at the recorded instruction).
	void injectInterrupt(uint8 vec) { doInterrupt(vec); }

	inline uint32_t segOff(uint16_t seg, uint32_t off) const {
		return ((uint32_t)seg << 4) + (off & 0xFFFFu);
	}

	// Linear memory.
	uint8_t  readMem8(uint32_t addr) const;
	uint16_t readMem16(uint32_t addr) const;
	uint32_t readMem32(uint32_t addr) const;
	void     writeMem8(uint32_t addr, uint8_t v);
	void     logWatchWrite(uint32_t addr, int size, uint32_t v);
	void     writeMem16(uint32_t addr, uint16_t v);
	void     writeMem32(uint32_t addr, uint32_t v);
	// 32-bit segment-relative accessors.
	uint32_t readSeg32(uint16_t seg, uint32_t off) const { return readMem32(segOff(seg, off)); }
	void     writeSeg32(uint16_t seg, uint32_t off, uint32_t v) { writeMem32(segOff(seg, off), v); }

	// Segment-relative.
	uint8_t  readSeg8(uint16_t seg, uint32_t off) const { return readMem8(segOff(seg, off)); }
	uint16_t readSeg16(uint16_t seg, uint32_t off) const { return readMem16(segOff(seg, off)); }
	void     writeSeg8(uint16_t seg, uint32_t off, uint8_t v) { writeMem8(segOff(seg, off), v); }
	void     writeSeg16(uint16_t seg, uint32_t off, uint16_t v) { writeMem16(segOff(seg, off), v); }

	// I/O (default no-op; overridden by the DOS/video/sound layer).
	uint8_t  inPort8(uint16_t port);
	uint16_t inPort16(uint16_t port);
	void     outPort8(uint16_t port, uint8_t v);
	void     outPort16(uint16_t port, uint16_t v);

	// Flag bits.
	static const uint16 fCF  = 1u << 0;
	static const uint16 fPF  = 1u << 2;
	static const uint16 fAF  = 1u << 4;
	static const uint16 fZF  = 1u << 6;
	static const uint16 fSF  = 1u << 7;
	static const uint16 fTF  = 1u << 8;
	static const uint16 fIF  = 1u << 9;
	static const uint16 fDF  = 1u << 10;
	static const uint16 fOF  = 1u << 11;

	bool cf() const { return flags & fCF; }
	bool zf() const { return flags & fZF; }
	bool sf() const { return flags & fSF; }
	bool of() const { return flags & fOF; }
	bool jg() const { return !zf() && (sf()==of()); }
	bool pf() const { return flags & fPF; }
	void setFlag(uint16 bit, bool on) { if (on) flags |= bit; else flags &= ~bit; }
	// 32-bit register accessors (for 66 prefix).
	inline uint32_t &eaxRef() { return e.eax; }
	inline uint32_t &ebxRef() { return e.ebx; }
	inline uint32_t &ecxRef() { return e.ecx; }
	inline uint32_t &edxRef() { return e.edx; }
	inline uint32_t &esiRef() { return e.esi; }
	inline uint32_t &ediRef() { return e.edi; }
	inline uint32_t &ebpRef() { return e.ebp; }
	inline uint32_t &espRef() { return e.esp; }
	inline uint32_t reg32(uint8 idx) {
		switch (idx) {
		case 0: return e.eax; case 1: return e.ebx; case 2: return e.ecx; case 3: return e.edx;
		case 4: return e.esi; case 5: return e.edi; case 6: return e.ebp; case 7: return e.esp;
		} return 0;
	}
	inline void setReg32(uint8 idx, uint32_t v) {
		switch (idx) {
		case 0: e.eax = v; break; case 1: e.ebx = v; break; case 2: e.ecx = v; break; case 3: e.edx = v; break;
		case 4: e.esi = v; break; case 5: e.edi = v; break; case 6: e.ebp = v; break; case 7: e.esp = v; break;
		}
	}
	inline uint32_t *regPtr32(uint8 idx) {
		switch (idx) {
		case 0: return &e.eax; case 1: return &e.ebx; case 2: return &e.ecx; case 3: return &e.edx;
		case 4: return &e.esi; case 5: return &e.edi; case 6: return &e.ebp; case 7: return &e.esp;
		} return nullptr;
	}
	// Sync 16-bit and 32-bit views.
	void sync16To32() {
		e.eax = r.ax; e.ebx = r.bx; e.ecx = r.cx; e.edx = r.dx;
		e.esi = r.si; e.edi = r.di; e.ebp = r.bp; e.esp = r.sp;
	}
	void sync32To16() {
		r.ax = (uint16)(e.eax & 0xFFFF); r.bx = (uint16)(e.ebx & 0xFFFF);
		r.cx = (uint16)(e.ecx & 0xFFFF); r.dx = (uint16)(e.edx & 0xFFFF);
		r.si = (uint16)(e.esi & 0xFFFF); r.di = (uint16)(e.edi & 0xFFFF);
		r.bp = (uint16)(e.ebp & 0xFFFF); r.sp = (uint16)(e.esp & 0xFFFF);
	}

	// AH/AL helpers (the DOS/BIOS layers use these constantly).
	uint8_t ah() const { return (uint8_t)(r.ax >> 8); }
	uint8_t al() const { return (uint8_t)(r.ax & 0xFF); }
	void setAh(uint8_t v) { r.ax = (uint16)((r.ax & 0x00FF) | ((uint16)v << 8)); }
	void setAl(uint8_t v) { r.ax = (uint16)((r.ax & 0xFF00) | v); }
	void setDh(uint8_t v) { r.dx = (uint16)((r.dx & 0x00FF) | ((uint16)v << 8)); }
	void setDl(uint8_t v) { r.dx = (uint16)((r.dx & 0xFF00) | v); }
	void setBh(uint8_t v) { r.bx = (uint16)((r.bx & 0x00FF) | ((uint16)v << 8)); }
	void setBl(uint8_t v) { r.bx = (uint16)((r.bx & 0xFF00) | v); }
	void setCh(uint8_t v) { r.cx = (uint16)((r.cx & 0x00FF) | ((uint16)v << 8)); }
	void setCl(uint8_t v) { r.cx = (uint16)((r.cx & 0xFF00) | v); }
	// Register accessors (public for the test harness).
	uint16_t *regPtr16(uint8 idx);
	uint8_t *regLo8(uint8 idx);
	uint8_t *regHi8(uint8 idx);
	uint16_t reg16(uint8 idx) { return *regPtr16(idx); }
	void setReg16(uint8 idx, uint16_t v) { *regPtr16(idx) = v; }
	void setZS16(uint16 v);
	void setZS8(uint8 v);

	// Per-instruction hook, called just BEFORE each instruction executes (so the
	// registers it sees are the inputs of the instruction about to run).  Used by the
	// STJR86_WATCH diagnostic to find which instruction produces a given register
	// value; costs one null check per instruction when unset.
	std::function<void(Stjr86Cpu &)> stepHook;

	// Interrupt dispatch hook. Returns true if handled (it set CS:IP).
	std::function<bool(int, Stjr86Cpu &)> interruptHook;

	// Port hook (optional). Returns true if handled.
	// I/O port hook: called for IN (write=false; the return value is the byte
	// read) and OUT (write=true, val is the byte written).
	std::function<uint8_t(uint16_t, uint8_t, bool, Stjr86Cpu &)> portHook;

	// Execute one instruction. Returns false if unsupported / halted.
	bool step();

	// Run until halt or `maxSteps` (for testing / bounded execution).
	void run(uint64_t maxSteps);

	uint8_t  fetch8();
	uint16_t fetch16();
	uint32_t fetch32();

	bool halted;
	uint8_t exitCode;
	uint64_t cycles;
	uint64_t unsupportedCount;
	void logUnsupported(uint32_t ipAddr, uint8_t op);

	// 16-bit effective address (base+disp, no segment) from the last
	// decodeModRM() call. Used by LEA (which loads the offset, not the
	// segment:linear address).
	uint16_t rmOffset16;

private:
	static int popcount8(uint8 v);
	static int popcount16(uint16 v);

	void add8(uint8 a, uint8 b, uint8 &res);
	void sub8(uint8 a, uint8 b, uint8 &res);
	void adc8(uint8 a, uint8 b, uint8 &res);
	void sbb8(uint8 a, uint8 b, uint8 &res);
	void neg8(uint8 &v);
	void neg16(uint16 &v);
	void inc8(uint8 &v);  void dec8(uint8 &v);
	void inc16(uint16 &v); void dec16(uint16 &v);   // DOSBox-exact INC/DEC (CF preserved)
	void grp2_8(uint8 &v, uint8 op2, int kind);   // DOSBox-exact GRP2 (ROL/ROR/RCL/RCR/SHL/SHR/SAR)
	void grp2_16(uint16 &v, uint8 op2, int kind);
	void shift8(uint8 &v, int n, bool left, bool useCF);
	void shift16(uint16 &v, int n, bool left, bool useCF);
	void rotate8(uint8 &v, int n, bool left, bool throughCF);
	void rotate16(uint16 &v, int n, bool left, bool throughCF);

	// ModR/M decode. Returns the effective linear offset in *memOff and the
	// segment in *segOverride. `isReg` is true if mod==3 (r/m is a register).
	// Also records the 16-bit effective address (no segment) in rmOffset16.
	bool decodeModRM(uint8 &rmField, uint8 &regField, bool &rmIsReg, uint32_t &memOff, uint16_t &segOverride);

	bool condTaken(uint8 cc) const; // public for tests
	void doInterrupt(uint8 vec);
	bool execOpcode(uint8 op, uint8 segOvId, bool has66 = false);
	bool execOpcode66(uint8 op, uint8 segOvId);
};

} // namespace Startrek

#endif
