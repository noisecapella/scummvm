// ScummVM - Graphic Adventure Engine
// Copyright (C) 2026 ScummVM contributors
// SPDX-License-Identifier: GPL-2.0-or-later
//
// stjr86.cpp — 8086/8088 core. Complete base-ISA decode/execute.

#include "stjr86.h"

#include <cstdio>

#include <cstdlib>
#include <cstring>
#include <cstdarg>

namespace Startrek {

bool g_logWrites = false;
uint32_t g_watchWrtAddr = 0xFFFFFFFF;
uint32_t g_watchWrtSize = 32;   // STJR86_WWATCH=<addr>[:<size>] - window width, default 32
uint32_t g_watchWrtHits = 0;
std::vector<std::tuple<uint32_t, int, uint32_t, uint16_t, uint16_t>> g_writes;

// Standalone debug stub (ScummVM uses debug(); this is a printf for the test harness).
static void debug(const char *fmt, ...) {
	if (getenv("STJR_DEBUG")) {
		va_list ap; va_start(ap, fmt); vfprintf(stderr, fmt, ap); fprintf(stderr, "\n"); va_end(ap);
	}
}

static bool parity8(uint8 v) { v ^= (uint8)(v >> 4); v ^= (uint8)(v >> 2); v ^= (uint8)(v >> 1); return (v & 1) == 0; }

Stjr86Cpu::Stjr86Cpu() {
	_mem = (uint8_t *)malloc(MEM_SIZE);
	memset(_mem, 0, MEM_SIZE);
	memset(&r, 0, sizeof(r));
	ip = 0;
	flags = 0;
	halted = false;
	exitCode = 0;
	for (int i = 0; i < 0x100; i++) emsTarget[i] = 0xFFFFFFFFu;
	cycles = 0;
	unsupportedCount = 0;
	interruptHook = nullptr;
	portHook = nullptr;
}

uint16_t Stjr86Cpu::ivtOffset(int vec) const { return readMem16(vec * 4 + 0); }
uint16_t Stjr86Cpu::ivtSegment(int vec) const { return readMem16(vec * 4 + 2); }
void Stjr86Cpu::setIvt(int vec, uint16_t offset, uint16_t segment) {
	writeMem16(vec * 4 + 0, offset);
	writeMem16(vec * 4 + 2, segment);
}

uint8_t Stjr86Cpu::readMem8(uint32_t addr) const { return _mem[emsXlat(addr & 0xFFFFFu)]; }
uint16_t Stjr86Cpu::readMem16(uint32_t addr) const {
	addr &= 0xFFFFF;
	if ((addr & 0xFFFu) != 0xFFFu) {
		uint32_t a = emsXlat(addr);          // both bytes inside the same 4K page
		return (uint16)_mem[a] | ((uint16)_mem[a + 1] << 8);
	}
	return (uint16)_mem[emsXlat(addr)] | ((uint16)_mem[emsXlat((addr + 1) & 0xFFFFFu)] << 8);
}
uint32_t Stjr86Cpu::readMem32(uint32_t addr) const {
	return (uint32)readMem16(addr) | ((uint32)readMem16(addr + 2) << 16);
}
bool g_imgWatch = false;
uint8_t g_execPage[256];
int g_readClobber = 0;
bool g_allocTrace = false;
uint32_t g_watchWval = 0xFFFFFFFF;
uint32_t g_watchWvalLo = 0, g_watchWvalHi = 0;
static uint32_t g_watchWvalHits = 0;
uint64_t g_watchWrtCalls = 0;
uint64_t g_portReads = 0;
// Ring of the LAST writes into the STJR86_WWATCH window: the first hits are usually
// the legitimate load, and the interesting one is whoever clobbers it afterwards.
WWatchHit g_watchWrtRing[WWATCH_RING];
uint32_t g_watchWrtRingN = 0;
void Stjr86Cpu::logWatchWrite(uint32_t addr, int size, uint32_t v) {
	g_watchWrtCalls++;
	const uint32_t a = addr & 0xFFFFFu;
	// STJR86_WVAL: value watch (see stjr86.h).  Reports stores of a chosen 16-bit value.
	if (g_watchWval != 0xFFFFFFFFu && a >= g_watchWvalLo && a <= g_watchWvalHi) {
		const uint16_t v16 = (uint16_t)g_watchWval;
		const uint8_t lo = (uint8_t)v16, hi = (uint8_t)(v16 >> 8);
		bool hit = false;
		if (size >= 2) hit = ((uint16_t)v == v16);
		else if (size == 1) {
			const uint8_t b = (uint8_t)v;
			if (b == lo && readMem8((a + 1) & 0xFFFFFu) == hi) hit = true;
			if (b == hi && readMem8((a + 0xFFFFFu) & 0xFFFFFu) == lo) hit = true;
		}
		if (hit && ++g_watchWvalHits <= 60) {
			const uint32_t cla = ((uint32_t)r.cs << 4) + (uint16_t)ip;
			fprintf(stderr, "STJR86 wval#%u: write%d %05X = %08X (want %04X) from %04X:%04X [%02X %02X %02X %02X %02X %02X] (AX=%04X BX=%04X CX=%04X DX=%04X SI=%04X DI=%04X BP=%04X SP=%04X DS=%04X ES=%04X)\n",
			        g_watchWvalHits, size, a, v, v16, r.cs, (uint16_t)ip,
			        readMem8(cla), readMem8(cla + 1), readMem8(cla + 2), readMem8(cla + 3),
			        readMem8(cla + 4), readMem8(cla + 5),
			        r.ax, r.bx, r.cx, r.dx, r.si, r.di, r.bp, r.sp, r.ds, r.es);
			fflush(stderr);
		}
	}
	if (g_watchWrtAddr == 0xFFFFFFFFu)
		return;
	if (a < g_watchWrtAddr || a >= g_watchWrtAddr + g_watchWrtSize)
		return;
	g_watchWrtHits++;
	const uint32_t i = g_watchWrtRingN % WWATCH_RING;
	g_watchWrtRingN++;
	WWatchHit &h = g_watchWrtRing[i];
	h.n = g_watchWrtHits; h.addr = a; h.size = size; h.v = v;
	h.cs = r.cs; h.ip = (uint16_t)ip; h.ds = r.ds; h.es = r.es; h.si = r.si; h.di = r.di;
	h.bp = r.bp; h.ax = r.ax; h.cx = r.cx; h.dx = r.dx; h.sp = r.sp;
	const uint32_t cla = ((uint32_t)r.cs << 4) + (uint16_t)ip;
	for (int k = 0; k < 6; k++) h.op[k] = readMem8(cla + k);
	// Print every hit for the first 250 (cheap post-mortem in the log itself).
	if (g_watchWrtHits <= 250) {
		fprintf(stderr, "STJR86 wwatch#%u: write%d %05X = %08X from %04X:%04X [%02X %02X %02X %02X %02X %02X] (AX=%04X BX=%04X CX=%04X DX=%04X SI=%04X DI=%04X BP=%04X DS=%04X ES=%04X)\n",
			g_watchWrtHits, size, a, v, r.cs, (uint16_t)ip,
			h.op[0], h.op[1], h.op[2], h.op[3], h.op[4], h.op[5],
			r.ax, r.bx, r.cx, r.dx, r.si, r.di, r.bp, r.ds, r.es);
		if ((g_watchWrtHits & 7) == 0)
			fflush(stderr);
	}
}

void Stjr86Cpu::writeMem8(uint32_t addr, uint8_t v) {
	logWatchWrite(addr, 1, v);
	if (g_logWrites) g_writes.push_back(std::make_tuple(addr & 0xFFFFFu, 1, (uint32_t)v, r.cs, (uint16_t)ip));
	_mem[emsXlat(addr & 0xFFFFFu)] = v;
}
void Stjr86Cpu::writeMem16(uint32_t addr, uint16_t v) {
	logWatchWrite(addr, 2, v);
	if (g_logWrites) g_writes.push_back(std::make_tuple(addr & 0xFFFFFu, 2, (uint32_t)v, r.cs, (uint16_t)ip));
	addr &= 0xFFFFF;
	if ((addr & 0xFFFu) != 0xFFFu) {
		uint32_t a = emsXlat(addr);
		_mem[a] = (uint8)v;
		_mem[a + 1] = (uint8)(v >> 8);
		return;
	}
	_mem[emsXlat(addr)] = (uint8)v;
	_mem[emsXlat((addr + 1) & 0xFFFFFu)] = (uint8)(v >> 8);
}
void Stjr86Cpu::writeMem32(uint32_t addr, uint32_t v) {
	writeMem16(addr, (uint16)v);
	writeMem16(addr + 2, (uint16)(v >> 16));
}

uint8_t Stjr86Cpu::inPort8(uint16_t port) {
	g_portReads++;
	if (portHook) return portHook(port, 0, false, *this);
	return 0;
}
uint16_t Stjr86Cpu::inPort16(uint16_t port) {
	g_portReads++;
	if (portHook) {
		uint16_t lo = portHook(port, 0, false, *this);
		uint16_t hi = portHook((uint16_t)(port + 1), 0, false, *this);
		return (uint16_t)(lo | (hi << 8));
	}
	return 0;
}
void Stjr86Cpu::outPort8(uint16_t port, uint8_t v) {
	if (portHook) portHook(port, v, true, *this);
}
void Stjr86Cpu::outPort16(uint16_t port, uint16_t v) {
	if (portHook) { portHook(port, (uint8)v, true, *this); portHook(port, (uint8)(v >> 8), true, *this); }
}

uint8_t Stjr86Cpu::fetch8() { uint8_t v = readMem8(segOff(r.cs, ip)); ip++; return v; }
uint16_t Stjr86Cpu::fetch16() { uint16_t lo = fetch8(); uint16_t hi = fetch8(); return lo | (hi << 8); }
uint32_t Stjr86Cpu::fetch32() { uint16_t lo = fetch16(); uint16_t hi = fetch16(); return lo | ((uint32)hi << 16); }

void Stjr86Cpu::logUnsupported(uint32_t ipAddr, uint8_t op) {
	unsupportedCount++;
	if (unsupportedCount <= 64) {
		debug("STJR86: unsupported opcode 0x%02X at CS:%04X", op, ipAddr);
	}
}

int Stjr86Cpu::popcount8(uint8 v) { int c = 0; while (v) { c += v & 1; v >>= 1; } return c; }
int Stjr86Cpu::popcount16(uint16 v) { int c = 0; while (v) { c += v & 1; v >>= 1; } return c; }

void Stjr86Cpu::setZS8(uint8 v) {
	setFlag(fZF, v == 0);
	setFlag(fSF, v & 0x80);
	setFlag(fPF, (popcount8(v) & 1) == 0);
}
void Stjr86Cpu::setZS16(uint16 v) {
	setFlag(fZF, v == 0);
	setFlag(fSF, v & 0x8000);
	setFlag(fPF, parity8((uint8)(v & 0xFF)));  // PF = parity of the LOW BYTE only (8086)
}

// ---- ALU (set CF/OF/AF/ZF/SF/PF) ----
void Stjr86Cpu::add8(uint8 a, uint8 b, uint8 &res) {
	uint32 s = (uint32)a + (uint32)b;
	setFlag(fCF, s > 0xFF);
	res = (uint8)s;
	setFlag(fOF, (~(uint8)(a ^ b) & (a ^ res) & 0x80) != 0);
	setFlag(fAF, (((a ^ b) ^ res) & 0x10) != 0);
	setZS8(res);
}
void Stjr86Cpu::sub8(uint8 a, uint8 b, uint8 &res) {
	uint32 s = (uint32)a - (uint32)b;
	setFlag(fCF, s > 0xFF);
	res = (uint8)s;
	setFlag(fOF, (((a ^ b) & (a ^ res)) & 0x80) != 0);
	setFlag(fAF, (((a ^ b) ^ res) & 0x10) != 0);
	setZS8(res);
}
void Stjr86Cpu::adc8(uint8 a, uint8 b, uint8 &res) {
	uint32 s = (uint32)a + (uint32)b + (cf() ? 1 : 0);
	setFlag(fCF, s > 0xFF);
	res = (uint8)s;
	setFlag(fOF, ((a ^ b) & (a ^ res) & 0x80) != 0);
	setFlag(fAF, (((a ^ b) ^ res) & 0x10) != 0);
	setZS8(res);
}
void Stjr86Cpu::sbb8(uint8 a, uint8 b, uint8 &res) {
	uint32 s = (uint32)a - (uint32)b - (cf() ? 1 : 0);
	setFlag(fCF, s > 0xFF);
	res = (uint8)s;
	setFlag(fOF, (((a ^ b) & (a ^ res)) & 0x80) != 0);
	setFlag(fAF, (((a ^ b) ^ res) & 0x10) != 0);
	setZS8(res);
}
void Stjr86Cpu::neg8(uint8 &v) {
	uint8 res = (uint8)(0 - v);
	setFlag(fCF, res != 0);
	setFlag(fOF, v == 0x80);
	setFlag(fAF, ((0 ^ v ^ res) & 0x10) != 0);
	setZS8(res);
	v = res;
}
void Stjr86Cpu::neg16(uint16 &v) {
	uint16 res = (uint16)(0 - v);
	setFlag(fCF, res != 0);
	setFlag(fOF, v == 0x8000);
	setFlag(fAF, ((0 ^ v ^ res) & 0x10) != 0);
	setZS16(res);
	v = res;
}


// ---- DOSBox-exact INC/DEC: CF preserved, OF from the RESULT,
//      AF = (res & 0x0f) == 0 (INC) / == 0x0f (DEC) --------------------------
void Stjr86Cpu::inc8(uint8 &v)  { uint8 res = (uint8)(v + 1); setFlag(fOF, res == 0x80); setFlag(fAF, (res & 0x0f) == 0);    setZS8(res);  v = res; }
void Stjr86Cpu::dec8(uint8 &v)  { uint8 res = (uint8)(v - 1); setFlag(fOF, res == 0x7F); setFlag(fAF, (res & 0x0f) == 0x0f); setZS8(res);  v = res; }
void Stjr86Cpu::inc16(uint16 &v){ uint16 res = (uint16)(v + 1); setFlag(fOF, res == 0x8000); setFlag(fAF, (res & 0x0f) == 0);    setZS16(res); v = res; }
void Stjr86Cpu::dec16(uint16 &v){ uint16 res = (uint16)(v - 1); setFlag(fOF, res == 0x7FFF); setFlag(fAF, (res & 0x0f) == 0x0f); setZS16(res); v = res; }

// ---- DOSBox-exact GRP2 (shift/rotate) semantics --------------------------
// kind: 0=ROL 1=ROR 2=RCL 3=RCR 4/6=SHL 5=SHR 7=SAR  (DOSBox GRP2B/GRP2W)
// op2 is already count & 0x1f, as core_normal/prefix_none.h passes it.
void Stjr86Cpu::grp2_8(uint8 &v, uint8 op2, int kind) {
	switch (kind) {
	case 0: // ROLB
		if (!(op2 & 0x7)) {
			if (op2 & 0x18) { setFlag(fCF, v & 1); setFlag(fOF, (v & 1) ^ (v >> 7)); }
			return;
		}
		{ uint8 n = op2 & 0x7; uint8 res = (uint8)((v << n) | (v >> (8 - n)));
		  v = res; setFlag(fCF, res & 1); setFlag(fOF, (res & 1) ^ (res >> 7)); }
		return;
	case 1: // RORB
		if (!(op2 & 0x7)) {
			if (op2 & 0x18) { setFlag(fCF, v >> 7); setFlag(fOF, (v >> 7) ^ ((v >> 6) & 1)); }
			return;
		}
		{ uint8 n = op2 & 0x7; uint8 res = (uint8)((v >> n) | (v << (8 - n)));
		  v = res; setFlag(fCF, res & 0x80); setFlag(fOF, (res ^ (res << 1)) & 0x80); }
		return;
	case 2: // RCLB
		if (!(op2 % 9)) return;
		{ uint8 n = op2 % 9; uint8 cfIn = (uint8)(cf() ? 1 : 0); uint8 orig = v;
		  uint8 res = (uint8)((orig << n) | (cfIn << (n - 1)) | (orig >> (9 - n)));
		  v = res;
		  uint8 ncf = (uint8)((orig >> (8 - n)) & 1);   // CF comes from the ORIGINAL
		  setFlag(fCF, ncf); setFlag(fOF, ncf ^ (res >> 7)); }
		return;
	case 3: // RCRB
		if (!(op2 % 9)) return;
		{ uint8 n = op2 % 9; uint8 cfIn = (uint8)(cf() ? 1 : 0);
		  uint8 orig = v;
		  uint8 res = (uint8)((orig >> n) | (cfIn << (8 - n)) | (orig << (9 - n)));
		  v = res;
		  setFlag(fCF, (orig >> (n - 1)) & 1); setFlag(fOF, (res ^ (res << 1)) & 0x80); }
		return;
	case 4: case 6: // SHLB
		if (!op2) return;
		{ uint8 orig = v; uint8 res = (uint8)(v << op2);
		  v = res;
		  setFlag(fCF, op2 > 8 ? 0 : ((orig >> (8 - op2)) & 1));
		  setFlag(fOF, (res ^ orig) & 0x80);
		  setFlag(fAF, (op2 & 0x1f) != 0); setZS8(res); }
		return;
	case 5: // SHRB
		if (!op2) return;
		{ uint8 orig = v; uint8 res = (uint8)((uint32_t)v >> op2);
		  v = res;
		  setFlag(fCF, (orig >> (op2 - 1)) & 1);
		  // DOSBox FillFlags() case t_SHRb uses "orig >= 0x80" (not ">"), so a value of
		  // exactly 0x80 shifted right by 1 leaves OF set.
		  setFlag(fOF, op2 == 1 ? (orig >= 0x80) : 0);
		  setFlag(fAF, (op2 & 0x1f) != 0); setZS8(res); }
		return;
	default: // SARB
		if (!op2) return;
		{ uint8 orig = v; int8 sv = (int8)v; uint8 res = (uint8)(sv >> (op2 > 7 ? 7 : op2));
		  v = res;
		  setFlag(fCF, (int8)((int8)orig >> ((op2 - 1) > 7 ? 7 : (op2 - 1))) & 1);
		  setFlag(fOF, 0);
		  setFlag(fAF, (op2 & 0x1f) != 0); setZS8(res); }
		return;
	}
}

void Stjr86Cpu::grp2_16(uint16 &v, uint8 op2, int kind) {
	switch (kind) {
	case 0: // ROLW
		if (!(op2 & 0xf)) {
			if (op2 & 0x10) { setFlag(fCF, v & 1); setFlag(fOF, (v & 1) ^ (v >> 15)); }
			return;
		}
		{ uint8 n = op2 & 0xf; uint16 res = (uint16)((v << n) | (v >> (16 - n)));
		  v = res; setFlag(fCF, res & 1); setFlag(fOF, (res & 1) ^ (res >> 15)); }
		return;
	case 1: // RORW
		if (!(op2 & 0xf)) {
			if (op2 & 0x10) { setFlag(fCF, v >> 15); setFlag(fOF, (v >> 15) ^ ((v >> 14) & 1)); }
			return;
		}
		{ uint8 n = op2 & 0xf; uint16 res = (uint16)((v >> n) | (v << (16 - n)));
		  v = res; setFlag(fCF, res & 0x8000); setFlag(fOF, (res ^ (res << 1)) & 0x8000); }
		return;
	case 2: // RCLW
		if (!(op2 % 17)) return;
		{ uint8 n = op2 % 17; uint16 cfIn = (uint16)(cf() ? 1 : 0); uint16 orig = v;
		  uint16 res = (uint16)((orig << n) | (cfIn << (n - 1)) | (orig >> (17 - n)));
		  v = res;
		  uint16 ncf = (uint16)((orig >> (16 - n)) & 1);  // CF comes from the ORIGINAL
		  setFlag(fCF, ncf); setFlag(fOF, ncf ^ (res >> 15)); }
		return;
	case 3: // RCRW
		if (!(op2 % 17)) return;
		{ uint8 n = op2 % 17; uint16 cfIn = (uint16)(cf() ? 1 : 0);
		  uint16 orig = v;
		  uint16 res = (uint16)((orig >> n) | (cfIn << (16 - n)) | (orig << (17 - n)));
		  v = res;
		  setFlag(fCF, (orig >> (n - 1)) & 1); setFlag(fOF, (res ^ (res << 1)) & 0x8000); }
		return;
	case 4: case 6: // SHLW
		if (!op2) return;
		{ uint16 orig = v; uint16 res = (uint16)((uint32_t)v << op2);
		  v = res;
		  setFlag(fCF, op2 > 16 ? 0 : ((orig >> (16 - op2)) & 1));
		  setFlag(fOF, (res ^ orig) & 0x8000);
		  setFlag(fAF, (op2 & 0x1f) != 0); setZS16(res); }
		return;
	case 5: // SHRW
		if (!op2) return;
		{ uint16 orig = v; uint16 res = (uint16)((uint32_t)v >> op2);
		  v = res;
		  setFlag(fCF, (orig >> (op2 - 1)) & 1);
		  // DOSBox FillFlags() case t_SHRw: OF = (orig >= 0x8000) when count == 1.
		  setFlag(fOF, op2 == 1 ? (orig >= 0x8000) : 0);
		  setFlag(fAF, (op2 & 0x1f) != 0); setZS16(res); }
		return;
	default: // SARW
		if (!op2) return;
		{ uint16 orig = v; int16 sv = (int16)v; uint16 res = (uint16)(sv >> (op2 > 15 ? 15 : op2));
		  v = res;
		  setFlag(fCF, (int16)((int16)orig >> ((op2 - 1) > 15 ? 15 : (op2 - 1))) & 1);
		  setFlag(fOF, 0);
		  setFlag(fAF, (op2 & 0x1f) != 0); setZS16(res); }
		return;
	}
}

void Stjr86Cpu::shift8(uint8 &v, int n, bool left, bool useCF) {
	if (n == 0) return;
	if (n == 1) {
		uint8 cin = (useCF && cf()) ? 1 : 0;
		if (left) { uint8 out = v & 0x80; v = (uint8)((v << 1) | cin); setFlag(fCF, out); }
		else { uint8 out = v & 1; v = (uint8)((v >> 1) | (uint8)(cin << 7)); setFlag(fCF, out); }
	} else if (left) { uint8 out = (v >> (8 - n)) & 1; v = (uint8)(v << n); setFlag(fCF, out); }
	else { uint8 out = (v >> (n - 1)) & 1; v = (uint8)(v >> n); setFlag(fCF, out); }
	setZS8(v);
}
void Stjr86Cpu::shift16(uint16 &v, int n, bool left, bool useCF) {
	if (n == 0) return;
	if (n == 1) {
		uint16 cin = (useCF && cf()) ? 1 : 0;
		if (left) { uint16 out = v & 0x8000; v = (uint16)((v << 1) | cin); setFlag(fCF, out); }
		else { uint16 out = v & 1; v = (uint16)((v >> 1) | (uint16)(cin << 15)); setFlag(fCF, out); }
	} else if (left) { uint16 out = (v >> (16 - n)) & 1; v = (uint16)(v << n); setFlag(fCF, out); }
	else { uint16 out = (v >> (n - 1)) & 1; v = (uint16)(v >> n); setFlag(fCF, out); }
	setZS16(v);
}
void Stjr86Cpu::rotate8(uint8 &v, int n, bool left, bool throughCF) {
	n &= 7;
	if (n == 0) return;
	if (left) {
		for (int i = 0; i < n; i++) { uint8 out = v & 0x80; uint8 cin = throughCF ? (cf() ? 1 : 0) : (uint8)(v >> 7); v = (uint8)((v << 1) | cin); setFlag(fCF, out); }
	} else {
		for (int i = 0; i < n; i++) { uint8 out = v & 1; uint8 cin = throughCF ? (cf() ? 0x80 : 0) : (uint8)(v & 0x80); v = (uint8)((v >> 1) | cin); setFlag(fCF, out); }
	}
	setZS8(v);
}
void Stjr86Cpu::rotate16(uint16 &v, int n, bool left, bool throughCF) {
	n &= 15;
	if (n == 0) return;
	if (left) {
		for (int i = 0; i < n; i++) { uint16 out = v & 0x8000; uint16 cin = throughCF ? (cf() ? 1 : 0) : (uint16)(v >> 15); v = (uint16)((v << 1) | cin); setFlag(fCF, out); }
	} else {
		for (int i = 0; i < n; i++) { uint16 out = v & 1; uint16 cin = throughCF ? (cf() ? 0x8000 : 0) : (uint16)(v & 0x8000); v = (uint16)((v >> 1) | cin); setFlag(fCF, out); }
	}
	setZS16(v);
}

uint16_t *Stjr86Cpu::regPtr16(uint8 idx) {
	switch (idx & 7) {
	case 0: return (uint16_t *)&r.ax;
	case 1: return (uint16_t *)&r.cx;
	case 2: return (uint16_t *)&r.dx;
	case 3: return (uint16_t *)&r.bx;
	case 4: return (uint16_t *)&r.sp;
	case 5: return (uint16_t *)&r.bp;
	case 6: return (uint16_t *)&r.si;
	case 7: return (uint16_t *)&r.di;
	}
	return (uint16_t *)&r.ax;
}
// 8-bit register encoding (differs from the 16-bit one!):
//   000 AL  001 CL  010 DL  011 BL  100 AH  101 CH  110 DH  111 BH
uint8_t *Stjr86Cpu::regLo8(uint8 idx) {
	switch (idx & 7) {
	case 0: return (uint8_t *)&r.ax;
	case 1: return (uint8_t *)&r.cx;
	case 2: return (uint8_t *)&r.dx;
	case 3: return (uint8_t *)&r.bx;
	case 4: return (uint8_t *)&r.ax + 1;   // AH
	case 5: return (uint8_t *)&r.cx + 1;   // CH
	case 6: return (uint8_t *)&r.dx + 1;   // DH
	case 7: return (uint8_t *)&r.bx + 1;   // BH
	}
	return (uint8_t *)&r.ax;
}
uint8_t *Stjr86Cpu::regHi8(uint8 idx) {
	// Only the four "high" bytes exist; index 0..3 = AH CH DH BH.
	switch (idx & 3) {
	case 0: return (uint8_t *)&r.ax + 1;
	case 1: return (uint8_t *)&r.cx + 1;
	case 2: return (uint8_t *)&r.dx + 1;
	case 3: return (uint8_t *)&r.bx + 1;
	}
	return (uint8_t *)&r.ax + 1;
}

// ===================================================================
// ModR/M decode (16-bit). Returns true; fills rmField, regField, and if
// the r/m is memory, memOff (linear) + segOverride. rmIsReg = (mod==3).
// ===================================================================
bool Stjr86Cpu::decodeModRM(uint8 &rmField, uint8 &regField, bool &rmIsReg, uint32_t &memOff, uint16_t &segOverride) {
	uint8 modrm = fetch8();
	rmField = modrm & 7;
	regField = (modrm >> 3) & 7;
	uint8 mod = (modrm >> 6) & 3;
	segOverride = r.ds;
	if (mod == 3) { rmIsReg = true; memOff = 0; rmOffset16 = 0; return true; }
	rmIsReg = false;
	// Special: mod=0, rm=6 -> [disp16] direct address (no base register).
	if (mod == 0 && rmField == 6) {
		int16_t disp = (int16_t)fetch16();
		rmOffset16 = (uint16_t)disp;
		// A segment override applies here too.  TrekJR's startup does
		// 36 89 26 F8 32 = MOV SS:[32F8],SP while DS is the PSP, so ignoring the
		// 36 prefix stores into the PSP instead of the stack segment.
		if (curSegOv) segOverride = segById(curSegOvId);
		memOff = segOff(segOverride, (uint32_t)(uint16_t)disp);
		return true;
	}
	// 8086 ModR/M base+index encoding (same for mod=0/1/2, except the
	// special mod=0/rm=6 case above):
	//   0=[BX+SI] 1=[BX+DI] 2=[BP+SI] 3=[BP+DI] 4=[SI] 5=[DI] 6=[BP] 7=[BX]
	// BP-based (rm=2,3 and rm=6) default to the SS segment.
	uint32_t base = 0;
	bool bpBased = false;
	switch (rmField) {
	case 0: base = (uint32_t)r.bx + (uint32_t)r.si; break;
	case 1: base = (uint32_t)r.bx + (uint32_t)r.di; break;
	case 2: base = (uint32_t)r.bp + (uint32_t)r.si; bpBased = true; break;
	case 3: base = (uint32_t)r.bp + (uint32_t)r.di; bpBased = true; break;
	case 4: base = (uint32_t)r.si; break;
	case 5: base = (uint32_t)r.di; break;
	case 6: base = (uint32_t)r.bp; bpBased = true; break;
	case 7: base = (uint32_t)r.bx; break;
	}
	if (bpBased) segOverride = r.ss;
	if (curSegOv) segOverride = segById(curSegOvId);
	// Displacement: mod=1 -> disp8, mod=2 -> disp16, mod=0 -> none.
	int32_t disp = 0;
	if (mod == 1) disp = (int8_t)fetch8();
	else if (mod == 2) disp = (int16_t)fetch16();
rmOffset16 = (uint16_t)(base + (uint32_t)disp);
	memOff = segOff(segOverride, base + (uint32_t)disp);
	return true;
}

bool Stjr86Cpu::condTaken(uint8 cc) const {
	switch (cc) {
	case 0: return of();
	case 1: return !of();
	case 2: return cf();
	case 3: return !cf();
	case 4: return zf();
	case 5: return !zf();
	case 6: return cf() || zf();
	case 7: return !cf() && !zf();
	case 8: return sf();
	case 9: return !sf();
	case 10: return pf();
	case 11: return !pf();
	case 12: return sf() != of();
	case 13: return sf() == of();
	case 14: return zf() || (sf() != of());
	case 15: return !zf() && (sf() == of());
	}
	return false;
}

void Stjr86Cpu::doInterrupt(uint8 vec) {
	r.sp -= 2; writeSeg16(r.ss, r.sp, flags);
	r.sp -= 2; writeSeg16(r.ss, r.sp, r.cs);
	r.sp -= 2; writeSeg16(r.ss, r.sp, (uint16)ip);
	flags &= ~fTF;
	flags &= ~fIF;            // DOSBox: INT n / hardware interrupts clear IF and TF
	if (interruptHook && interruptHook(vec, *this)) {
		return;
	}
	ip = ivtOffset(vec);
	r.cs = ivtSegment(vec);
}

void Stjr86Cpu::run(uint64_t maxSteps) {
	uint64_t n = 0;
	while (!halted && n < maxSteps) {
		if (!step()) break;
		n++;
	}
}

// ===================================================================
// step() — fetch + dispatch. Handles the F2/F3 (REP/REPE/REPNE) and
// segment-override (2E/3E/26/36) prefixes by re-dispatching.
// ===================================================================
bool Stjr86Cpu::step() {
	if (halted) return false;
	if (stepHook) stepHook(*this);
	if (g_imgWatch) g_execPage[segOff(r.cs, ip) >> 12] = 1;   // STJR86_IMGWATCH code map
	// Consume prefixes.
	bool repNE = false;
	bool hasRep = false;
	bool segOv = false;
	bool has66 = false; // operand-size override (32-bit ops)
	uint8 segOvId = 0;
	for (;;) {
		uint32_t peek = segOff(r.cs, ip);
		uint8 b = readMem8(peek);
		if (b == 0xF2) { repNE = true; hasRep = true; ip++; continue; }
		if (b == 0xF3) { hasRep = true; ip++; continue; }
		if (b == 0x66) { has66 = true; ip++; continue; }
		if (b == 0x26) { segOv = true; segOvId = 0; ip++; continue; } // ES
		if (b == 0x36) { segOv = true; segOvId = 1; ip++; continue; } // SS
		if (b == 0x3E) { segOv = true; segOvId = 2; ip++; continue; } // DS
		if (b == 0xF0) { ip++; continue; } // LOCK prefix: executed as a plain op
		if (b == 0x2E) { segOv = true; segOvId = 3; ip++; continue; } // CS
		if (b == 0x64) { segOv = true; segOvId = 4; ip++; continue; } // FS (386+)
		if (b == 0x65) { segOv = true; segOvId = 5; ip++; continue; } // GS (386+)
		if (b == 0x67) { ip++; continue; }   // address-size override: ignored on 8086/286
		break;
	}
	curSegOv = segOv;
	curSegOvId = segOvId;
	// String ops: A4 MOVSB, A5 MOVSW, A6 CMPSB, A7 CMPSW, AA STOSB, AB STOSW,
	// AC LODSB, AD LODSW, AE SCASB, AF SCASW.
	// With REP/REPNE, loop CX times (or until ZF for REPNE/REPE).
	if (hasRep) {
		uint32_t peek = segOff(r.cs, ip);
		uint8 sOp = readMem8(peek);
		bool isStr = (sOp >= 0xA4 && sOp <= 0xA7) || sOp == 0xAA || sOp == 0xAB ||
		             sOp == 0xAC || sOp == 0xAD || sOp == 0xAE || sOp == 0xAF ||
		             (sOp >= 0x6C && sOp <= 0x6F); // REP INSB/INSW/OUTSB/OUTSW (186+)
		if (isStr) {
			ip++; // consume the string opcode (once, before the loop)
			bool done = false;
			while (r.cx != 0 && !done && !halted) {
				execOpcode(sOp, segOvId, false);
				cycles++;
				r.cx--;
				// Only CMPS (A6/A7) and SCAS (AE/AF) affect flags: REPE/REPZ stops
				// when ZF becomes 0, REPNE/REPNZ stops when ZF becomes 1.  MOVS/STOS/
				// LODS leave the flags alone, so they always run the full CX count.
				const bool cmpOrSca = (sOp == 0xA6 || sOp == 0xA7 || sOp == 0xAE || sOp == 0xAF);
				if (cmpOrSca) {
					if (repNE) { if (zf()) done = true; }
					else { if (!zf()) done = true; }
				}
			}
			return true;
		}
	}
	uint8 op = fetch8();
	bool ok = execOpcode(op, segOvId, has66);
	if (ok) cycles++;
	return ok;
}

// ===================================================================
// execOpcode — main decoder/executor.
// ===================================================================
bool Stjr86Cpu::execOpcode(uint8 op, uint8 segOvId, bool has66) {
	// DEBUG
	if (op == 0x49) {
		// This should be DEC CX
		// Check if has66 is set
	}
	// DEBUG: track opcode 33
	if (op == 0x33) {
		// This is XOR r/m16, r16
		// Check if we're in the ALU group 1 handler
	}
	// ---- 66 prefix: 32-bit operand size override ----
	if (has66) {
		sync16To32();
		uint32_t oldIp = ip;
		bool ok66 = execOpcode66(op, segOvId);
		sync32To16();
		if (!ok66) { ip = oldIp; logUnsupported(segOff(r.cs, ip), op); }
		return ok66;
	}
	(void)segOvId;
	uint8 rmF, regF;
	bool rmIsReg;
	uint32_t memOff;
	uint16_t segOv;

	// Helper: read/write an 8/16 operand that is either a register (rmIsReg)
	// or memory. `rmF` is the register index if rmIsReg.
	auto rm8  = [&]() -> uint8 { return rmIsReg ? *regLo8(rmF) : readMem8(memOff); };
	auto setRm8 = [&](uint8 v) { if (rmIsReg) *regLo8(rmF) = v; else writeMem8(memOff, v); };
	auto rm16 = [&]() -> uint16 { return rmIsReg ? *regPtr16(rmF) : readMem16(memOff); };
	auto setRm16 = [&](uint16 v) { if (rmIsReg) *regPtr16(rmF) = v; else writeMem16(memOff, v); };

	// ---------- ALU group 0: AL/AX, imm8/imm16  (04,05,0C,0D,14,15,1C,1D,24,25,2C,2D,34,35,3C,3D) ----------
	// These are the immediate forms with NO ModR/M byte. AL,imm8 = even (04,0C,14,1C,24,2C,34,3C),
	// AX,imm16 = odd (05,0D,15,1D,25,2D,35,3D).
		static const uint8_t isImmAlu[0x40] = {
	// 0,0,0,0,1,1,0,0 repeated: immediate ALU = bit2 set, bit3 clear
	0,0,0,0,1,1,0,0, 0,0,0,0,1,1,0,0, 0,0,0,0,1,1,0,0, 0,0,0,0,1,1,0,0,
	0,0,0,0,1,1,0,0, 0,0,0,0,1,1,0,0, 0,0,0,0,1,1,0,0, 0,0,0,0,1,1,0,0,
};
	if (op < 0x40 && isImmAlu[op]) { // the 16 immediate-ALU opcodes (AL/AX,imm)
		uint8 aluOp = (op >> 3) & 7;
		bool is8 = (op & 1) == 0; // even = AL,imm8 ; odd = AX,imm16
		if (is8) {
			uint8 imm = fetch8();
			uint8 a = (uint8)r.ax, res = 0;
			switch (aluOp) {
			case 0: add8(a, imm, res); break;
			case 1: res = a | imm; setFlag(fCF,0);setFlag(fOF,0);setFlag(fAF,0); setZS8(res); break;
			case 2: adc8(a, imm, res); break;
			case 3: sbb8(a, imm, res); break;
			case 4: res = a & imm; setFlag(fCF,0);setFlag(fOF,0);setFlag(fAF,0); setZS8(res); break;
			case 5: sub8(a, imm, res); break;
			case 6: res = a ^ imm; setFlag(fCF,0);setFlag(fOF,0);setFlag(fAF,0); setZS8(res); break;
			case 7: { uint8 t=0; sub8(a, imm, t); } break; // CMP: flags only
			}
			if (aluOp != 7) r.ax = (uint16)((r.ax & 0xFF00) | res);
		} else {
			uint16 imm = fetch16();
			uint16 a = r.ax, res = 0;
			switch (aluOp) {
			case 0: { uint32 s=(uint32)a+(uint32)imm; setFlag(fCF,s>0xFFFF); res=(uint16)s; setFlag(fOF,((~(uint16)(a^imm))&(a^res)&0x8000)!=0); setFlag(fAF,(((a^imm)^res)&0x10)!=0); setZS16(res);} break;
			case 1: res=a|imm; setFlag(fCF,0);setFlag(fOF,0);setFlag(fAF,0); setZS16(res); break;
			case 2: { uint32 s=(uint32)a+(uint32)imm+(cf()?1:0); setFlag(fCF,s>0xFFFF); res=(uint16)s; setFlag(fOF,((~(uint16)(a^imm))&(a^res)&0x8000)!=0); setFlag(fAF,(((a^imm)^res)&0x10)!=0); setZS16(res);} break;
			case 3: { uint32 s=(uint32)a-(uint32)imm-(cf()?1:0); setFlag(fCF,s>0xFFFF); res=(uint16)s; setFlag(fOF,((a^imm)&(a^res)&0x8000)!=0); setFlag(fAF,(((a^imm)^res)&0x10)!=0); setZS16(res);} break;
			case 4: res=a&imm; setFlag(fCF,0);setFlag(fOF,0);setFlag(fAF,0); setZS16(res); break;
			case 5: { uint32 s=(uint32)a-(uint32)imm; setFlag(fCF,s>0xFFFF); res=(uint16)s; setFlag(fOF,((a^imm)&(a^res)&0x8000)!=0); setFlag(fAF,(((a^imm)^res)&0x10)!=0); setZS16(res);} break;
			case 6: res=a^imm; setFlag(fCF,0);setFlag(fOF,0);setFlag(fAF,0); setZS16(res); break;
			case 7: { uint32 s=(uint32)a-(uint32)imm; setFlag(fCF,s>0xFFFF); uint16 t=(uint16)s; setFlag(fOF,((a^imm)&(a^t)&0x8000)!=0); setFlag(fAF,(((a^imm)^t)&0x10)!=0); setZS16(t); } break; // CMP: flags only
			}
			if (aluOp != 7) r.ax = res;
		}
		return true;
	}

	// ---------- TEST AL/AX, imm (A8 8-bit, A9 16-bit) ----------
	if (op == 0xA8 || op == 0xA9) {
		bool is8 = (op == 0xA8);
		if (is8) {
			uint8 imm = fetch8();
			uint8 t = (uint8)r.ax & imm;
			// DOSBox: TEST AL,Ib uses lflags.type=t_ANDb, so the materialised flags are the
			// AND rules -- AF is cleared (the eager CPU_SetAF() is overwritten by FillFlags).
			setFlag(fCF,0); setFlag(fOF,0); setFlag(fAF,0);
			setZS8(t);
		} else {
			uint16 imm = fetch16();
			uint16 t = r.ax & imm;
			setFlag(fCF,0); setFlag(fOF,0); setFlag(fAF,0);
			setZS16(t);
		}
		return true;
	}

	// ---------- PUSH seg (06,0E,16,1E) / POP seg (07,17,1F; 0F=POP CS 8086) ----------
	if (op == 0x06) { r.sp -= 2; writeSeg16(r.ss, r.sp, r.es); return true; }
	if (op == 0x0E) { r.sp -= 2; writeSeg16(r.ss, r.sp, r.cs); return true; }
	if (op == 0x16) { r.sp -= 2; writeSeg16(r.ss, r.sp, r.ss); return true; }
	if (op == 0x1E) { r.sp -= 2; writeSeg16(r.ss, r.sp, r.ds); return true; }
	if (op == 0x07) { r.es = readSeg16(r.ss, r.sp); r.sp += 2; return true; }
	if (op == 0x17) { r.ss = readSeg16(r.ss, r.sp); r.sp += 2; return true; }
	if (op == 0x1F) { r.ds = readSeg16(r.ss, r.sp); r.sp += 2; return true; }

	// ---------- BCD adjust: DAA(27) DAS(2F) AAA(37) AAS(3F) — DOSBox semantics ----- 
	if (op == 0x27 || op == 0x2F) {
		uint8 al = (uint8)(r.ax & 0xFF);
		bool das = (op == 0x2F);
		uint8 osigned = al & 0x80;
		bool cf = (flags & fCF) != 0, af = (flags & fAF) != 0;
		if (((al & 0x0F) > 9) || af) {
			if (al > 0x99 || cf) { al = (uint8)(al + 0x60); setFlag(fCF, true); }
			else setFlag(fCF, das ? (al <= 5) : false);
			al = das ? (uint8)(al - 6) : (uint8)(al + 6);
			setFlag(fAF, true);
		} else {
			if (al > 0x99 || cf) { al = (uint8)(al + 0x60); setFlag(fCF, true); }
			else setFlag(fCF, false);
			setFlag(fAF, false);
		}
		if (das) setFlag(fOF, osigned && ((al & 0x80) == 0));
		setFlag(fSF, (al & 0x80) != 0);
		setFlag(fZF, al == 0);
		setFlag(fPF, parity8(al));
		r.ax = (uint16)((r.ax & 0xFF00) | al);
		return true;
	}
	if (op == 0x37 || op == 0x3F) {
		uint8 al = (uint8)(r.ax & 0xFF);
		bool aas = (op == 0x3F);
		bool af = (flags & fAF) != 0;
		if (!aas) setFlag(fSF, al >= 0x7A && al <= 0xF9);
		if ((al & 0x0F) > 9) {
			if (aas) { setFlag(fSF, al > 0x85); r.ax = (uint16)(r.ax - 0x106); }
			else { setFlag(fOF, (al & 0xF0) == 0x70); r.ax = (uint16)(r.ax + 0x106); }
			setFlag(fCF, true); setFlag(fAF, true);
			if (!aas) setFlag(fZF, ((uint8)(r.ax & 0xFF)) == 0);
		} else if (af) {
			if (aas) {
				setFlag(fOF, al >= 0x80 && al <= 0x85);
				setFlag(fSF, al < 6 || al > 0x85);
				r.ax = (uint16)(r.ax - 0x106);
			} else {
				setFlag(fOF, false);
				r.ax = (uint16)(r.ax + 0x106);
				setFlag(fZF, false);
			}
			setFlag(fCF, true); setFlag(fAF, true);
		} else {
			setFlag(fOF, false); setFlag(fCF, false); setFlag(fAF, false);
			if (aas) setFlag(fSF, al >= 0x80);
			else setFlag(fZF, al == 0);
		}
		uint8 nal = (uint8)(r.ax & 0xFF);
		if (aas) setFlag(fZF, nal == 0);
		setFlag(fPF, parity8(nal));
		r.ax = (uint16)((r.ax & 0xFF00) | (nal & 0x0F));
		return true;
	}

	// ---------- Two-byte opcodes: 0F xx  (DOSBox core_normal/prefix_0f.h, 16-bit operand size) ----------
	// This MUST be dispatched BEFORE the ALU group below: the ALU range test
	// (op < 0x40) would otherwise swallow 0x0F and run it as the 8086 opcode
	// "OR r/m16,r16". DOSBox keeps 0F in a separate table, so 0F is a two-byte
	// opcode prefix there -- which is the semantics we have to match.
	if (op == 0x0F) {
		uint8 sub = fetch8();
		if (sub >= 0x80 && sub <= 0x8F) {          // Jcc rel16 (JumpCond16_w: no modrm byte!)
			int16 rel = (int16)fetch16();
			if (condTaken(sub - 0x80)) ip = (uint16)(ip + rel);
			return true;
		}
		if (sub >= 0x90 && sub <= 0x9F) {          // SETcc r/m8
			decodeModRM(rmF, regF, rmIsReg, memOff, segOv);
			setRm8(condTaken(sub - 0x90) ? 1 : 0);
			return true;
		}
		if (sub >= 0xC8 && sub <= 0xCF) {          // BSWAP r16: DOSBox's BSWAPW macro is literally "op1 = 0"
			*regPtr16(sub - 0xC8) = 0;
			return true;
		}
		if (sub == 0xA0 || sub == 0xA8) {          // PUSH FS / PUSH GS
			uint16 sp0 = (uint16)(r.sp - 2);
			writeMem16(segOff(r.ss, sp0), sub == 0xA0 ? r.fs : r.gs); r.sp = sp0;
			return true;
		}
		if (sub == 0xA1 || sub == 0xA9) {          // POP FS / POP GS
			if (sub == 0xA1) r.fs = readSeg16(r.ss, r.sp); else r.gs = readSeg16(r.ss, r.sp);
			r.sp = (uint16)(r.sp + 2);
			return true;
		}
		if (sub == 0xAF) {                         // IMUL r16, r/m16 (DIMULW: only CF/OF change)
			decodeModRM(rmF, regF, rmIsReg, memOff, segOv);
			int32 res = (int32)(int16)*regPtr16(regF) * (int32)(int16)rm16();
			*regPtr16(regF) = (uint16)(res & 0xFFFF);
			bool fits = (res > -32768) && (res < 32767);   // DOSBox's exact (asymmetric!) bounds
			setFlag(fCF, !fits); setFlag(fOF, !fits);
			return true;
		}
		if (sub == 0xB6 || sub == 0xBE || sub == 0xB7 || sub == 0xBF) {  // MOVZX/MOVSX (no flags)
			decodeModRM(rmF, regF, rmIsReg, memOff, segOv);
			if (sub == 0xB6) *regPtr16(regF) = rm8();
			else if (sub == 0xBE) *regPtr16(regF) = (uint16)(int16)(int8)rm8();
			else *regPtr16(regF) = rm16();         // 0F B7/BF in 16-bit mode = plain 16-bit move (this fork)
			return true;
		}
		if (sub == 0xB0 || sub == 0xB1) {          // CMPXCHG r/m, r (DOSBox: only ZF changes; always writes r/m)
			decodeModRM(rmF, regF, rmIsReg, memOff, segOv);
			if (sub == 0xB0) {
				uint8 dest = rm8(), acc = (uint8)(r.ax & 0xFF), src = *regLo8(regF);
				if (dest == acc) { setRm8(src); setFlag(fZF, 1); }
				else { setRm8(dest); r.ax = (uint16)((r.ax & 0xFF00) | dest); setFlag(fZF, 0); }
			} else {
				uint16 dest = rm16(), acc = r.ax, src = *regPtr16(regF);
				if (dest == acc) { setRm16(src); setFlag(fZF, 1); }
				else { setRm16(dest); r.ax = dest; setFlag(fZF, 0); }
			}
			return true;
		}
		if (sub == 0xBC || sub == 0xBD) {          // BSF/BSR r16, r/m16 (DOSBox: ZF defined, the rest undefined)
			decodeModRM(rmF, regF, rmIsReg, memOff, segOv);
			uint16 v = rm16();
			setFlag(fCF,0); setFlag(fOF,0); setFlag(fAF,0); setFlag(fSF,0); setFlag(fPF,0);
			if (v == 0) { setFlag(fZF, 1); }
			else {
				uint16 res = 0;
				if (sub == 0xBC) { while (((v >> res) & 1) == 0) res++; }
				else { res = 15; while (((v >> res) & 1) == 0) res--; }
				*regPtr16(regF) = res; setFlag(fZF, 0);
			}
			return true;
		}
		if (sub == 0xBA) {                         // GRP8: BT/BTS/BTR/BTC r/m16, imm8 (only CF changes)
			decodeModRM(rmF, regF, rmIsReg, memOff, segOv);
			uint8 func = regF;
			if (func < 4) { logUnsupported(ip - 2, sub); return false; }
			uint8 cnt = fetch8() & 15;
			uint16 old = rm16(); uint16 mask = (uint16)(1u << cnt);
			setFlag(fCF, (old & mask) != 0);
			if (func == 5) setRm16(old | mask);
			else if (func == 6) setRm16(old & (uint16)~mask);
			else if (func == 7) setRm16(old ^ mask);
			return true;
		}
		if (sub == 0xA3 || sub == 0xAB || sub == 0xB3 || sub == 0xBB) {  // BT/BTS/BTR/BTC r/m16, r16
			decodeModRM(rmF, regF, rmIsReg, memOff, segOv);
			uint16 idx = *regPtr16(regF);
			uint16 mask = (uint16)(1u << (idx & 15));
			if (rmIsReg) {
				uint16 old = rm16();
				setFlag(fCF, (old & mask) != 0);
				if (sub == 0xAB) setRm16(old | mask);
				else if (sub == 0xB3) setRm16(old & (uint16)~mask);
				else if (sub == 0xBB) setRm16(old ^ mask);
			} else {
				// DOSBox memory form is bit-addressed: eaa += ((Bit16s)reg >> 4)*2
				uint32 eaa = (uint32)(memOff + (((int16_t)idx) >> 4) * 2);
				uint16 old = readMem16(eaa);
				setFlag(fCF, (old & mask) != 0);
				if (sub == 0xAB) writeMem16(eaa, old | mask);
				else if (sub == 0xB3) writeMem16(eaa, old & (uint16)~mask);
				else if (sub == 0xBB) writeMem16(eaa, old ^ mask);
			}
			return true;
		}
		if (sub == 0xA4 || sub == 0xA5 || sub == 0xAC || sub == 0xAD) {  // SHLD/SHRD r/m16, r16, imm8/CL
			decodeModRM(rmF, regF, rmIsReg, memOff, segOv);
			uint8 cnt = (sub == 0xA4 || sub == 0xAC) ? fetch8() : (uint8)(r.cx & 0xFF);
			cnt &= 0x1F;
			if (cnt == 0) return true;             // DOSBox: "if (!val) break" -> no write, no flags
			bool left = (sub == 0xA4 || sub == 0xA5);
			uint16 dest = rm16(), src = *regPtr16(regF);
			uint32 var1d = left ? (((uint32)dest << 16) | src) : (((uint32)src << 16) | dest);
			uint32 tempd = left ? (var1d << cnt) : (var1d >> cnt);
			if (cnt > 16) tempd |= left ? ((uint32)src << (cnt - 16)) : ((uint32)src << (32 - cnt));
			uint16 res = (uint16)(left ? (tempd >> 16) : tempd);
			setRm16(res);
			setFlag(fCF, left ? ((var1d >> (32 - cnt)) & 1) : ((var1d >> (cnt - 1)) & 1));
			setFlag(fZF, res == 0);
			setFlag(fSF, (res & 0x8000) != 0);
			setFlag(fPF, parity8((uint8)(res & 0xFF)));
			setFlag(fAF, 0);
			setFlag(fOF, ((res ^ (uint16)(var1d & 0xFFFF)) & 0x8000) != 0);
			return true;
		}
		if (sub == 0xC0 || sub == 0xC1) {          // XADD r/m, r (DOSBox does not touch the flags at all)
			decodeModRM(rmF, regF, rmIsReg, memOff, segOv);
			if (sub == 0xC0) {
				uint8 oldreg = *regLo8(regF), rmv = rm8();
				setRm8((uint8)(rmv + oldreg));
				*regLo8(regF) = rmv;
			} else {
				uint16 oldreg = *regPtr16(regF), rmv = rm16();
				setRm16((uint16)(rmv + oldreg));
				*regPtr16(regF) = rmv;
			}
			return true;
		}
		logUnsupported(ip - 2, sub);
		return false;
	}
	// ---------- ALU group 1: r/m, reg  (00-3F) ----------
	if (op < 0x40) {
		uint8 aluOp = (op >> 3) & 7; // 0=ADD 1=OR 2=ADC 3=SBB 4=AND 5=SUB 6=XOR 7=CMP
		bool is8 = (op & 1) == 0;
		bool regIsSrc = ((op & 2) == 0); // low3&2==0: r/m is dest, reg is src
		decodeModRM(rmF, regF, rmIsReg, memOff, segOv);
		uint8 srcIdx = regF;
		uint8_t *srcLo = regLo8(srcIdx);
		uint16_t *srcHi = regPtr16(srcIdx);
			// a = destination, b = source (SUB/SBB/CMP are not commutative!)
			if (is8) {
			uint8 a = regIsSrc ? rm8() : *srcLo;
			uint8 b = regIsSrc ? *srcLo : rm8();
			uint8 res = 0;
			switch (aluOp) {
			case 0: add8(a, b, res); break;
			case 1: res = a | b; setFlag(fCF,0);setFlag(fOF,0);setFlag(fAF,0); setZS8(res); break;
			case 2: adc8(a, b, res); break;
			case 3: sbb8(a, b, res); break;
			case 4: res = a & b; setFlag(fCF,0);setFlag(fOF,0);setFlag(fAF,0); setZS8(res); break;
			case 5: sub8(a, b, res); break;
			case 6: res = a ^ b; setFlag(fCF,0);setFlag(fOF,0);setFlag(fAF,0); setZS8(res); break;
			case 7: { uint8 t=0; sub8(a, b, t); } break; // CMP
			}
			if (aluOp != 7) { if (regIsSrc) setRm8(res); else *srcLo = res; }
		} else {
			uint16 a = regIsSrc ? rm16() : *srcHi;
			uint16 b = regIsSrc ? *srcHi : rm16();
			uint16 res = 0;
			switch (aluOp) {
			case 0: { uint32 s=(uint32)a+(uint32)b; setFlag(fCF,s>0xFFFF); res=(uint16)s; setFlag(fOF,((~(uint16)(a^b))&(a^res)&0x8000)!=0); setFlag(fAF,(((a^b)^res)&0x10)!=0); setZS16(res); } break;
			case 1: res = a | b; setFlag(fCF,0);setFlag(fOF,0);setFlag(fAF,0); setZS16(res); break;
			case 2: { uint32 s=(uint32)a+(uint32)b+(cf()?1:0); setFlag(fCF,s>0xFFFF); res=(uint16)s; setFlag(fOF,((~(uint16)(a^b))&(a^res)&0x8000)!=0); setFlag(fAF,(((a^b)^res)&0x10)!=0); setZS16(res); } break;
			case 3: { uint32 s=(uint32)a-(uint32)b-(cf()?1:0); setFlag(fCF,s>0xFFFF); res=(uint16)s; setFlag(fOF,((a^b)&(a^res)&0x8000)!=0); setFlag(fAF,(((a^b)^res)&0x10)!=0); setZS16(res); } break;
			case 4: res = a & b; setFlag(fCF,0);setFlag(fOF,0);setFlag(fAF,0); setZS16(res); break;
			case 5: { uint32 s=(uint32)a-(uint32)b; setFlag(fCF,s>0xFFFF); res=(uint16)s; setFlag(fOF,((a^b)&(a^res)&0x8000)!=0); setFlag(fAF,(((a^b)^res)&0x10)!=0); setZS16(res); } break;
			case 6: res = a ^ b; setFlag(fCF,0);setFlag(fOF,0);setFlag(fAF,0); setZS16(res); break;
			case 7: { uint32 s=(uint32)a-(uint32)b; setFlag(fCF,s>0xFFFF); uint16 t=(uint16)s; setFlag(fOF,((a^b)&(a^t)&0x8000)!=0); setFlag(fAF,(((a^b)^t)&0x10)!=0); setZS16(t); } break;
			}
			if (aluOp != 7) { if (regIsSrc) setRm16(res); else *srcHi = res; }
		}
		return true;
	}

	// ---------- TEST (84/85): AND but no store ----------
	if (op == 0x84 || op == 0x85) {
		bool is8 = (op == 0x84);
		decodeModRM(rmF, regF, rmIsReg, memOff, segOv);
		if (is8) { uint8 t = (uint8)(rm8() & *regLo8(regF)); setFlag(fCF,0); setFlag(fOF,0); setFlag(fAF,0); setZS8(t); }
		else { uint16 t = (uint16)(rm16() & *regPtr16(regF)); setFlag(fCF,0); setFlag(fOF,0); setFlag(fAF,0); setZS16(t); }
		return true;
	}

	// ---------- POP r/m16 (8F /0) ----------
	if (op == 0x8F) {
		decodeModRM(rmF, regF, rmIsReg, memOff, segOv);
		uint16 v = readSeg16(r.ss, r.sp); r.sp += 2;
		if (rmIsReg) *regPtr16(rmF) = v; else writeMem16(memOff, v);
		return true;
	}

	// ---------- IMUL r16, r/m16, imm (6B imm8 / 69 imm16) ----------
	if (op == 0x69 || op == 0x6B) {
		decodeModRM(rmF, regF, rmIsReg, memOff, segOv);
		int32 imm = (op == 0x6B) ? (int32)(int16)(int8)fetch8() : (int32)(int16)fetch16();
		int32 src = (int32)(int16)rm16();
		int32 prod = src * imm;
		setReg16(regF, (uint16)(prod & 0xFFFF));
		bool fits = ((int32)(int16)prod == prod);
		setFlag(fCF, !fits); setFlag(fOF, !fits);
		return true;
	}

	// ---------- INC/DEC r/m8 (FE): /0=INC /1=DEC ----------
	if (op == 0xFE) {
		decodeModRM(rmF, regF, rmIsReg, memOff, segOv);
		uint8 a = rm8();
		if (regF == 0) inc8(a); else dec8(a);
		if (rmIsReg) *regLo8(rmF) = a; else writeMem8(memOff, a);
		return true;
	}

	// ---------- PUSHA (60) / POPA (61) — 186+ ----------
	if (op == 0x60) {
		uint16 sp = r.sp;
		r.sp -= 2; writeSeg16(r.ss, r.sp, r.ax);
		r.sp -= 2; writeSeg16(r.ss, r.sp, r.cx);
		r.sp -= 2; writeSeg16(r.ss, r.sp, r.dx);
		r.sp -= 2; writeSeg16(r.ss, r.sp, r.bx);
		r.sp -= 2; writeSeg16(r.ss, r.sp, sp);
		r.sp -= 2; writeSeg16(r.ss, r.sp, r.bp);
		r.sp -= 2; writeSeg16(r.ss, r.sp, r.si);
		r.sp -= 2; writeSeg16(r.ss, r.sp, r.di);
		return true;
	}
	if (op == 0x61) {
		r.di = readSeg16(r.ss, r.sp); r.sp += 2;
		r.si = readSeg16(r.ss, r.sp); r.sp += 2;
		r.bp = readSeg16(r.ss, r.sp); r.sp += 2;
		r.sp += 2; // skipped SP slot
		r.bx = readSeg16(r.ss, r.sp); r.sp += 2;
		r.dx = readSeg16(r.ss, r.sp); r.sp += 2;
		r.cx = readSeg16(r.ss, r.sp); r.sp += 2;
		r.ax = readSeg16(r.ss, r.sp); r.sp += 2;
		return true;
	}

	// ---------- Shift/rotate group 2 (D0-D3): SHL/SHR/ROL/ROR/RCL/RCR r/m, 1 or CL ----------
	// op: D0=cnt1/8b, D1=cntCL/8b, D2=cnt1/16b, D3=cntCL/16b (bit0=16, bit1=CL)
	// Operation is in the ModR/M reg field: 0=ROL 1=ROR 2=RCL 3=RCR 4=SHL 5=SHR 6=SL 7=SR
	if (op >= 0xD0 && op <= 0xD3) {
		bool is8 = (op & 1) == 0;
		bool useCL = (op & 2) != 0;
		decodeModRM(rmF, regF, rmIsReg, memOff, segOv);
		uint8 opf = regF; // 0=ROL 1=ROR 2=RCL 3=RCR 4/6=SHL 5=SHR 7=SAR
		uint8 cnt = (useCL ? (uint8)(r.cx & 0xFF) : 1) & 0x1f;
		if (is8) {
			uint8 a = rmIsReg ? *regLo8(rmF) : readMem8(memOff);
			grp2_8(a, cnt, opf);
			if (rmIsReg) *regLo8(rmF) = a; else writeMem8(memOff, a);
		} else {
			uint16 a = rmIsReg ? *regPtr16(rmF) : readMem16(memOff);
			grp2_16(a, cnt, opf);
			if (rmIsReg) *regPtr16(rmF) = a; else writeMem16(memOff, a);
		}
		return true;
	}

	// ---------- Shift/rotate group 3 (C0/C1): SHL/SHR/ROL/ROR/RCL/RCR r/m, imm8 ----------
	// C0 = 8-bit, C1 = 16-bit. Operation in ModR/M reg field: 0=ROL 1=ROR 2=RCL 3=RCR 4=SHL 5=SHR 6=SL 7=SR.
	// Count is the following immediate byte.
	if (op == 0xC0 || op == 0xC1) {
		bool is8 = (op == 0xC0);
		decodeModRM(rmF, regF, rmIsReg, memOff, segOv);
		uint8 opf = regF;                 // 0=ROL 1=ROR 2=RCL 3=RCR 4/6=SHL 5=SHR 7=SAR
		uint8 cnt = fetch8() & 0x1f;
		if (is8) {
			uint8 a = rmIsReg ? *regLo8(rmF) : readMem8(memOff);
			grp2_8(a, cnt, opf);
			if (rmIsReg) *regLo8(rmF) = a; else writeMem8(memOff, a);
		} else {
			uint16 a = rmIsReg ? *regPtr16(rmF) : readMem16(memOff);
			grp2_16(a, cnt, opf);
			if (rmIsReg) *regPtr16(rmF) = a; else writeMem16(memOff, a);
		}
		return true;
	}

	// ---------- MOV r/m, imm (C6 8-bit, C7 16-bit) ----------
	if (op == 0xC6 || op == 0xC7) {
		bool is8 = (op == 0xC6);
		decodeModRM(rmF, regF, rmIsReg, memOff, segOv);
		uint16 imm16 = is8 ? (uint16)fetch8() : fetch16();
		uint8 imm8 = (uint8)imm16;
		if (rmIsReg) { if (is8) *regLo8(rmF) = imm8; else *regPtr16(rmF) = imm16; }
		else { if (is8) writeMem8(memOff, imm8); else writeMem16(memOff, imm16); }
		return true;
	}

	// ---------- RET (C3) / RET imm (C2) / RETF (CB) / RETF imm (CA) ----------
	if (op == 0xC3) { ip = readSeg16(r.ss, r.sp); r.sp += 2; return true; }
	if (op == 0xC2) { uint16 n = fetch16(); ip = readSeg16(r.ss, r.sp); r.sp += 2 + n; return true; }
	if (op == 0xCB) { uint16 off = readSeg16(r.ss, r.sp); r.sp += 2; uint16 seg = readSeg16(r.ss, r.sp); r.sp += 2; ip = off; r.cs = seg; return true; }
	// RETF Iw: pop IP, pop CS, *then* discard the argument bytes (DOSBox: Pop_W, Pop_W,
	// reg_sp += Fetchw()).  Discarding first would read CS from the wrong stack slot.
	if (op == 0xCA) { uint16 n = fetch16(); uint16 off = readSeg16(r.ss, r.sp); r.sp += 2; uint16 seg = readSeg16(r.ss, r.sp); r.sp += 2; r.sp += n; ip = off; r.cs = seg; return true; }


	// ---------- LEAVE (C9) ----------
	if (op == 0xC9) {
		// LEAVE = MOV SP,BP; POP BP (no jump!)
		r.sp = r.bp;
		r.bp = readSeg16(r.ss, r.sp);
		r.sp += 2;
		return true;
	}
	
	// ---------- LES (C4) / LDS (C5): load seg:off from memory ----------
	if (op == 0xC4 || op == 0xC5) {
		bool lds = (op == 0xC5);
		decodeModRM(rmF, regF, rmIsReg, memOff, segOv);
		if (rmIsReg) { logUnsupported(ip - 2, op); return false; }   // invalid encoding
		uint16 off = readMem16(memOff);
		uint16 seg = readMem16(memOff + 2);
		setReg16(regF, off);
		if (lds) r.ds = seg; else r.es = seg;
		return true;
	}

	// ---------- ENTER (C8): ENTER imm16, level ----------
	if (op == 0xC8) {
		uint16 alloc = fetch16();
		uint8 level = fetch8() & 0x1F;
		r.sp -= 2; writeSeg16(r.ss, r.sp, r.bp);
		uint16 bpTemp = r.bp;
		if (level > 0) {
			for (uint8 i = 1; i < level; i++) {
				uint16 v = readSeg16(r.ss, (uint16)(bpTemp - 2 * i));
				r.sp -= 2; writeSeg16(r.ss, r.sp, v);
			}
			r.sp -= 2; writeSeg16(r.ss, r.sp, (level == 1) ? r.ss : bpTemp);
			r.bp = r.sp;
		}
		r.bp = r.sp;
		r.sp = (uint16)(r.sp - alloc);
		return true;
	}

	// ---------- ALU r/m, imm (80-83): ADD/OR/ADC/SBB/AND/SUB/XOR/CMP r/m, imm8/16 ----------
	// func = (op>>4)&7 ; 80/82 = r/m8,imm8 ; 81/83 = r/m16,imm16
	if (op >= 0x80 && op <= 0x83) {
		bool is8 = (op & 1) == 0; // 80/82 = r/m8,imm8 ; 81/83 = r/m16,imm
		decodeModRM(rmF, regF, rmIsReg, memOff, segOv);
		uint8 func = regF; // ALU function is in the ModR/M reg field
		uint16 imm16;
		if (is8) imm16 = (uint16)fetch8();
		else if (op == 0x81) imm16 = fetch16();   // 81: r/m16, imm16
		else imm16 = (uint16)(int16)(int8)fetch8(); // 83: r/m16, imm8 sign-extended
		if (is8) {
			uint8 imm8 = (uint8)imm16;
			uint8 a = rmIsReg ? *regLo8(rmF) : readMem8(memOff);
			uint8 b = imm8, res = 0;
			switch (func) {
			case 0: add8(a,b,res); break; case 1: res=a|b; setFlag(fCF,0);setFlag(fOF,0);setFlag(fAF,0);setZS8(res);break;
			case 2: adc8(a,b,res); break; case 3: sbb8(a,b,res); break;
			case 4: res=a&b; setFlag(fCF,0);setFlag(fOF,0);setFlag(fAF,0);setZS8(res);break;
			case 5: sub8(a,b,res); break; case 6: res=a^b; setFlag(fCF,0);setFlag(fOF,0);setFlag(fAF,0);setZS8(res);break;
			case 7: { uint8 t=0; sub8(a,b,t); } break;
			}
			if (func != 7) { if (rmIsReg) *regLo8(rmF) = res; else writeMem8(memOff, res); }
		} else {
			uint16 a = rmIsReg ? *regPtr16(rmF) : readMem16(memOff);
			uint16 b = imm16, res = 0;
			switch (func) {
			case 0: { uint32 s=(uint32)a+(uint32)b; setFlag(fCF,s>0xFFFF); res=(uint16)s; setFlag(fOF,((~(uint16)(a^b))&(a^res)&0x8000)!=0); setFlag(fAF,(((a^b)^res)&0x10)!=0); setZS16(res);} break;
			case 1: res=a|b; setFlag(fCF,0);setFlag(fOF,0);setFlag(fAF,0);setZS16(res);break;
			case 2: { uint32 s=(uint32)a+(uint32)b+(cf()?1:0); setFlag(fCF,s>0xFFFF); res=(uint16)s; setFlag(fOF,((~(uint16)(a^b))&(a^res)&0x8000)!=0); setFlag(fAF,(((a^b)^res)&0x10)!=0); setZS16(res);} break;
			case 3: { uint32 s=(uint32)a-(uint32)b-(cf()?1:0); setFlag(fCF,s>0xFFFF); res=(uint16)s; setFlag(fOF,((a^b)&(a^res)&0x8000)!=0); setFlag(fAF,(((a^b)^res)&0x10)!=0); setZS16(res);} break;
			case 4: res=a&b; setFlag(fCF,0);setFlag(fOF,0);setFlag(fAF,0);setZS16(res);break;
			case 5: { uint32 s=(uint32)a-(uint32)b; setFlag(fCF,s>0xFFFF); res=(uint16)s; setFlag(fOF,((a^b)&(a^res)&0x8000)!=0); setFlag(fAF,(((a^b)^res)&0x10)!=0); setZS16(res);} break;
			case 6: res=a^b; setFlag(fCF,0);setFlag(fOF,0);setFlag(fAF,0);setZS16(res);break;
			case 7: { uint32 s=(uint32)a-(uint32)b; setFlag(fCF,s>0xFFFF); uint16 t=(uint16)s; setFlag(fOF,((a^b)&(a^t)&0x8000)!=0); setFlag(fAF,(((a^b)^t)&0x10)!=0); setZS16(t);} break;
			}
			if (func != 7) { if (rmIsReg) *regPtr16(rmF) = res; else writeMem16(memOff, res); }
		}
		return true;
	}

	// ---------- F6/F7 group: TEST/NOT/MUL/IMUL/DIV/IDIV/NEG/CMP r/m, imm ----------
	// F6 = 8-bit, F7 = 16-bit. Function in ModR/M reg field:
	//  0=TEST,immediate  1=NOT  2=MUL  3=IMUL  4=DIV  5=IDIV  6=NEG  7=CMP,immediate
	if (op == 0xF6 || op == 0xF7) {
		// GRP3: /0,/1 TEST r/m,imm  /2 NOT  /3 NEG  /4 MUL  /5 IMUL  /6 DIV  /7 IDIV
		bool is8 = (op == 0xF6);
		decodeModRM(rmF, regF, rmIsReg, memOff, segOv);
		uint8 func = regF;
		uint8 imm8 = 0; uint16 imm16 = 0;
		if (func == 0 || func == 1) { if (is8) imm8 = fetch8(); else imm16 = fetch16(); }
		uint8_t *lo = regLo8(rmF);
		uint16_t *hi = regPtr16(rmF);
		auto r8 = [&]() { return rmIsReg ? *lo : readMem8(memOff); };
		auto r16 = [&]() { return rmIsReg ? *hi : readMem16(memOff); };
		auto w8 = [&](uint8 v) { if (rmIsReg) *lo = v; else writeMem8(memOff, v); };
		auto w16 = [&](uint16 v) { if (rmIsReg) *hi = v; else writeMem16(memOff, v); };
		switch (func) {
		case 0:
		case 1: { // TEST r/m, imm
			if (is8) { uint8 t = (uint8)(r8() & imm8); setZS8(t); setFlag(fCF,0); setFlag(fOF,0); setFlag(fAF,0); }
			else { uint16 t = (uint16)(r16() & imm16); setZS16(t); setFlag(fCF,0); setFlag(fOF,0); setFlag(fAF,0); }
		} break;
		case 2: { // NOT (flags untouched)
			if (is8) w8((uint8)~r8()); else w16((uint16)~r16());
		} break;
		case 3: { // NEG
			if (is8) { uint8 a = r8(); neg8(a); w8(a); }
			else { uint16 a = r16(); neg16(a); w16(a); }
		} break;
		case 4: { // MUL: SF/PF/AF keep their previous value (DOSBox FillFlagsNoCFOF),
			       // ZF from the low result, CF/OF from the high part.
			if (is8) {
				uint16 p = (uint16)((uint16)(r.ax & 0xFF) * (uint16)r8());
				r.ax = p;
				setFlag(fZF, (p & 0xFF) == 0);
				setFlag(fCF, (p & 0xFF00) != 0); setFlag(fOF, (p & 0xFF00) != 0);
			} else {
				uint32 p = (uint32)r.ax * (uint32)r16();
				r.ax = (uint16)p; r.dx = (uint16)(p >> 16);
				setFlag(fZF, r.ax == 0);
				setFlag(fCF, r.dx != 0); setFlag(fOF, r.dx != 0);
			}
		} break;
		case 5: { // IMUL
			if (is8) {
				int16 p = (int16)((int8)(r.ax & 0xFF) * (int8)r8());
				r.ax = (uint16)p;
				bool ext = ((p & 0xFF80) == 0xFF80) || ((p & 0xFF80) == 0x0000);
				setFlag(fCF, !ext); setFlag(fOF, !ext);
			} else {
				int32 p = (int32)((int16)r.ax * (int16)r16());
				r.ax = (uint16)p; r.dx = (uint16)((uint32)p >> 16);
				bool ext = ((p & 0xFFFF8000) == (int32)0xFFFF8000) || ((p & 0xFFFF8000) == 0);
				setFlag(fCF, !ext); setFlag(fOF, !ext);
			}
		} break;
		case 6: { // DIV (flags untouched by DOSBox)
			if (is8) {
				uint32 den = r8();
				if (den == 0) { doInterrupt(0); return true; }
				uint32 orig = r.ax;
				uint32 quo = orig / den;
				if (quo > 0xFF) { doInterrupt(0); return true; }
				r.ax = (uint16)((((uint32)(orig % den)) << 8) | (quo & 0xFF));
			} else {
				uint32 den = r16();
				if (den == 0) { doInterrupt(0); return true; }
				uint32 num = (uint32)r.ax | ((uint32)r.dx << 16);
				uint32 quo = num / den;
				if (quo != (uint32)(uint16)quo) { doInterrupt(0); return true; }
				r.ax = (uint16)quo; r.dx = (uint16)(num % den);
			}
		} break;
		case 7: { // IDIV (flags untouched by DOSBox)
			if (is8) {
				int32 den = (int8)r8();
				if (den == 0) { doInterrupt(0); return true; }
				int32 num = (int16)r.ax;
				int32 quo = num / den;
				if (quo < -128 || quo > 127) { doInterrupt(0); return true; }
				r.ax = (uint16)((((uint32)(uint8)(num % den)) << 8) | ((uint32)(uint8)(uint16)quo));
			} else {
				int32 den = (int16)r16();
				if (den == 0) { doInterrupt(0); return true; }
				int32 num = (int32)((uint32)r.ax | ((uint32)r.dx << 16));
				int32 quo = num / den;
				if (quo != (int32)(int16)(uint16)quo) { doInterrupt(0); return true; }
				r.ax = (uint16)quo; r.dx = (uint16)(num % den);
			}
		} break;
		}
		return true;
	}

	// ---------- FF group: PUSH/POP/CALL/JMP/INC/DEC r/m ----------
	if (op == 0xFF) {
		decodeModRM(rmF, regF, rmIsReg, memOff, segOv);
		uint8 f = regF; // function is in the reg field
		switch (f) {
		case 0: { uint16 v = rmIsReg ? *regPtr16(rmF) : readMem16(memOff); inc16(v); if (rmIsReg) *regPtr16(rmF) = v; else writeMem16(memOff, v); } break; // INC r/m16
		case 1: { uint16 v = rmIsReg ? *regPtr16(rmF) : readMem16(memOff); dec16(v); if (rmIsReg) *regPtr16(rmF) = v; else writeMem16(memOff, v); } break; // DEC r/m16
		case 2: { uint16 v = rmIsReg ? *regPtr16(rmF) : readMem16(memOff); r.sp -= 2; writeSeg16(r.ss, r.sp, (uint16)ip); ip = v; } break; // CALL r/m16
		case 3: { uint16 off = readMem16(memOff); uint16 seg = readMem16(memOff + 2); r.sp -= 2; writeSeg16(r.ss, r.sp, r.cs); r.sp -= 2; writeSeg16(r.ss, r.sp, (uint16)ip); r.cs = seg; ip = off; } break; // CALL [r/m16]
		case 4: { uint16 v = rmIsReg ? *regPtr16(rmF) : readMem16(memOff); ip = v; } break; // JMP r/m16
		case 5: { uint16 off = readMem16(memOff); uint16 seg = readMem16(memOff + 2); r.cs = seg; ip = off; } break; // JMP [r/m16]
		case 6: { uint16 v = rmIsReg ? *regPtr16(rmF) : readMem16(memOff); r.sp -= 2; writeSeg16(r.ss, r.sp, v); } break; // PUSH r/m16
		case 7: break; // undefined
		}
		return true;
	}

	// ---------- MOV r/m <-> r/m (88,89,8A,8B) ----------
	if (op == 0x88 || op == 0x89 || op == 0x8A || op == 0x8B) {
		bool is8 = (op & 1) == 0;
		bool srcIsReg = (op == 0x88 || op == 0x89); // 88/89: MOV r/m,reg (src=reg) ; 8A/8B: MOV reg,r/m (src=r/m)
		decodeModRM(rmF, regF, rmIsReg, memOff, segOv);
		uint8_t *srcLo = regLo8(regF);
		uint16_t *srcHi = regPtr16(regF);
		if (is8) {
			uint8 s = srcIsReg ? *srcLo : (rmIsReg ? *regLo8(rmF) : readMem8(memOff));
			if (srcIsReg) { if (rmIsReg) *regLo8(rmF) = s; else writeMem8(memOff, s); }
			else { *srcLo = s; }
		} else {
			uint16 s = srcIsReg ? *srcHi : (rmIsReg ? *regPtr16(rmF) : readMem16(memOff));
			if (srcIsReg) { if (rmIsReg) *regPtr16(rmF) = s; else writeMem16(memOff, s); }
			else { *srcHi = s; }
		}
		return true;
	}

	// ---------- MOV reg, imm (B0-BF) ----------
	if (op >= 0xB0 && op <= 0xBF) {
		// Low 3 bits select the register (0=AX/AL, 1=CX/CL, 2=DX/DL, 3=BX/BL,
		// 4=SP, 5=BP, 6=SI, 7=DI). B0-B7 = 8-bit, B8-BF = 16-bit.
		uint8 regIdx = op & 7;
		if (op < 0xB8) {
			// B0-B3 = AL,CL,DL,BL (low byte); B4-B7 = AH,CH,DH,BH (high byte).
			if (op < 0xB4) *regLo8(regIdx) = fetch8();
			else           *regHi8(regIdx) = fetch8();
		} else {
			setReg16(regIdx, fetch16());
		}
		return true;
	}

	// ---------- PUSH reg (50-57) / POP reg (58-5F) ----------
	if (op >= 0x50 && op <= 0x57) { r.sp -= 2; writeSeg16(r.ss, r.sp, reg16((op - 0x50) & 7)); return true; }
	if (op >= 0x58 && op <= 0x5F) { setReg16((op - 0x58) & 7, readSeg16(r.ss, r.sp)); r.sp += 2; return true; }


	// ---------- MOV r/m <-> seg (8C, 8E) ----------
	if (op == 0x8C || op == 0x8E) {
		decodeModRM(rmF, regF, rmIsReg, memOff, segOv);
		// MOV seg,reg segment index on a 386: 0=ES 1=CS 2=SS 3=DS 4=FS 5=GS (6/7 are
		// encodings that do not exist; DOSBox maps them to ES, so we do the same).
		auto segGet = [&](uint8 i) -> uint16 { switch (i & 7) { case 0: case 6: case 7: return r.es; case 1: return r.cs; case 2: return r.ss; case 3: return r.ds; case 4: return r.fs; default: return r.gs; } };
		auto segSet = [&](uint8 i, uint16 v) { switch (i & 7) { case 0: case 6: case 7: r.es = v; break; case 1: r.cs = v; break; case 2: r.ss = v; break; case 3: r.ds = v; break; case 4: r.fs = v; break; default: r.gs = v; break; } };
		if (op == 0x8C) { uint16 v = segGet(regF); if (rmIsReg) *regPtr16(rmF) = v; else writeMem16(memOff, v); }
		else { uint16 v = rmIsReg ? *regPtr16(rmF) : readMem16(memOff); segSet(regF, v); }
		return true;
	}

	// ---------- LEA (8D) ----------
	if (op == 0x8D) { decodeModRM(rmF, regF, rmIsReg, memOff, segOv); setReg16(regF, rmOffset16); return true; } // LEA r, [effAddr]

	// ---------- XCHG AX, reg (90-97; 90 = NOP) ----------
	if (op >= 0x90 && op <= 0x97) {
		uint8 other = op & 7;
		if (other != 0) { uint16_t *p = regPtr16(other); uint16 t = r.ax; r.ax = *p; *p = t; }
		return true;
	}

	// ---------- XCHG (86, 87) ----------
	if (op == 0x86 || op == 0x87) {
		bool is8 = (op == 0x86);
		decodeModRM(rmF, regF, rmIsReg, memOff, segOv);
		if (is8) { uint8 a = rmIsReg ? *regLo8(rmF) : readMem8(memOff); uint8 b = *regLo8(regF); if (rmIsReg) *regLo8(rmF) = b; else writeMem8(memOff, b); *regLo8(regF) = a; }
		else { uint16 a = rmIsReg ? *regPtr16(rmF) : readMem16(memOff); uint16 b = reg16(regF); if (rmIsReg) *regPtr16(rmF) = b; else writeMem16(memOff, b); setReg16(regF, a); }
		return true;
	}

	// ---------- LOOP (E0-E2) / JCXZ (E3) ----------
	if (op == 0xE0) { // LOOPNE: DEC CX; if CX!=0 && !ZF, jump by rel8
		int8 rel = (int8)fetch8();
		if (r.cx > 0) { r.cx--; if (r.cx != 0 && !(flags & 0x0040)) ip = (uint16)(ip + rel); }
		return true;
	}
	if (op == 0xE1) { // LOOPE: DEC CX; if CX!=0 && ZF, jump by rel8
		int8 rel = (int8)fetch8();
		if (r.cx > 0) { r.cx--; if (r.cx != 0 && (flags & 0x0040)) ip = (uint16)(ip + rel); }
		return true;
	}
	if (op == 0xE2) { // LOOP: DEC CX; if CX!=0, jump by rel8
		int8 rel = (int8)fetch8();
		if (r.cx > 0) { r.cx--; if (r.cx != 0) ip = (uint16)(ip + rel); }
		return true;
	}
	if (op == 0xE3) { // JCXZ: if CX==0, jump by rel8
		int8 rel = (int8)fetch8();
		if (r.cx == 0) ip = (uint16)(ip + rel);
		return true;
	}
	
	// ---------- IN/OUT (E4-E7, EC-EF) ----------
	if (op == 0xE4) { uint8 p = fetch8(); r.ax = (uint16)(r.ax & 0xFF00) | inPort8(p); return true; }
	if (op == 0xE5) { uint8 p = fetch8(); r.ax = inPort16(p); return true; }
	if (op == 0xE6) { uint8 p = fetch8(); outPort8(p, (uint8)r.ax); return true; }
	if (op == 0xE7) { uint8 p = fetch8(); outPort16(p, (uint16)r.ax); return true; }
	if (op == 0xEC) { r.ax = (uint16)(r.ax & 0xFF00) | inPort8(r.dx); return true; }
	if (op == 0xED) { r.ax = inPort16(r.dx); return true; }
	if (op == 0xEE) { outPort8(r.dx, (uint8)r.ax); return true; }
	if (op == 0xEF) { outPort16(r.dx, (uint16)r.ax); return true; }

	// ---------- String I/O (186+): INSB/INSW/OUTSB/OUTSW ----------
	// Used by device drivers to move a buffer to/from a port (often REP-prefixed).
	if (op == 0x6C) { writeSeg8(r.es, r.di, inPort8(r.dx)); if (flags & fDF) r.di--; else r.di++; return true; }
	if (op == 0x6D) { writeSeg16(r.es, r.di, inPort16(r.dx)); if (flags & fDF) r.di -= 2; else r.di += 2; return true; }
	if (op == 0x6E) { outPort8(r.dx, readSeg8(r.ds, r.si)); if (flags & fDF) r.si--; else r.si++; return true; }
	if (op == 0x6F) { outPort16(r.dx, readSeg16(r.ds, r.si)); if (flags & fDF) r.si -= 2; else r.si += 2; return true; }

	// ---------- CALL rel16 (E8) / CALL far (9A) ----------
	if (op == 0xE8) { int16 rel = (int16)fetch16(); r.sp -= 2; writeSeg16(r.ss, r.sp, (uint16)ip); ip = (uint16)(ip + rel); return true; }
	if (op == 0x9A) { uint16 off = fetch16(); uint16 seg = fetch16(); r.sp -= 2; writeSeg16(r.ss, r.sp, r.cs); r.sp -= 2; writeSeg16(r.ss, r.sp, (uint16)ip); r.cs = seg; ip = off; return true; }

	// ---------- JMP (EB rel8, E9 rel16, EA far, FF done) ----------
	if (op == 0xEB) { int8 rel = (int8)fetch8(); ip = (uint16)(ip + rel); return true; }
	if (op == 0xE9) { int16 rel = (int16)fetch16(); ip = (uint16)(ip + rel); return true; }
	if (op == 0xEA) { uint16 off = fetch16(); uint16 seg = fetch16(); r.cs = seg; ip = off; return true; }

	// ---------- Jcc short (70-7F) ----------
	if (op >= 0x70 && op <= 0x7F) { int8 rel = (int8)fetch8(); if (condTaken(op & 0xF)) ip = (uint16)(ip + rel); return true; }

	// ---------- INT n (CD) / INT 3 (CC) / IRET (CF) ----------
	if (op == 0xCD) { uint8 n = fetch8(); doInterrupt(n); return true; }
	if (op == 0xCC) { doInterrupt(3); return true; }
	if (op == 0xCF) { ip = readSeg16(r.ss, r.sp); r.sp += 2; r.cs = readSeg16(r.ss, r.sp); r.sp += 2; flags = readSeg16(r.ss, r.sp); r.sp += 2; flags &= ~fTF; return true; }

	// ---------- PUSHF (9C) / POPF (9D) ----------
	if (op == 0x9C) { r.sp -= 2; writeSeg16(r.ss, r.sp, flags); return true; }
	if (op == 0x9D) { uint16 f = readSeg16(r.ss, r.sp); r.sp += 2; flags = f & 0x8DFF; return true; }

	// ---------- String ops (with REP) ----------
	if (op == 0xA4) { uint8 v = readSeg8(r.ds, r.si); writeSeg8(r.es, r.di, v); if (flags & fDF) { r.si--; r.di--; } else { r.si++; r.di++; } return true; }
	if (op == 0xA5) { uint16 v = readSeg16(r.ds, r.si); writeSeg16(r.es, r.di, v); if (flags & fDF) { r.si -= 2; r.di -= 2; } else { r.si += 2; r.di += 2; } return true; }
	if (op == 0xAA) { writeSeg8(r.es, r.di, (uint8)r.ax); if (flags & fDF) r.di--; else r.di++; return true; }
	if (op == 0xAB) { writeSeg16(r.es, r.di, r.ax); if (flags & fDF) r.di -= 2; else r.di += 2; return true; }
	if (op == 0xAC) { r.ax = (uint16)(r.ax & 0xFF00) | readSeg8(r.ds, r.si); if (flags & fDF) r.si--; else r.si++; return true; }
	if (op == 0xAD) { r.ax = readSeg16(r.ds, r.si); if (flags & fDF) r.si -= 2; else r.si += 2; return true; }
	if (op == 0xA6) { uint8 a = readSeg8(r.ds, r.si), b = readSeg8(r.es, r.di); uint8 t=0; sub8(a, b, t); if (flags & fDF) { r.si--; r.di--; } else { r.si++; r.di++; } return true; }
	if (op == 0xA7) { uint16 a = readSeg16(r.ds, r.si), b = readSeg16(r.es, r.di); uint32 s=(uint32)a-(uint32)b; setFlag(fCF,s>0xFFFF); uint16 t=(uint16)s; setFlag(fOF,(((a^b)&(a^t))&0x8000)!=0); setFlag(fAF,(((a^b)^t)&0x10)!=0); setZS16(t); if (flags&fDF){r.si-=2;r.di-=2;}else{r.si+=2;r.di+=2;} return true; }
	if (op == 0xAE) { uint8 b = readSeg8(r.es, r.di); uint8 t=0; sub8((uint8)r.ax, b, t); if (flags & fDF) r.di--; else r.di++; return true; }
	if (op == 0xAF) { uint16 b = readSeg16(r.es, r.di); uint32 s=(uint32)r.ax-(uint32)b; setFlag(fCF,s>0xFFFF); uint16 t=(uint16)s; setFlag(fOF,(((r.ax^b)&(r.ax^t))&0x8000)!=0); setFlag(fAF,(((r.ax^b)^t)&0x10)!=0); setZS16(t); if (flags&fDF) r.di-=2; else r.di+=2; return true; }
	// REP MOVSB/MOVSW/STOSB/STOSW (F3/F2 A4/A5/AA/AB): loop CX times.
	// (Handled by consuming CX in the loop below.)

	// ---------- AAM (D4) / AAD (D5) — DOSBox semantics ----------
	if (op == 0xD4) {
		uint8 dv = fetch8();
		if (dv == 0) { doInterrupt(0); return true; }
		uint8 al = (uint8)(r.ax & 0xFF);
		r.ax = (uint16)(((uint16)(al / dv) << 8) | (uint8)(al % dv));
		uint8 nal = (uint8)(r.ax & 0xFF);
		setFlag(fCF, false); setFlag(fOF, false); setFlag(fAF, false);
		setFlag(fSF, (nal & 0x80) != 0); setFlag(fZF, nal == 0); setFlag(fPF, parity8(nal));
		return true;
	}
	if (op == 0xD5) {
		uint8 iv = fetch8();
		uint16 ax1 = (uint16)((uint8)(r.ax >> 8) * iv);
		uint16 ax2 = (uint16)(ax1 + (uint8)(r.ax & 0xFF));
		uint8 nal = (uint8)ax2;
		r.ax = nal;
		setFlag(fCF, false); setFlag(fOF, false); setFlag(fAF, false);
		setFlag(fSF, (nal & 0x80) != 0); setFlag(fZF, nal == 0); setFlag(fPF, parity8(nal));
		return true;
	}
	// SALC/SETALC (D6): AL = CF ? 0xFF : 0x00 (undocumented 8086/186+; no flags changed)
	if (op == 0xD6) { r.ax = (uint16)((r.ax & 0xFF00) | (cf() ? 0xFF : 0x00)); return true; }
	// XLAT (D7): AL = DS:[BX + AL]
	if (op == 0xD7) {
		uint16 eff = (uint16)(r.bx + (uint8)(r.ax & 0xFF));
		uint16 seg = curSegOv ? segById(curSegOvId) : r.ds;
		r.ax = (uint16)((r.ax & 0xFF00) | readSeg8(seg, eff));
		return true;
	}

	// ---------- INC/DEC reg (40-47, 48-4F) ----------
	if (op >= 0x40 && op <= 0x47) { uint16 v = reg16((op - 0x40) & 7); inc16(v); setReg16((op - 0x40) & 7, v); return true; }
	if (op >= 0x48 && op <= 0x4F) { uint16 v = reg16((op - 0x48) & 7); dec16(v); setReg16((op - 0x48) & 7, v); return true; }



	// ---------- MOV AX, imm (B8-BF handled) ----------
	// ---------- PUSH imm8 (6A) / PUSH imm16 (68) ----------
	if (op == 0x6A) { int16 v = (int8)fetch8(); r.sp -= 2; writeSeg16(r.ss, r.sp, (uint16)v); return true; }
	if (op == 0x68) { uint16 v = fetch16(); r.sp -= 2; writeSeg16(r.ss, r.sp, v); return true; }

	// ---------- CWDE (98) / CDQ (99) / SAHF (9B) / LAHF (9F) ----------
	if (op == 0x98) { r.ax = (uint16)(int8)(r.ax & 0xFF); return true; }
	if (op == 0x99) { r.dx = (r.ax & 0x8000) ? 0xFFFF : 0; return true; }
	if (op == 0x9B) { return true; } // WAIT (no-op on a real emulator)
	if (op == 0x9E) { uint16 f = (uint16)(r.ax >> 8); flags = (uint16)((flags & 0xFF00) | (f & 0xD5) | 0x02); return true; } // SAHF
	if (op == 0x9F) { r.ax = (uint16)((r.ax & 0x00FF) | (uint16)((flags & 0xFF) << 8)); return true; } // LAHF

	// ---------- MOV r/m, imm for AL (A0-A3) / MOV imm, r/m ----------
	// MOV AL/AX <-> moffs: the 16-bit offset is relative to DS (override wins).
	{
		uint16 seg = curSegOv ? segById(curSegOvId) : r.ds;
		if (op == 0xA0) { uint16 a = fetch16(); r.ax = (uint16)(r.ax & 0xFF00) | readSeg8(seg, a); return true; }
		if (op == 0xA1) { uint16 a = fetch16(); r.ax = readSeg16(seg, a); return true; }
		if (op == 0xA2) { uint16 a = fetch16(); writeSeg8(seg, a, (uint8)r.ax); return true; }
		if (op == 0xA3) { uint16 a = fetch16(); writeSeg16(seg, a, r.ax); return true; }
	}

	// ---------- CLC/STC/CLI/STI/CLD/STD (F8-FC) ----------
	if (op == 0xF5) { flags ^= fCF; return true; } // CMC
	if (op == 0xF8) { setFlag(fCF, false); return true; } // CLC
	if (op == 0xF9) { setFlag(fCF, true); return true; }  // STC
	if (op == 0xFA) { setFlag(fIF, false); return true; } // CLI
	if (op == 0xFB) { setFlag(fIF, true); return true; }  // STI
	if (op == 0xFC) { setFlag(fDF, false); return true; }
	if (op == 0xFD) { setFlag(fDF, true); return true; }

	// ---------- HLT (F4) ----------
	if (op == 0xF4) { halted = true; return false; }

	// ---------- REP string ops (F2/F3 prefixes handled in step; here CX loop) ----------
	// We handle REP by looping in step(); for now, string ops without REP are done above.

	// ---------- Fallback ----------
	logUnsupported(ip - 1, op);
	return false;
}

// ===================================================================
// 66 prefix: 32-bit operand size override
// ===================================================================
bool Stjr86Cpu::execOpcode66(uint8 op, uint8 segOvId) {
	(void)segOvId;
	uint8 rmF, regF; bool rmIsReg; uint32_t memOff; uint16_t segOv;

	// ---- 32-bit ALU r/m,reg (00-03, 08-0B, 18-1B, 20-23, 28-2B, 30-33, 38-3B) ----
	if ((op <= 0x03 && op >= 0x00) || (op <= 0x03 && op >= 0x00)) {
		// 00-03: ADD
		decodeModRM(rmF, regF, rmIsReg, memOff, segOv);
		uint32_t *rp = regPtr32(regF);
		uint32_t *mp = rmIsReg ? regPtr32(rmF) : (uint32_t *)(uint8_t *)(uintptr_t)&memOff; // placeholder
		// For memory, we need to read/write 32-bit at memOff
		uint32_t src = rmIsReg ? reg32(rmF) : readMem32(memOff);
		uint32_t dst = rmIsReg ? reg32(regF) : readMem32(memOff);
		uint32_t res = dst + src;
		setFlag(fCF, res < dst);
		setFlag(fOF, (((dst ^ src) & (dst ^ res)) & 0x80000000) != 0);
		setFlag(fAF, (((dst ^ src) ^ res) & 0x10) != 0);
		if (rmIsReg) setReg32(regF, res); else writeMem32(memOff, res);
		setFlag(fZF, (res & 0xFFFFFFFF) == 0);
		setFlag(fSF, (res & 0x80000000) != 0);
		return true;
	}
	
	// ---- 32-bit MOV r/m,reg (89) and MOV reg,r/m (8B) ----
	if (op == 0x89) { // MOV r/m32, reg32
		decodeModRM(rmF, regF, rmIsReg, memOff, segOv);
		uint32_t v = reg32(regF);
		if (rmIsReg) setReg32(rmF, v); else writeMem32(memOff, v);
		return true;
	}
	if (op == 0x8B) { // MOV reg32, r/m32
		decodeModRM(rmF, regF, rmIsReg, memOff, segOv);
		uint32_t v = rmIsReg ? reg32(rmF) : readMem32(memOff);
		setReg32(regF, v);
		return true;
	}
	
	// ---- 32-bit PUSH reg (50-57) ----
	if (op >= 0x50 && op <= 0x57) {
		uint32_t v = reg32(op & 7);
		e.esp -= 4;
		writeSeg32(r.ss, e.esp, v);
		return true;
	}
	
	// ---- 32-bit POP reg (58-5F) ----
	if (op >= 0x58 && op <= 0x5F) {
		uint32_t v = readSeg32(r.ss, e.esp);
		e.esp += 4;
		setReg32(op & 7, v);
		return true;
	}
	
	// ---- 32-bit PUSH imm32 (68) ----
	if (op == 0x68) {
		uint32_t v = fetch32();
		e.esp -= 4;
		writeSeg32(r.ss, e.esp, v);
		return true;
	}
	
	// ---- 32-bit MOV reg,imm32 (C7 /0) ----
	if (op == 0xC7) {
		decodeModRM(rmF, regF, rmIsReg, memOff, segOv);
		if (regF == 0) { // MOV r/m32, imm32
			uint32_t v = fetch32();
			if (rmIsReg) setReg32(rmF, v); else writeMem32(memOff, v);
			return true;
		}
	}
	
	// ---- 32-bit ADD/SUB/AND/OR/XOR/CMP r/m,reg (00-03, 08-0B, 18-1B, 20-23, 28-2B, 30-33, 38-3B) ----
	// These are the same as 16-bit but with 32-bit operands.
	// For now, handle the most common ones:
	// 01-03: ADD r/m32, reg32
	if (op == 0x01 || op == 0x02 || op == 0x03) { // ADD
		decodeModRM(rmF, regF, rmIsReg, memOff, segOv);
		uint32_t src = rmIsReg ? reg32(rmF) : readMem32(memOff);
		uint32_t dst = rmIsReg ? reg32(regF) : readMem32(memOff);
		uint32_t res = dst + src;
		setFlag(fCF, res < dst);
		setFlag(fOF, (((dst ^ src) & (dst ^ res)) & 0x80000000) != 0);
		setFlag(fAF, (((dst ^ src) ^ res) & 0x10) != 0);
		if (rmIsReg) setReg32(regF, res); else writeMem32(memOff, res);
		setFlag(fZF, (res & 0xFFFFFFFF) == 0);
		setFlag(fSF, (res & 0x80000000) != 0);
		return true;
	}
	if (op == 0x29 || op == 0x2A || op == 0x2B) { // SUB
		decodeModRM(rmF, regF, rmIsReg, memOff, segOv);
		uint32_t src = rmIsReg ? reg32(rmF) : readMem32(memOff);
		uint32_t dst = rmIsReg ? reg32(regF) : readMem32(memOff);
		uint32_t res = dst - src;
		setFlag(fCF, dst < src);
		setFlag(fOF, (((dst ^ src) & (dst ^ res)) & 0x80000000) != 0);
		setFlag(fAF, (((dst ^ src) ^ res) & 0x10) != 0);
		if (rmIsReg) setReg32(regF, res); else writeMem32(memOff, res);
		setFlag(fZF, (res & 0xFFFFFFFF) == 0);
		setFlag(fSF, (res & 0x80000000) != 0);
		return true;
	}
	if (op == 0x21 || op == 0x22 || op == 0x23) { // AND
		decodeModRM(rmF, regF, rmIsReg, memOff, segOv);
		uint32_t src = rmIsReg ? reg32(rmF) : readMem32(memOff);
		uint32_t dst = rmIsReg ? reg32(regF) : readMem32(memOff);
		uint32_t res = dst & src;
		if (rmIsReg) setReg32(regF, res); else writeMem32(memOff, res);
		setFlag(fCF, 0); setFlag(fOF, 0);
		setFlag(fZF, res == 0);
		setFlag(fSF, (res & 0x80000000) != 0);
		return true;
	}
	if (op == 0x31 || op == 0x32 || op == 0x33) { // XOR
		decodeModRM(rmF, regF, rmIsReg, memOff, segOv);
		uint32_t src = rmIsReg ? reg32(rmF) : readMem32(memOff);
		uint32_t dst = rmIsReg ? reg32(regF) : readMem32(memOff);
		uint32_t res = dst ^ src;
		if (rmIsReg) setReg32(regF, res); else writeMem32(memOff, res);
		setFlag(fCF, 0); setFlag(fOF, 0);
		setFlag(fZF, res == 0);
		setFlag(fSF, (res & 0x80000000) != 0);
		return true;
	}
	
	// ---- 32-bit IMUL r/m (69, 6B) ----
	if (op == 0x69 || op == 0x6B) {
		// IMUL reg32, r/m32, [imm]
		decodeModRM(rmF, regF, rmIsReg, memOff, segOv);
		uint32_t src = rmIsReg ? reg32(rmF) : readMem32(memOff);
		uint32_t dst = reg32(regF);
		int64_t prod = (int64_t)(int32_t)dst * (int64_t)(int32_t)src;
		uint32_t res = (uint32_t)(prod & 0xFFFFFFFF);
		setReg32(regF, res);
		// Set flags
		setFlag(fCF, (prod & 0xFFFFFFFF00000000) != 0);
		setFlag(fOF, (prod & 0xFFFFFFFF00000000) != 0);
		setFlag(fZF, (res & 0xFFFFFFFF) == 0);
		setFlag(fSF, (res & 0x80000000) != 0);
		// Fetch immediate
		if (op == 0x6B) { int32_t imm = (int32_t)(int8)fetch8(); (void)imm; }
		else { uint32_t imm = fetch32(); (void)imm; }
		return true;
	}
	
	// ---- 32-bit MOV r/m,imm32 (C7 /0) already handled above ----
	
	// ---- 32-bit LEA (8D) ----
	if (op == 0x8D) {
		decodeModRM(rmF, regF, rmIsReg, memOff, segOv);
		(void)rmIsReg;
		setReg32(regF, rmOffset16); // 16-bit EA, zero-extended (66-prefix LEA with 16-bit ModR/M)
		return true;
	}
	
	// ---- 32-bit string ops (A4-AF with 66 prefix = 32-bit versions) ----
	// A4=MOVSB(32), A5=MOVSD, A6=CMPSB(32), A7=CMPSD, etc.
	// For now, handle MOVSD (A5) and LODSD (AF) and STOSD (AB)
	if (op == 0xA5) { // MOVSD
		uint32_t dstSeg = (segOvId == 0) ? r.es : r.es;
		uint32_t v = readMem32(segOff(r.ds, e.esi));
		writeMem32(segOff(r.es, e.edi), v);
		e.esi += (fDF ? -4 : 4);
		e.edi += (fDF ? -4 : 4);
		return true;
	}
	if (op == 0xAF) { // LODSD
		uint32_t v = readMem32(segOff(r.ds, e.esi));
		setReg32(0, v); // EAX
		e.esi += (fDF ? -4 : 4);
		return true;
	}
	if (op == 0xAB) { // STOSD
		writeMem32(segOff(r.es, e.edi), e.eax);
		e.edi += (fDF ? -4 : 4);
		return true;
	}
	
	// ---- 32-bit INC/DEC (FF /0, /1) ----
	if (op == 0xFF) {
		decodeModRM(rmF, regF, rmIsReg, memOff, segOv);
		if (regF == 0) { // INC r/m32
			uint32_t v = rmIsReg ? reg32(rmF) : readMem32(memOff);
			uint32_t res = v + 1;
			if (rmIsReg) setReg32(rmF, res); else writeMem32(memOff, res);
			setFlag(fOF, (res == 0x80000000) ? 1 : 0);
			setFlag(fZF, res == 0);
			setFlag(fSF, (res & 0x80000000) != 0);
			return true;
		}
		if (regF == 1) { // DEC r/m32
			uint32_t v = rmIsReg ? reg32(rmF) : readMem32(memOff);
			uint32_t res = v - 1;
			if (rmIsReg) setReg32(rmF, res); else writeMem32(memOff, res);
			setFlag(fOF, (v == 0x80000000) ? 1 : 0);
			setFlag(fZF, res == 0);
			setFlag(fSF, (res & 0x80000000) != 0);
			return true;
		}
	}
	
	// ---- 32-bit test (F7 /0) ----
	if (op == 0xF7) {
		decodeModRM(rmF, regF, rmIsReg, memOff, segOv);
		if (regF == 0) { // TEST r/m32, imm32
			uint32_t imm = fetch32();
			uint32_t a = rmIsReg ? reg32(rmF) : readMem32(memOff);
			uint32_t t = a & imm;
			setFlag(fCF, 0); setFlag(fOF, 0);
			setFlag(fZF, t == 0);
			setFlag(fSF, (t & 0x80000000) != 0);
			return true;
		}
		if (regF == 2) { // MUL r/m32
			uint32_t a = e.eax;
			uint32_t b = rmIsReg ? reg32(rmF) : readMem32(memOff);
			uint64_t p = (uint64_t)a * (uint64_t)b;
			e.eax = (uint32_t)(p & 0xFFFFFFFF);
			e.edx = (uint32_t)(p >> 32);
			setFlag(fCF, (p & 0xFFFFFFFF00000000ULL) != 0);
			setFlag(fZF, (e.eax & 0xFFFFFFFF) == 0);
			return true;
		}
		if (regF == 3) { // IMUL r/m32
			uint32_t a = e.eax;
			uint32_t b = rmIsReg ? reg32(rmF) : readMem32(memOff);
			int64_t p = (int64_t)(int32_t)a * (int64_t)(int32_t)b;
			e.eax = (uint32_t)(p & 0xFFFFFFFF);
			e.edx = (uint32_t)(p >> 32);
			setFlag(fCF, (p & 0xFFFFFFFF00000000LL) != 0);
			setFlag(fOF, (p & 0xFFFFFFFF00000000LL) != 0);
			return true;
		}
	}
	
	// ---- 32-bit XCHG (86, 87, 90-96, 91-97) ----
	if (op == 0x86) { // XCHG r/m32, reg32
		decodeModRM(rmF, regF, rmIsReg, memOff, segOv);
		uint32_t v1 = reg32(regF);
		uint32_t v2 = rmIsReg ? reg32(rmF) : readMem32(memOff);
		setReg32(regF, v2);
		if (rmIsReg) setReg32(rmF, v1); else writeMem32(memOff, v1);
		return true;
	}
	if (op == 0x87) { // XCHG reg32, r/m32
		decodeModRM(rmF, regF, rmIsReg, memOff, segOv);
		uint32_t v1 = reg32(regF);
		uint32_t v2 = rmIsReg ? reg32(rmF) : readMem32(memOff);
		setReg32(regF, v2);
		if (rmIsReg) setReg32(rmF, v1); else writeMem32(memOff, v1);
		return true;
	}
	if (op >= 0x91 && op <= 0x97) { // XCHG EAX, reg32
		uint32_t v1 = e.eax;
		uint32_t v2 = reg32(op & 7);
		e.eax = v2;
		setReg32(op & 7, v1);
		return true;
	}
	
	// ---- 32-bit shift/rotate (D1-D3, C0-C1 with 66) ----
	// For now, handle SHL/SHR/ROL/ROR AX,CL with 32-bit (D1 /4-/7, D2 /4-/7, D3 /4-/7)
	// This is complex; skip for now.
	
	// ---- 32-bit CMP r/m,imm32 (81 /7) ----
	if (op == 0x81) {
		decodeModRM(rmF, regF, rmIsReg, memOff, segOv);
		if (regF == 7) { // CMP r/m32, imm32
			uint32_t imm = fetch32();
			uint32_t a = rmIsReg ? reg32(rmF) : readMem32(memOff);
			uint32_t res = a - imm;
			setFlag(fCF, a < imm);
			setFlag(fOF, (((a ^ imm) & (a ^ res)) & 0x80000000) != 0);
			setFlag(fAF, (((a ^ imm) ^ res) & 0x10) != 0);
			setFlag(fZF, (res & 0xFFFFFFFF) == 0);
			setFlag(fSF, (res & 0x80000000) != 0);
			return true;
		}
	}
	
	// ---- 32-bit OR/ADD r/m,imm (81/83) ----
	if (op == 0x81 || op == 0x83) {
		decodeModRM(rmF, regF, rmIsReg, memOff, segOv);
		uint32_t imm;
		if (op == 0x81) imm = fetch32();
		else imm = (uint32_t)(int32_t)(int8)fetch8();
		uint32_t a = rmIsReg ? reg32(rmF) : readMem32(memOff);
		switch (regF) {
		case 0: { // ADD
			uint32_t res = a + imm;
			setFlag(fCF, res < a);
			setFlag(fOF, (((a ^ imm) & (a ^ res)) & 0x80000000) != 0);
			setFlag(fAF, (((a ^ imm) ^ res) & 0x10) != 0);
			if (rmIsReg) setReg32(rmF, res); else writeMem32(memOff, res);
			setFlag(fZF, res == 0); setFlag(fSF, (res & 0x80000000) != 0);
		} break;
		case 1: { // OR
			uint32_t res = a | imm;
			if (rmIsReg) setReg32(rmF, res); else writeMem32(memOff, res);
			setFlag(fCF, 0); setFlag(fOF, 0);
			setFlag(fZF, res == 0); setFlag(fSF, (res & 0x80000000) != 0);
		} break;
		case 4: { // AND
			uint32_t res = a & imm;
			if (rmIsReg) setReg32(rmF, res); else writeMem32(memOff, res);
			setFlag(fCF, 0); setFlag(fOF, 0);
			setFlag(fZF, res == 0); setFlag(fSF, (res & 0x80000000) != 0);
		} break;
		case 5: { // XOR
			uint32_t res = a ^ imm;
			if (rmIsReg) setReg32(rmF, res); else writeMem32(memOff, res);
			setFlag(fCF, 0); setFlag(fOF, 0);
			setFlag(fZF, res == 0); setFlag(fSF, (res & 0x80000000) != 0);
		} break;
		case 6: { // SUB
			uint32_t res = a - imm;
			setFlag(fCF, a < imm);
			setFlag(fOF, (((a ^ imm) & (a ^ res)) & 0x80000000) != 0);
			setFlag(fAF, (((a ^ imm) ^ res) & 0x10) != 0);
			if (rmIsReg) setReg32(rmF, res); else writeMem32(memOff, res);
			setFlag(fZF, res == 0); setFlag(fSF, (res & 0x80000000) != 0);
		} break;
		case 7: { // CMP (already handled above, but keep for completeness)
			uint32_t res = a - imm;
			setFlag(fCF, a < imm);
			setFlag(fOF, (((a ^ imm) & (a ^ res)) & 0x80000000) != 0);
			setFlag(fAF, (((a ^ imm) ^ res) & 0x10) != 0);
			setFlag(fZF, res == 0); setFlag(fSF, (res & 0x80000000) != 0);
		} break;
		}
		return true;
	}
	
	// Fallback: unsupported 32-bit instruction
	logUnsupported(ip - 1, op);
	return false;
}

} // namespace Startrek
