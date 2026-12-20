// ScummVM - Graphic Adventure Engine
// Copyright (C) 2026 ScummVM contributors
// SPDX-License-Identifier: GPL-2.0-or-later
//
// stjr86jit.cpp — x86-64 JIT for the STJR 8086 core (see JIT_PLAN.md, Phase 2a).
//
// Guest architectural state lives in the Stjr86Cpu struct in memory throughout
// a block: every translated instruction loads its operands from memory,
// computes, and stores back.  Untranslated opcodes fall back to one
// interpreter step() and re-enter via the cache.  Blocks end at unconditional
// control flow or after 64 instructions; taken conditional branches exit to
// the runtime, which looks up (or translates) the next block.
//
// Persistent host registers while generated code runs:
//   rbx = Frame*, r12 = cpu->_mem, r13 = cpu* (scratch: r8-r11).


#include <sys/mman.h>
#include <unistd.h>

#include <algorithm>
#include <cstring>
#include <vector>

// common/debug.h must come after the C headers: forbidden.h poisons symbols
// declared in them (chdir/getcwd/unlink/...).
#pragma GCC diagnostic ignored "-Winvalid-offsetof"  // g++ computes these fine
#include "stjr86.h"
#include "stjr86jit.h"
#include "common/debug.h"

namespace Startrek {

namespace {

// ---------------------------------------------------------------------------
// Runtime helpers called from generated code
// ---------------------------------------------------------------------------

Stjr86Jit *g_jit = nullptr;

// (defined outside the anonymous namespace below? no: it must be reachable
//  from stjr86emu.cpp, so it lives in Startrek:: namespace proper.)

bool jitStepOne(Stjr86Jit::Frame *frame) {
	Stjr86Cpu *cpu = frame->cpu;
	frame->budget--;
	frame->executed++;
	return cpu->step();
}

// Called from generated stores so self-modifying code invalidates cached
// blocks.  Blocks are never translated at linear >= 0xA0000, so stores
// there (video/EMS) can skip the scan.
void jitStoreHook(uint32_t addr) {
	if (g_jit && addr < 0xA0000) g_jit->invalidate(addr);
}

uint32_t jitXlat(Stjr86Cpu *cpu, uint32_t addr) { return cpu->emsXlat(addr); }

uint8_t *jitBlockExit(Stjr86Jit::Frame *frame, int instrCount) {
	Stjr86Cpu *cpu = frame->cpu;
	frame->budget -= instrCount;
	frame->executed += instrCount;
	cpu->cycles += (uint64_t)instrCount;
	uint32_t linear = cpu->segOff(cpu->r.cs, (uint16_t)cpu->ip);
	if (linear < frame->ipMin) frame->ipMin = linear;
	if (linear > frame->ipMax) frame->ipMax = linear;
	if (frame->budget < 0) return nullptr;
	if (cpu->r.cs == 0xF000) { frame->f000 = true; return nullptr; }
	Stjr86Jit::Block *b = g_jit->lookup(linear);
	if (!b) b = g_jit->translate(*cpu, linear);
	if (!b) { frame->declined = true; return nullptr; }
	return b->code;
}

// ---------------------------------------------------------------------------
// Emitter
// ---------------------------------------------------------------------------

struct Fixup {
	int off;             // offset in the emitted vector of the disp32
	const void *target;  // absolute target for RIP-relative fixups
};

struct Emitter {
	std::vector<uint8_t> b;
	std::vector<Fixup> fixups;

	void e8(uint8_t v) { b.push_back(v); }
	void e16(uint16_t v) { e8(v & 0xFF); e8((v >> 8) & 0xFF); }
	void e32(uint32_t v) { for (int i = 0; i < 4; i++) e8((v >> (8 * i)) & 0xFF); }
	void e64(uint64_t v) { for (int i = 0; i < 8; i++) e8((v >> (8 * i)) & 0xFF); }

	void rex(bool w, bool r, bool x, bool bb) {
		if (w || r || x || bb) e8(0x40 | (w ? 8 : 0) | (r ? 4 : 0) | (x ? 2 : 0) | (bb ? 1 : 0));
	}
	void modrm(int mod, int reg, int rm) {
		e8(((mod & 3) << 6) | ((reg & 7) << 3) | (rm & 7));
	}
	void sib(int scale, int idx, int base) {
		e8(((scale & 3) << 6) | ((idx & 7) << 3) | (base & 7));
	}

	// Emit [66] REX opcode modrm [sib] [disp] for a memory operand.
	// base == -1: disp32-only form (mod 0, rm 5). index == -1: no index.
	void memOp(bool w, bool p66, uint8_t opcode, int reg, int base, int index,
	           int scale, int32_t disp) {
		bool useSib = (index != -1) || base == 4 || base == 12;
		int mod;
		if (base == -1) mod = 0;
		else if (disp == 0 && base != 5 && base != 13) mod = 0;
		else if (disp >= -128 && disp <= 127) mod = 1;
		else mod = 2;
		if (p66) e8(0x66);  // legacy prefixes come BEFORE the REX byte
		rex(w, (reg >> 3) & 1, (index >= 0 && (index >> 3) & 1), (base >= 0 && (base >> 3) & 1));
		e8(opcode);
		if (useSib) {
			modrm(mod, reg, 4);
			sib(scale, index < 0 ? 4 : index, base);
		} else if (base == -1) {
			modrm(0, reg, 5);
		} else {
			modrm(mod, reg, base);
		}
		if (mod == 1) e8((uint8_t)disp);
		else if (mod == 2 || base == -1) e32((uint32_t)disp);
	}

	void regReg(bool w, bool p66, uint8_t opcode, int reg, int rm) {
		if (p66) e8(0x66);  // legacy prefixes come BEFORE the REX byte
		rex(w, (reg >> 3) & 1, false, (rm >> 3) & 1);
		e8(opcode);
		modrm(3, reg, rm);
	}

	void movRegImm(int reg, int32_t imm, int size) {
		if (size == 16) e8(0x66);  // legacy prefixes come BEFORE the REX byte
		rex(false, false, false, (reg >> 3) & 1);
		e8(0xB8 + (reg & 7));
		if (size == 16) e16((uint16_t)imm);
		else e32((uint32_t)imm);
	}

	// ALU reg, imm (op: 0=ADD 1=OR 2=ADC 3=SBB 4=AND 5=SUB 6=XOR 7=CMP)
	void aluRegImm(int op, int reg, int32_t imm, int size) {
		if (size == 16) e8(0x66);  // legacy prefixes come BEFORE the REX byte
		rex(false, false, false, (reg >> 3) & 1);
		if (size == 8 || (imm >= -128 && imm <= 127)) {
			e8(0x83);
			modrm(3, op, reg);
			e8((uint8_t)imm);
		} else {
			e8(0x81);
			modrm(3, op, reg);
			e32((uint32_t)imm);
		}
	}

	// C1 /reg imm8: shift reg by imm (reg 4=shl, 5=shr, 7=sar).
	void shiftRegImm(int reg, int op, uint8_t imm, int size) {
		if (size == 16) e8(0x66);
		rex(false, false, false, (reg >> 3) & 1);
		e8(0xC1);
		modrm(3, op, reg);
		e8(imm);
	}

	void testRegImm(int reg, int32_t imm) {
		rex(false, false, false, (reg >> 3) & 1);
		e8(0xF7);
		modrm(3, 0, reg);
		e32((uint32_t)imm);
	}

	void shiftImm(int op, int reg, int imm, int size) {  // op: 3=SHR, 4=SHL
		if (size == 16) e8(0x66);  // legacy prefixes come BEFORE the REX byte
		rex(false, false, false, (reg >> 3) & 1);
		e8(0xC1);
		modrm(3, op, reg);
		e8((uint8_t)imm);
	}

	void setcc(int cc, int rm) {
		rex(false, false, false, (rm >> 3) & 1);
		e8(0x0F);
		e8(0x90 + cc);
		modrm(3, 0, rm);
	}

	void lahf() { e8(0x9F); }

	// jmp/jcc rel32: returns fixup position (offset of the disp32 in b)
	int jmpRel(bool cc, int ccVal) {
		if (cc) { e8(0x0F); e8(0x80 + ccVal); }
		else e8(0xE9);
		int pos = (int)b.size();
		e32(0);
		return pos;
	}
	void patchRel(int pos, int targetPos) {
		int32_t d = (int32_t)(targetPos - (pos + 4));
		for (int i = 0; i < 4; i++) b[pos + i] = (uint8_t)((d >> (8 * i)) & 0xFF);
	}

	// mov rax, imm64; call rax (fn is cast through uintptr_t: function pointers
	// don't convert to void* under -Werror)
	void callAbs(uintptr_t fn) {
		e8(0x48); e8(0xB8); e64((uint64_t)fn);
		e8(0xFF); e8(0xD0);
	}

	// inc qword [addr] via movabs (RIP-relative would overflow: the mmap'd
	// code cache and the executable sit more than 2^31 apart).  Clobbers rax;
	// callers (storeMem) have rax free at this point.
	void incGlobal(const void *addr) {
		e8(0x48); e8(0xB8); e64((uint64_t)addr);  // movabs rax, addr
		e8(0x48); e8(0xFF); e8(0x00);            // inc qword [rax]
	}
};

// ---------------------------------------------------------------------------
// Guest field offsets (relative to the Cpu pointer in r13)
// ---------------------------------------------------------------------------

const int RAX = 0, RCX = 1, RDX = 2, RBX = 3, RSP = 4, RBP = 5, RSI = 6, RDI = 7;
const int R8 = 8, R9 = 9, R10 = 10, R11 = 11, R12 = 12, R13 = 13, R14 = 14, R15 = 15;

const int OFF_R = (int)offsetof(Stjr86Cpu, r);
const int OFF_FLAGS = (int)offsetof(Stjr86Cpu, flags);
const int OFF_IP = (int)offsetof(Stjr86Cpu, ip);
const int OFF_MEM = (int)offsetof(Stjr86Cpu, _mem);
const int OFF_HALTED = (int)offsetof(Stjr86Cpu, halted);

// Indexed by 8086 encoding order: 0=AX 1=CX 2=DX 3=BX 4=SP 5=BP 6=SI 7=DI.
const int REG16_OFF[8] = {
	(int)offsetof(Reg16, ax), (int)offsetof(Reg16, cx), (int)offsetof(Reg16, dx),
	(int)offsetof(Reg16, bx), (int)offsetof(Reg16, sp), (int)offsetof(Reg16, bp),
	(int)offsetof(Reg16, si), (int)offsetof(Reg16, di)
};
const int SEG_OFF[6] = {  // by segById: 0=ES 1=SS 2=DS 3=CS 4=FS 5=GS
	(int)offsetof(Reg16, es), (int)offsetof(Reg16, ss), (int)offsetof(Reg16, ds),
	(int)offsetof(Reg16, cs), (int)offsetof(Reg16, fs), (int)offsetof(Reg16, gs)
};
// 8-bit encoding order: 0=AL 1=CL 2=DL 3=BL 4=AH 5=CH 6=DH 7=BH.
const int REG8_REG[8] = { 0, 1, 2, 3, 0, 1, 2, 3 };
const int REG8_HI[8] = { 0, 0, 0, 0, 1, 1, 1, 1 };

int reg16Field(int idx) { return OFF_R + REG16_OFF[idx]; }
int reg8Field(int idx) { return OFF_R + REG16_OFF[REG8_REG[idx]] + REG8_HI[idx]; }
int segField(int id) { return OFF_R + SEG_OFF[id]; }
// 8C/8E reg-field encoding: 0/6/7=ES 1=CS 2=SS 3=DS 4=FS 5=GS.
int segRegField(int reg) {
	switch (reg & 7) {
	case 0: case 6: case 7: return OFF_R + SEG_OFF[0];  // ES
	case 1: return OFF_R + SEG_OFF[3];  // CS
	case 2: return OFF_R + SEG_OFF[1];  // SS
	case 3: return OFF_R + SEG_OFF[2];  // DS
	case 4: return OFF_R + SEG_OFF[4];  // FS
	default: return OFF_R + SEG_OFF[5];  // GS
	}
}
int regField(int idx, int size) { return size == 16 ? reg16Field(idx) : reg8Field(idx); }

// Load guest register into a host register (zero-extended 32-bit).
void loadReg(Emitter &e, int host, int field, int size) {
	if (size == 16) {
		// movzx rXd, word [r13+disp] (0F B6 /r): zero-extends, so 32-bit
		// arithmetic on the result cannot pick up stale upper bits.
		e.rex(false, (host >> 3) & 1, false, (R13 >> 3) & 1);
		e.e8(0x0F); e.e8(0xB7);
		int mod = (field >= -128 && field <= 127) ? 1 : 2;
		e.modrm(mod, host, R13);
		if (mod == 1) e.e8((uint8_t)field);
		else e.e32((uint32_t)field);
	} else {
		e.memOp(false, false, 0x8A, host, R13, -1, 0, field);
	}
}
void storeReg(Emitter &e, int field, int host, int size) {
	if (size == 16) e.memOp(false, true, 0x89, host, R13, -1, 0, field);
	else e.memOp(false, false, 0x88, host, R13, -1, 0, field);
}
// Load/store guest memory via [r12 + r8] (address already in r8d).
void loadMem(Emitter &e, int host, int size) {
	if (size == 16) e.memOp(false, true, 0x8B, host, R12, R8, 0, 0);
	else e.memOp(false, false, 0x8A, host, R12, R8, 0, 0);
}
void storeMem(Emitter &e, int host, int size) {
	if (size == 16) e.memOp(false, true, 0x89, host, R12, R8, 0, 0);
	else e.memOp(false, false, 0x88, host, R12, R8, 0, 0);
	e.incGlobal(&g_memWrites);
	// Self-modifying code: invalidate any block covering the stored address.
	// r8 holds the address; the store is done, so clobbering is safe.
	e.regReg(true, false, 0x89, R8, RDI);
	e.callAbs((uintptr_t)(void *)&jitStoreHook);
}

void storeByteMem(Emitter &e, int base, int field, uint8_t val) {
	// C6 /0 disp imm8.  Field offsets (e.g. halted at 1216) exceed disp8,
	// so pick mod 1 or 2 by range.
	int mod = (field >= -128 && field <= 127) ? 1 : 2;
	e.rex(false, false, false, (base >> 3) & 1);
	e.e8(0xC6);
	e.modrm(mod, 0, base);
	if (mod == 1) e.e8((uint8_t)field);
	else e.e32((uint32_t)field);
	e.e8(val);
}

// EMS guard: if r8d >= 0xA0000, translate via jitXlat (result back in r8d).
void emsGuard(Emitter &e) {
	e.aluRegImm(7 /*CMP*/, R8, 0xA0000, 32);
	int fix = e.jmpRel(true, 0x2);  // jb fast
	e.regReg(true, false, 0x89, R13, RDI);  // mov rdi, r13
	e.regReg(false, false, 0x89, R8, RSI);   // mov esi, r8d
	e.callAbs((uintptr_t)(void *)&jitXlat);
	e.regReg(false, false, 0x89, RAX, R8);   // mov r8d, eax
	e.patchRel(fix, (int)e.b.size());
}

// Flags update after seto r8b + lahf (AH holds SF/ZF/AF/PF/CF).
void emitFlags(Emitter &e, bool useOF, uint16_t preserveMask, uint16_t ahMask) {
	e.regReg(false, false, 0x89, RAX, R9);  // mov r9d, eax (AH holds lahf flags)
	e.shiftRegImm(R9, 5 /*shr*/, 8, 32);  // shift AH into the low byte (positions then match flags)
	e.aluRegImm(4 /*AND*/, R9, ahMask, 32);
	if (useOF) {
		e.rex(false, true, false, true); e.e8(0x0F); e.e8(0xB7); e.modrm(3, 2, 0);  // movzx r10d, r8b
		e.shiftImm(4 /*SHL*/, R10, 11, 32);
		e.regReg(false, false, 0x09, R10, R9);  // or r9d, r10d
	}
	e.memOp(false, false, 0x8B, R10, R13, -1, 0, OFF_FLAGS);  // mov r10d, [flags]
	e.aluRegImm(4 /*AND*/, R10, preserveMask, 32);
	e.regReg(false, false, 0x09, R10, R9);  // or r9d, r10d
	e.memOp(false, true, 0x89, R9, R13, -1, 0, OFF_FLAGS);  // mov [flags], r9w
}

enum class Dest { Reg, Mem, None };

// ALU op on r10 (dest) with r11 (src); result stored back per dest.
void emitAlu(Emitter &e, int kind, int size, Dest dest, int fieldOff) {
	bool p66 = (size == 16);
	uint8_t op;
	switch (kind) {
	case 0: op = p66 ? 0x01 : 0x00; break;  // ADD
	case 1: op = p66 ? 0x09 : 0x08; break;  // OR
	case 2: op = p66 ? 0x11 : 0x10; break;  // ADC
	case 3: op = p66 ? 0x19 : 0x18; break;  // SBB
	case 4: op = p66 ? 0x21 : 0x20; break;  // AND
	case 5: op = p66 ? 0x29 : 0x28; break;  // SUB
	case 6: op = p66 ? 0x31 : 0x30; break;  // XOR
	default: op = p66 ? 0x39 : 0x38; break; // CMP
	}
	if (kind == 2 || kind == 3) {
		// Transfer guest CF to host CF: shr r9d, 1 (CF = bit 0 of flags).
		e.memOp(false, false, 0x8B, R9, R13, -1, 0, OFF_FLAGS);
		e.shiftImm(3 /*SHR*/, R9, 1, 32);
	}
	e.regReg(false, p66, op, R11, R10);
	if (dest == Dest::Reg) storeReg(e, fieldOff, R10, size);
	else if (dest == Dest::Mem) storeMem(e, R10, size);
	e.setcc(0 /*O*/, R8);
	e.lahf();
	bool logical = (kind == 1 || kind == 4 || kind == 6);
	if (logical) emitFlags(e, false, 0xF72A, 0xC4);  // preserve everything except CF/PF/AF/ZF/SF/OF
	else emitFlags(e, true, 0xF72A, 0xD5);
}

void emitIncDec(Emitter &e, int size, bool inc, Dest dest, int fieldOff) {
	if (size == 16) e.e8(0x66);  // legacy prefixes come BEFORE the REX byte
	e.rex(false, false, false, true);
	e.e8(size == 16 ? 0xFF : 0xFE);
	e.modrm(3, inc ? 0 : 1, R10);
	if (dest == Dest::Reg) storeReg(e, fieldOff, R10, size);
	else if (dest == Dest::Mem) storeMem(e, R10, size);
	e.setcc(0 /*O*/, R8);
	e.lahf();
	// ahMask 0xD4 excludes CF: inc/dec do not set host CF, so it must come
	// only from the preserved old flags (preserveMask 0xF72B includes bit 0).
	emitFlags(e, true, 0xF72B, 0xD4);  // preserve CF too
}

void emitTest(Emitter &e, int size) {
	e.regReg(false, size == 16, size == 16 ? 0x85 : 0x84, R11, R10);
	e.lahf();
	emitFlags(e, false, 0xF72A, 0xC4);
}

void emitStoreIp(Emitter &e, uint32_t ip) {
	e.movRegImm(R10, (int32_t)(uint16_t)ip, 16);
	e.memOp(false, true, 0x89, R10, R13, -1, 0, OFF_IP);
}

void emitBlockExit(Emitter &e, int count) {
	e.regReg(true, false, 0x89, RBX, RDI);  // mov rdi, rbx (frame)
	e.movRegImm(RSI, count, 32);            // mov esi, count
	e.callAbs((uintptr_t)(void *)&jitBlockExit);
	e.regReg(false, false, 0x85, RAX, RAX);  // test rax, rax
	int fix = e.jmpRel(true, 0x5);           // jne next
	e.e8(0xC3);                              // ret (nullptr: return to C++)
	e.patchRel(fix, (int)e.b.size());
	e.e8(0xFF); e.e8(0xE0);                  // jmp *rax
}

void emitStackAddr(Emitter &e) {  // r8d = (SS<<4 + SP) & 0xFFFFF, EMS-guarded
	loadReg(e, R8, segField(1), 16);
	e.shiftImm(4 /*SHL*/, R8, 4, 32);
	loadReg(e, R9, reg16Field(4), 16);
	e.regReg(false, false, 0x01, R9, R8);
	e.aluRegImm(4 /*AND*/, R8, 0xFFFFF, 32);
	emsGuard(e);
}

void emitPush(Emitter &e) {  // value in r10
	loadReg(e, R9, reg16Field(4), 16);
	e.aluRegImm(5 /*SUB*/, R9, 2, 16);
	storeReg(e, reg16Field(4), R9, 16);
	emitStackAddr(e);
	storeMem(e, R10, 16);
}

void emitPop(Emitter &e) {  // result in r10
	emitStackAddr(e);
	loadMem(e, R10, 16);
	loadReg(e, R9, reg16Field(4), 16);
	e.aluRegImm(0 /*ADD*/, R9, 2, 16);
	storeReg(e, reg16Field(4), R9, 16);
}

// ---------------------------------------------------------------------------
// Translator
// ---------------------------------------------------------------------------

struct ModRM {
	int mod = 0, reg = 0, rm = 0;
	int32_t disp = 0;
	bool isReg = false;
};

enum class Flow { Continue, EndExit, EndDone, EndFallback };

struct Translator {
	Stjr86Cpu &cpu;
	Emitter &e;
	uint32_t entryLinear;  // linear address of the block entry
	uint32_t entryIp;      // 16-bit CS offset of the block entry
	uint32_t ip;           // current 16-bit CS offset
	int count = 0;
	bool segOv = false;
	uint8_t segOvId = 0;
	bool ipStored = false;

	Translator(Stjr86Cpu &c, Emitter &em, uint32_t linear)
		: cpu(c), e(em), entryLinear(linear),
		  entryIp((uint16_t)(linear - ((uint32_t)c.r.cs << 4))), ip(0) {
		ip = entryIp;
	}

	uint8_t fetch() {
		// Fetch via the linear entry address (CS:IP arithmetic would need
		// the segment base; the block never crosses a segment boundary
		// because far jumps/calls fall back to the interpreter).
		uint8_t v = cpu.readMem8(entryLinear + (ip - entryIp));
		ip++;
		return v;
	}
	uint16_t fetch16() {
		uint16_t lo = fetch();
		uint16_t hi = fetch();
		return (uint16_t)(lo | (hi << 8));
	}

	ModRM decodeModRM() {
		uint8_t m = fetch();
		ModRM r;
		r.mod = m >> 6;
		r.reg = (m >> 3) & 7;
		r.rm = m & 7;
		r.isReg = (r.mod == 3);
		if (!r.isReg) {
			if (r.mod == 1) r.disp = (int8_t)fetch();
			else if (r.mod == 2) r.disp = (int16_t)fetch16();
			else if (r.mod == 0 && r.rm == 6) r.disp = fetch16();
		}
		return r;
	}

	// Effective address into r8d.  leaOnly: 16-bit EA only (no segment).
	void emitEa(const ModRM &m, bool leaOnly) {
		e.regReg(false, false, 0x31, R8, R8);  // xor r8d, r8d
		auto addReg = [&](int idx) {
			loadReg(e, R9, reg16Field(idx), 16);
			e.regReg(false, false, 0x01, R9, R8);
		};
		switch (m.rm) {
		// addReg takes 8086 encoding: 3=BX 5=BP 6=SI 7=DI.
		case 0: addReg(3); addReg(6); break;   // [bx+si]
		case 1: addReg(3); addReg(7); break;   // [bx+di]
		case 2: addReg(5); addReg(6); break;   // [bp+si]
		case 3: addReg(5); addReg(7); break;   // [bp+di]
		case 4: addReg(6); break;              // [si]
		case 5: addReg(7); break;              // [di]
		case 6: if (m.mod != 0) addReg(5); break;  // [bp] / direct
		case 7: addReg(3); break;              // [bx]
		}
		if (m.disp != 0) e.aluRegImm(0 /*ADD*/, R8, m.disp, 32);
		e.aluRegImm(4 /*AND*/, R8, 0xFFFF, 32);
		if (leaOnly) return;
		int segId = segOv ? segOvId : ((m.rm == 2 || m.rm == 3 || (m.rm == 6 && m.mod != 0)) ? 1 : 2);
		loadReg(e, R9, segField(segId), 16);
		e.shiftImm(4 /*SHL*/, R9, 4, 32);
		e.regReg(false, false, 0x01, R9, R8);
		e.aluRegImm(4 /*AND*/, R8, 0xFFFFF, 32);
		emsGuard(e);
	}

	Flow fallback(uint32_t startIp) {
		count--;  // jitStepOne counts this instruction itself
		emitStoreIp(e, startIp);
		e.regReg(true, false, 0x89, RBX, RDI);  // mov rdi, rbx (frame)
		e.callAbs((uintptr_t)(void *)&jitStepOne);
		e.e8(0x84); e.e8(0xC0);  // test al, al
		int fix = e.jmpRel(true, 0x5);  // jne ok
		storeByteMem(e, RBX, (int)offsetof(Stjr86Jit::Frame, stopped), 1);
		e.e8(0xC3);  // ret
		e.patchRel(fix, (int)e.b.size());
		// step() already advanced cpu->ip; the block exit reads it live, so
		// translate() must NOT store a (stale) ip for this case.
		return Flow::EndFallback;
	}
};

void sfOfXor(Emitter &e) {  // r10d = SF ^ OF
	e.memOp(false, false, 0x8B, R10, R13, -1, 0, OFF_FLAGS);
	e.shiftImm(3 /*SHR*/, R10, 7, 32);
	e.aluRegImm(4 /*AND*/, R10, 1, 32);
	e.memOp(false, false, 0x8B, R11, R13, -1, 0, OFF_FLAGS);
	e.shiftImm(3 /*SHR*/, R11, 11, 32);
	e.aluRegImm(4 /*AND*/, R11, 1, 32);
	e.regReg(false, false, 0x31, R11, R10);  // xor r10d, r11d
}

// jcc with inverted condition (jump to fallthrough when NOT taken).
// Returns fixup position of the jcc.
int emitJccInverse(Emitter &e, int cc) {
	switch (cc) {
	case 0x0: e.testRegImm(R9, 0x800); return e.jmpRel(true, 0x4);  // JO -> jz
	case 0x1: e.testRegImm(R9, 0x800); return e.jmpRel(true, 0x5);  // JNO -> jnz
	case 0x2: e.testRegImm(R9, 0x1); return e.jmpRel(true, 0x4);    // JB -> jz
	case 0x3: e.testRegImm(R9, 0x1); return e.jmpRel(true, 0x5);    // JAE -> jnz
	case 0x4: e.testRegImm(R9, 0x40); return e.jmpRel(true, 0x4);   // JE -> jz
	case 0x5: e.testRegImm(R9, 0x40); return e.jmpRel(true, 0x5);   // JNE -> jnz
	case 0x6: e.testRegImm(R9, 0x41); return e.jmpRel(true, 0x4);   // JBE -> jz
	case 0x7: e.testRegImm(R9, 0x41); return e.jmpRel(true, 0x5);   // JA -> jnz
	case 0x8: e.testRegImm(R9, 0x80); return e.jmpRel(true, 0x4);   // JS -> jz
	case 0x9: e.testRegImm(R9, 0x80); return e.jmpRel(true, 0x5);   // JNS -> jnz
	case 0xA: e.testRegImm(R9, 0x4); return e.jmpRel(true, 0x4);    // JP -> jz
	case 0xB: e.testRegImm(R9, 0x4); return e.jmpRel(true, 0x5);    // JNP -> jnz
	case 0xC: sfOfXor(e); e.testRegImm(R10, 1); return e.jmpRel(true, 0x4);  // JL -> jz (SF==OF)
	case 0xD: sfOfXor(e); e.testRegImm(R10, 1); return e.jmpRel(true, 0x5);  // JGE -> jnz
	case 0xE: case 0xF:
		sfOfXor(e);  // r10d = SF^OF
		e.memOp(false, false, 0x8B, R11, R13, -1, 0, OFF_FLAGS);
		e.aluRegImm(4 /*AND*/, R11, 0x40, 32);  // ZF bit
		e.regReg(false, false, 0x09, R10, R11); // r11d |= SF^OF
		e.testRegImm(R11, 1);
		return e.jmpRel(true, cc == 0xE ? 0x4 : 0x5);  // JLE -> jz; JG -> jnz
	}
	return 0;
}

bool isStringOp(uint8_t op) {
	return (op >= 0xA4 && op <= 0xA7) || (op >= 0xAA && op <= 0xAF) ||
	       (op >= 0x6C && op <= 0x6F);
}

Flow decodeOne(Translator &t) {
	uint32_t startIp = t.ip;
	t.segOv = false;
	t.segOvId = 0;
	bool has66 = false;
	uint8_t op;
	for (;;) {
		uint8_t b = t.fetch();
		if (b == 0xF2 || b == 0xF3) continue;  // REP: no-op here (string ops fall back)
		if (b == 0x66) { has66 = true; continue; }
		if (b == 0x26) { t.segOv = true; t.segOvId = 0; continue; }
		if (b == 0x36) { t.segOv = true; t.segOvId = 1; continue; }
		if (b == 0x3E) { t.segOv = true; t.segOvId = 2; continue; }
		if (b == 0xF0) continue;  // LOCK
		if (b == 0x2E) { t.segOv = true; t.segOvId = 3; continue; }
		if (b == 0x64) { t.segOv = true; t.segOvId = 4; continue; }
		if (b == 0x65) { t.segOv = true; t.segOvId = 5; continue; }
		if (b == 0x67) continue;
		op = b;
		break;
	}
	t.count++;
	if (has66 || isStringOp(op)) return t.fallback(startIp);

	switch (op) {
	case 0x88: case 0x89: case 0x8A: case 0x8B: {  // MOV r/m <-> reg
		int size = (op & 1) ? 16 : 8;
		ModRM m = t.decodeModRM();
		if (m.isReg) {
			if (op & 2) {  // 8A/8B: r/m -> reg
				loadReg(t.e, R10, regField(m.rm, size), size);
				storeReg(t.e, regField(m.reg, size), R10, size);
			} else {        // 88/89: reg -> r/m
				loadReg(t.e, R10, regField(m.reg, size), size);
				storeReg(t.e, regField(m.rm, size), R10, size);
			}
		} else {
			t.emitEa(m, false);
			if (op & 2) { loadMem(t.e, R10, size); storeReg(t.e, regField(m.reg, size), R10, size); }
			else { loadReg(t.e, R10, regField(m.reg, size), size); storeMem(t.e, R10, size); }
		}
		return Flow::Continue;
	}
	case 0x8C: case 0x8E: {  // MOV seg <-> r/m16
		ModRM m = t.decodeModRM();
		int field = segRegField(m.reg);
		if (op == 0x8C) {  // r/m <- seg
			loadReg(t.e, R10, field, 16);
			if (m.isReg) storeReg(t.e, reg16Field(m.rm), R10, 16);
			else { t.emitEa(m, false); storeMem(t.e, R10, 16); }
		} else {  // seg <- r/m
			if (m.isReg) loadReg(t.e, R10, reg16Field(m.rm), 16);
			else { t.emitEa(m, false); loadMem(t.e, R10, 16); }
			storeReg(t.e, field, R10, 16);
		}
		return Flow::Continue;
	}
	case 0xAC: case 0xAD: {  // LODSB / LODSW from DS:SI (flags unchanged)
		int size = (op == 0xAD) ? 16 : 8;
		t.e.regReg(false, false, 0x31, R8, R8);  // xor r8d, r8d
		loadReg(t.e, R9, reg16Field(6), 16);  // SI
		t.e.regReg(false, false, 0x01, R9, R8);  // r8 += SI
		loadReg(t.e, R9, segField(2), 16);  // DS
		t.e.shiftImm(4, R9, 4, 32);  // DS << 4
		t.e.regReg(false, false, 0x01, R9, R8);  // r8 += DS*16
		t.e.aluRegImm(4, R8, 0xFFFFF, 32);  // & 0xFFFFF
		emsGuard(t.e);
		loadMem(t.e, R10, size);
		if (size == 16) {
			storeReg(t.e, reg16Field(0), R10, 16);
		} else {  // AL only: preserve AH
			loadReg(t.e, R11, reg16Field(0), 16);
			t.e.aluRegImm(4, R11, 0xFF00, 32);  // AH only
			t.e.regReg(false, false, 0x09, R10, R11);  // or r11d, r10d (low byte)
			storeReg(t.e, reg16Field(0), R11, 16);
		}
		// SI += DF ? -size : +size
		loadReg(t.e, R10, reg16Field(6), 16);
		t.e.memOp(false, false, 0x8B, R9, R13, -1, 0, OFF_FLAGS);
		t.e.testRegImm(R9, 0x400);  // DF
		int fixSub = t.e.jmpRel(true, 0x5);  // jnz -> sub (DF set)
		t.e.aluRegImm(0, R10, size, 32);  // add
		int fixSkip = t.e.jmpRel(false, 0);  // jmp over sub
		t.e.patchRel(fixSub, (int)t.e.b.size());
		t.e.aluRegImm(5, R10, size, 32);  // sub
		t.e.patchRel(fixSkip, (int)t.e.b.size());
		storeReg(t.e, reg16Field(6), R10, 16);
		return Flow::Continue;
	}
	case 0xF6: case 0xF7: {  // GRP3: only /4 MUL translated; others fall back
		ModRM m = t.decodeModRM();
		if (m.reg != 4) return t.fallback(startIp);
		int size = (op == 0xF7) ? 16 : 8;
		t.e.regReg(false, false, 0x31, R10, R10);  // xor r10d, r10d (zero-extend)
		loadReg(t.e, R10, reg16Field(0), size);  // AL/AX
		t.e.regReg(false, false, 0x31, R11, R11);  // xor r11d, r11d
		if (m.isReg) loadReg(t.e, R11, regField(m.rm, size), size);
		else { t.emitEa(m, false); loadMem(t.e, R11, size); }
		t.e.regReg(true, false, 0x89, R10, RAX);  // mov eax, r10d
		t.e.rex(true, false, false, (R11 >> 3) & 1);
		t.e.e8(0xF7); t.e.modrm(3, 4, R11);  // mul r11d (RAX = low32, RDX = high32)
		if (size == 16) {
			storeReg(t.e, reg16Field(0), RAX, 16);  // AX = low16
			t.e.regReg(true, false, 0x89, RAX, R10);  // r10d = eax
			t.e.shiftImm(3, R10, 16, 32);  // >> 16
			storeReg(t.e, reg16Field(2), R10, 16);  // DX = high16
		} else {
			storeReg(t.e, reg16Field(0), RAX, 16);  // AX = product
		}
		// Flags (DOSBox quirks): CF = OF = (high part != 0), ZF = (low result == 0),
		// SF/PF/AF preserved.  Compute from the product in RAX.
		if (size == 16) {
			t.e.regReg(true, false, 0x89, RAX, R8);  // r8d = eax
			t.e.shiftImm(3, R8, 16, 32);  // high16
			t.e.aluRegImm(4, R8, 0xFFFF, 32);
			t.e.regReg(false, false, 0x85, R8, R8);  // test r8d, r8d
			t.e.setcc(5, R9);  // CF/OF byte
			t.e.e8(0x66); t.e.e8(0x85); t.e.modrm(3, 0, 0);  // test ax, ax
			t.e.setcc(4, R10);  // ZF byte
		} else {
			t.e.regReg(true, false, 0x89, RAX, R8);
			t.e.shiftImm(3, R8, 8, 32);  // high8
			t.e.aluRegImm(4, R8, 0xFF, 32);
			t.e.regReg(false, false, 0x85, R8, R8);
			t.e.setcc(5, R9);
			t.e.e8(0x84); t.e.modrm(3, 0, 0);  // test al, al
			t.e.setcc(4, R10);
		}
		t.e.memOp(false, false, 0x8B, R11, R13, -1, 0, OFF_FLAGS);  // R11 = old flags
		t.e.aluRegImm(4, R11, 0xF7BE, 32);  // preserve SF/PF/AF + reserved
		t.e.aluRegImm(4, R9, 0xFF, 32);
		t.e.aluRegImm(4, R10, 0xFF, 32);
		t.e.regReg(false, false, 0x09, R9, R11);  // CF
		t.e.shiftImm(4, R9, 11, 32);
		t.e.regReg(false, false, 0x09, R9, R11);  // OF
		t.e.shiftImm(4, R10, 6, 32);
		t.e.regReg(false, false, 0x09, R10, R11);  // ZF
		t.e.memOp(false, true, 0x89, R11, R13, -1, 0, OFF_FLAGS);
		return Flow::Continue;
	}
	case 0xD0: case 0xD1: case 0xD2: case 0xD3: {  // GRP2 shifts: SHL/SHR only
		ModRM m = t.decodeModRM();
		int kind = m.reg;
		if (kind != 4 && kind != 5 && kind != 6) return t.fallback(startIp);
		bool left = (kind == 4 || kind == 6);
		int size = (op & 1) ? 16 : 8;
		// Operand into R10 (zero-extended), orig into R9.
		t.e.regReg(false, false, 0x31, R10, R10);
		if (m.isReg) loadReg(t.e, R10, regField(m.rm, size), size);
		else { t.emitEa(m, false); loadMem(t.e, R10, size); }
		t.e.regReg(true, false, 0x89, R10, R9);  // r9d = orig
		// Count into R11 (& 0x1f).
		t.e.regReg(false, false, 0x31, R11, R11);
		if (op & 2) {  // D2/D3: by CL
			loadReg(t.e, R11, reg8Field(1), 8);  // CL
			t.e.aluRegImm(4, R11, 0x1F, 32);
		} else {
			t.e.aluRegImm(0, R11, 1, 32);  // count = 1
		}
		int fixSkip = -1;
		if (op & 2) {  // only the CL form can be zero: skip if count == 0
			t.e.regReg(false, false, 0x85, R11, R11);
			fixSkip = t.e.jmpRel(true, 0x4);  // jz -> skip
		}
		// Shift R10 by CL (count in RCX).  66 prefix precedes REX.
		t.e.regReg(true, false, 0x89, R11, RCX);  // mov ecx, r11d
		if (size == 16) t.e.e8(0x66);
		t.e.rex(false, false, false, true);  // REX.B for R10
		t.e.e8(0xD3);
		t.e.modrm(3, left ? 4 : 5, R10);  // shl/shr r10, cl
		t.e.setcc(2, R8);  // CF -> r8b (host CF matches DOSBox for SHL/SHR)
		// Store result back.
		if (m.isReg) storeReg(t.e, regField(m.rm, size), R10, size);
		else storeMem(t.e, R10, size);
		// OF into DL: SHL -> (res ^ orig) & sign; SHR -> (count==1 && orig >= sign).
		t.e.regReg(false, false, 0x31, RDX, RDX);  // OF = 0
		if (left) {
			t.e.regReg(true, false, 0x89, R10, RDX);  // edx = res
			t.e.regReg(false, false, 0x31, R9, RDX);  // xor edx, r9d
			t.e.testRegImm(RDX, size == 16 ? 0x8000 : 0x80);
			t.e.setcc(5, RDX);  // OF byte in DL
		} else {
			t.e.aluRegImm(7, R11, 1, 32);  // cmp count, 1
			int fixOf = t.e.jmpRel(true, 0x5);  // jne -> OF stays 0
			t.e.testRegImm(R9, size == 16 ? 0x8000 : 0x80);
			t.e.setcc(5, RDX);  // OF = (orig >= sign)
			t.e.patchRel(fixOf, (int)t.e.b.size());
		}
		// ZF/SF/PF from res (R10, zero-extended to the operand width).
		t.e.regReg(false, false, 0x85, R10, R10);
		t.e.setcc(4, R9);  // ZF byte
		t.e.setcc(8, R10);  // SF byte (cc 8 = S)
		t.e.setcc(0xA, RAX);  // PF byte (cc A = P, parity of low byte)
		// Assemble: preserve reserved bits only; AF = 1 (count != 0).
		t.e.memOp(false, false, 0x8B, R11, R13, -1, 0, OFF_FLAGS);
		t.e.aluRegImm(4, R11, 0xF72A, 32);  // preserve reserved only
		t.e.aluRegImm(4, R8, 0xFF, 32);   // CF byte
		t.e.aluRegImm(4, R9, 0xFF, 32);   // ZF byte
		t.e.aluRegImm(4, R10, 0xFF, 32);  // SF byte
		t.e.aluRegImm(4, RDX, 0xFF, 32);  // OF byte
		t.e.aluRegImm(4, RAX, 0xFF, 32);  // PF byte
		t.e.regReg(false, false, 0x09, R8, R11);  // CF
		t.e.shiftImm(4, RAX, 2, 32);
		t.e.regReg(false, false, 0x09, RAX, R11);  // PF
		t.e.aluRegImm(0, R11, 0x10, 32);  // AF = 1
		t.e.shiftImm(4, R9, 6, 32);
		t.e.regReg(false, false, 0x09, R9, R11);  // ZF
		t.e.shiftImm(4, R10, 7, 32);
		t.e.regReg(false, false, 0x09, R10, R11);  // SF
		t.e.shiftImm(4, RDX, 11, 32);
		t.e.regReg(false, false, 0x09, RDX, R11);  // OF
		t.e.memOp(false, true, 0x89, R11, R13, -1, 0, OFF_FLAGS);
		if (fixSkip >= 0) t.e.patchRel(fixSkip, (int)t.e.b.size());
		return Flow::Continue;
	}
	case 0x84: case 0x85: {  // TEST r/m, reg
		int size = (op & 1) ? 16 : 8;
		ModRM m = t.decodeModRM();
		if (m.isReg) {
			loadReg(t.e, R10, regField(m.rm, size), size);
			loadReg(t.e, R11, regField(m.reg, size), size);
		} else {
			t.emitEa(m, false);
			loadMem(t.e, R10, size);
			loadReg(t.e, R11, regField(m.reg, size), size);
		}
		emitTest(t.e, size);
		return Flow::Continue;
	}
	case 0x86: case 0x87: {  // XCHG r/m, reg
		int size = (op & 1) ? 16 : 8;
		ModRM m = t.decodeModRM();
		if (m.isReg) {
			loadReg(t.e, R10, regField(m.rm, size), size);
			loadReg(t.e, R11, regField(m.reg, size), size);
			storeReg(t.e, regField(m.rm, size), R11, size);
			storeReg(t.e, regField(m.reg, size), R10, size);
		} else {
			t.emitEa(m, false);
			loadMem(t.e, R10, size);
			loadReg(t.e, R11, regField(m.reg, size), size);
			storeMem(t.e, R11, size);
			storeReg(t.e, regField(m.reg, size), R10, size);
		}
		return Flow::Continue;
	}
	case 0x8D: {  // LEA
		ModRM m = t.decodeModRM();
		if (m.isReg) return t.fallback(startIp);
		t.emitEa(m, true);
		storeReg(t.e, reg16Field(m.reg), R8, 16);
		return Flow::Continue;
	}
	case 0x8F: {  // POP r/m16
		ModRM m = t.decodeModRM();
		if (m.reg != 0) return t.fallback(startIp);
		emitPop(t.e);
		if (m.isReg) storeReg(t.e, reg16Field(m.rm), R10, 16);
		else { t.emitEa(m, false); storeMem(t.e, R10, 16); }
		return Flow::Continue;
	}
	case 0x80: case 0x81: case 0x83: {  // ALU r/m, imm
		int size = (op == 0x80) ? 8 : 16;
		ModRM m = t.decodeModRM();
		int32_t imm = (op == 0x80) ? t.fetch() : (op == 0x81) ? t.fetch16() : (int8_t)t.fetch();
		if (m.isReg) {
			loadReg(t.e, R10, regField(m.rm, size), size);
			t.e.movRegImm(R11, imm, size);
			emitAlu(t.e, m.reg, size, m.reg == 7 ? Dest::None : Dest::Reg, regField(m.rm, size));
		} else {
			t.emitEa(m, false);
			loadMem(t.e, R10, size);
			t.e.movRegImm(R11, imm, size);
			emitAlu(t.e, m.reg, size, m.reg == 7 ? Dest::None : Dest::Mem, 0);
		}
		return Flow::Continue;
	}
	case 0xC6: case 0xC7: {  // MOV r/m, imm
		int size = (op & 1) ? 16 : 8;
		ModRM m = t.decodeModRM();
		int32_t imm = size == 16 ? t.fetch16() : t.fetch();
		if (m.isReg) {
			t.e.movRegImm(R10, imm, size);
			storeReg(t.e, regField(m.rm, size), R10, size);
		} else {
			t.emitEa(m, false);
			t.e.movRegImm(R10, imm, size);
			storeMem(t.e, R10, size);
		}
		return Flow::Continue;
	}
	case 0xFE: {  // INC/DEC r/m8
		ModRM m = t.decodeModRM();
		if (m.reg > 1) return t.fallback(startIp);
		if (m.isReg) {
			loadReg(t.e, R10, reg8Field(m.rm), 8);
			emitIncDec(t.e, 8, m.reg == 0, Dest::Reg, reg8Field(m.rm));
		} else {
			t.emitEa(m, false);
			loadMem(t.e, R10, 8);
			emitIncDec(t.e, 8, m.reg == 0, Dest::Mem, 0);
		}
		return Flow::Continue;
	}
	case 0xFF: {
		ModRM m = t.decodeModRM();
		if (m.reg == 0 || m.reg == 1) {  // INC/DEC r/m16
			if (m.isReg) {
				loadReg(t.e, R10, reg16Field(m.rm), 16);
				emitIncDec(t.e, 16, m.reg == 0, Dest::Reg, reg16Field(m.rm));
			} else {
				t.emitEa(m, false);
				loadMem(t.e, R10, 16);
				emitIncDec(t.e, 16, m.reg == 0, Dest::Mem, 0);
			}
		} else if (m.reg == 6) {  // PUSH r/m16
			if (m.isReg) loadReg(t.e, R10, reg16Field(m.rm), 16);
			else { t.emitEa(m, false); loadMem(t.e, R10, 16); }
			emitPush(t.e);
		} else if (m.reg == 7) {  // POP r/m16
			emitPop(t.e);
			if (m.isReg) storeReg(t.e, reg16Field(m.rm), R10, 16);
			else { t.emitEa(m, false); storeMem(t.e, R10, 16); }
		} else return t.fallback(startIp);
		return Flow::Continue;
	}
	case 0x90: return Flow::Continue;  // NOP
	case 0xF4: {  // HLT
		emitStoreIp(t.e, t.ip);
		storeByteMem(t.e, R13, OFF_HALTED, 1);
		storeByteMem(t.e, RBX, (int)offsetof(Stjr86Jit::Frame, stopped), 1);
		t.e.e8(0xC3);  // ret
		return Flow::EndDone;
	}
	case 0xEB: t.ip += (int8_t)t.fetch(); return Flow::EndExit;  // JMP rel8
	case 0xE9: t.ip += (int16_t)t.fetch16(); return Flow::EndExit;  // JMP rel16
	case 0xE8: {  // CALL rel16
		int32_t rel = (int16_t)t.fetch16();
		t.e.movRegImm(R10, (int32_t)(uint16_t)t.ip, 16);
		emitPush(t.e);
		t.ip += rel;
		return Flow::EndExit;
	}
	case 0xC3: {  // RET
		emitPop(t.e);
		t.e.memOp(false, true, 0x89, R10, R13, -1, 0, OFF_IP);
		t.ipStored = true;
		return Flow::EndExit;
	}
	case 0xC2: {  // RET imm16
		int32_t imm = t.fetch16();
		emitPop(t.e);
		t.e.memOp(false, true, 0x89, R10, R13, -1, 0, OFF_IP);
		loadReg(t.e, R9, reg16Field(4), 16);
		t.e.aluRegImm(0 /*ADD*/, R9, imm, 16);
		storeReg(t.e, reg16Field(4), R9, 16);
		t.ipStored = true;
		return Flow::EndExit;
	}
	case 0xA8: case 0xA9: {  // TEST AL/AX, imm
		int size = (op & 1) ? 16 : 8;
		int32_t imm = size == 16 ? t.fetch16() : t.fetch();
		loadReg(t.e, R10, size == 16 ? reg16Field(0) : reg8Field(0), size);
		t.e.movRegImm(R11, imm, size);
		emitTest(t.e, size);
		return Flow::Continue;
	}
	default: break;
	}

	// ALU r/m,reg / reg,r/m (00-3B, excluding immediate forms 04/05, 0C/0D, ...)
	if (op <= 0x3B && (op & 7) < 4) {
		int kind = (op >> 3) & 7;
		int size = (op & 1) ? 16 : 8;
		bool regDest = (op & 2) != 0;
		ModRM m = t.decodeModRM();
		if (m.isReg) {
			if (regDest) {
				loadReg(t.e, R10, regField(m.reg, size), size);
				loadReg(t.e, R11, regField(m.rm, size), size);
				emitAlu(t.e, kind, size, Dest::Reg, regField(m.reg, size));
			} else {
				loadReg(t.e, R10, regField(m.rm, size), size);
				loadReg(t.e, R11, regField(m.reg, size), size);
				emitAlu(t.e, kind, size, Dest::Reg, regField(m.rm, size));
			}
		} else {
			t.emitEa(m, false);
			if (regDest) {
				loadMem(t.e, R11, size);
				loadReg(t.e, R10, regField(m.reg, size), size);
				emitAlu(t.e, kind, size, Dest::Reg, regField(m.reg, size));
			} else {
				loadMem(t.e, R10, size);
				loadReg(t.e, R11, regField(m.reg, size), size);
				// CMP (kind 7) must not store: storeMem's jitStoreHook call
				// clobbers the host flags before lahf captures them.
				emitAlu(t.e, kind, size, kind == 7 ? Dest::None : Dest::Mem, 0);
			}
		}
		return Flow::Continue;
	}
	// Immediate ALU AL/AX (04/05, 0C/0D, 14/15, 1C/1D, 24/25, 2C/2D, 34/35, 3C/3D)
	if (op <= 0x3D && ((op & 7) == 4 || (op & 7) == 5)) {
		int kind = (op >> 3) & 7;
		int size = (op & 1) ? 16 : 8;
		int32_t imm = size == 16 ? t.fetch16() : t.fetch();
		loadReg(t.e, R10, size == 16 ? reg16Field(0) : reg8Field(0), size);
		t.e.movRegImm(R11, imm, size);
		emitAlu(t.e, kind, size, kind == 7 ? Dest::None : Dest::Reg,
		        size == 16 ? reg16Field(0) : reg8Field(0));
		return Flow::Continue;
	}
	if (op >= 0x40 && op <= 0x4F) {  // INC/DEC reg16
		int idx = op & 7;
		loadReg(t.e, R10, reg16Field(idx), 16);
		emitIncDec(t.e, 16, op < 0x48, Dest::Reg, reg16Field(idx));
		return Flow::Continue;
	}
	if (op >= 0x50 && op <= 0x57) {  // PUSH reg16
		loadReg(t.e, R10, reg16Field(op & 7), 16);
		emitPush(t.e);
		return Flow::Continue;
	}
	if (op >= 0x58 && op <= 0x5F) {  // POP reg16
		emitPop(t.e);
		storeReg(t.e, reg16Field(op & 7), R10, 16);
		return Flow::Continue;
	}
	if (op >= 0xB8 && op <= 0xBF) {  // MOV reg16, imm16
		int32_t imm = t.fetch16();
		t.e.movRegImm(R10, imm, 16);
		storeReg(t.e, reg16Field(op & 7), R10, 16);
		return Flow::Continue;
	}
	if (op >= 0x70 && op <= 0x7F) {  // Jcc rel8
		int32_t rel = (int8_t)t.fetch();
		uint32_t target = (uint16_t)(t.ip + rel);
		t.e.memOp(false, false, 0x8B, R9, R13, -1, 0, OFF_FLAGS);
		int fix = emitJccInverse(t.e, op & 0xF);
		emitStoreIp(t.e, target);
		emitBlockExit(t.e, t.count);
		t.e.patchRel(fix, (int)t.e.b.size());
		return Flow::Continue;
	}
	return t.fallback(startIp);
}

} // namespace

// CPU write hook (declared in stjr86jit.h): flush blocks over written code.
void stjr86JitWriteHook(uint32_t addr) {
	if (g_jit) g_jit->invalidate(addr);
}

// ---------------------------------------------------------------------------
// Stjr86Jit
// ---------------------------------------------------------------------------

Stjr86Jit::Stjr86Jit() {
	_cacheSize = 8u << 20;
	_codeBase = (uint8_t *)mmap(nullptr, _cacheSize, PROT_READ | PROT_WRITE | PROT_EXEC,
	                            MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	if (_codeBase == MAP_FAILED) { _disabled = true; return; }
	_entryStub = (uint8_t *)mmap(nullptr, 4096, PROT_READ | PROT_WRITE | PROT_EXEC,
	                             MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	if (_entryStub == MAP_FAILED) { _disabled = true; return; }
	Emitter e;
	e.regReg(true, false, 0x89, RDI, RBX);   // mov rbx, rdi (frame)
	e.regReg(true, false, 0x89, RSI, R13);   // mov r13, rsi (cpu)
	e.memOp(true, false, 0x8B, R12, RSI, -1, 0, OFF_MEM);  // mov r12, [rsi+_mem]
	e.e8(0xFF); e.e8(0xD2);                   // call *rdx (first block)
	e.e8(0xC3);                               // ret
	memcpy(_entryStub, e.b.data(), e.b.size());
	__builtin___clear_cache(_entryStub, _entryStub + e.b.size());
}

Stjr86Jit::~Stjr86Jit() {
	if (_entryStub) munmap(_entryStub, 4096);
	if (_codeBase) munmap(_codeBase, _cacheSize);
	if (g_jit == this) g_jit = nullptr;
}

Stjr86Jit::Block *Stjr86Jit::lookup(uint32_t linear) {
	auto it = _blocks.find(linear);
	return it == _blocks.end() ? nullptr : &it->second;
}

Stjr86Jit::Block *Stjr86Jit::translate(Stjr86Cpu &cpu, uint32_t linear) {
	if (linear >= 0xA0000 || linear >= 0xF0000) return nullptr;
	Emitter e;
	Translator t(cpu, e, linear);
	Flow flow = Flow::Continue;
	while (flow == Flow::Continue && t.count < 64) flow = decodeOne(t);
	if (flow != Flow::EndDone) {
		if (flow == Flow::EndExit && !t.ipStored) emitStoreIp(e, t.ip);
		emitBlockExit(e, t.count);
	}
	if (_cacheUsed + e.b.size() > _cacheSize) {
		flushAll();
		if (e.b.size() > _cacheSize) return nullptr;
	}
	uint8_t *dst = _codeBase + _cacheUsed;
	memcpy(dst, e.b.data(), e.b.size());
	__builtin___clear_cache(dst, dst + e.b.size());
	_cacheUsed += e.b.size();
	Block &b = _blocks[linear];
	b.code = dst;
	b.size = e.b.size();
	b.linear = linear;
	b.guestLen = (uint32_t)(t.ip - (linear & 0xFFFF));
	b.instrCount = (uint16_t)t.count;
	// Register the block under every page its guest range spans.
	if (!_pagesReady) { _pages.assign(8192, {}); _codeBitmap.assign(8192, {}); _pagesReady = true; }
	// Mark the block's bytes in the code bitmap (per page, byte offsets).
	for (uint32_t a = linear; a < linear + b.guestLen; a++)
		_codeBitmap[a >> 12][(a & 0xFFF) >> 6] |= (1ULL << (a & 0x3F));
	uint32_t firstPage = linear >> 12;
	uint32_t lastPage = (linear + b.guestLen - 1) >> 12;
	for (uint32_t p = firstPage; p <= lastPage; p++) {
		auto &v = _pages[p];
		bool dup = false;
		for (auto &e : v) if (e.first == linear) { dup = true; break; }
		if (!dup) v.emplace_back(linear, b.guestLen);
	}
	return &b;
}

int Stjr86Jit::run(Stjr86Cpu &cpu, int maxInstr, uint32_t &ipMin, uint32_t &ipMax, bool *stopped) {
	if (_disabled || cpu.halted) return -1;
	if (cpu.r.cs == 0xF000) return -2;
	uint32_t linear = cpu.segOff(cpu.r.cs, (uint16_t)cpu.ip);
	Block *b = lookup(linear);
	if (!b) b = translate(cpu, linear);
	if (!b) return -1;
	Frame frame;
	frame.cpu = &cpu;
	frame.budget = maxInstr;
	frame.ipMin = ipMin;
	frame.ipMax = ipMax;
	g_jit = this;
	typedef void (*EntryFn)(Frame *, Stjr86Cpu *, uint8_t *);
	((EntryFn)_entryStub)(&frame, &cpu, b->code);
	g_jit = nullptr;
	ipMin = frame.ipMin;
	ipMax = frame.ipMax;
	if (frame.f000) return -2;
	if (frame.declined) return -1;
	if (stopped) *stopped = frame.stopped;
	return frame.executed;
}

void Stjr86Jit::invalidate(uint32_t addr) {
	// Only blocks in the written 4K page can contain the address; the code
	// bitmap rejects the (overwhelmingly common) data/stack stores in O(1).
	if (!_pagesReady) return;
	uint32_t page = addr >> 12;
	if (page >= _pages.size()) return;
	if (!(_codeBitmap[page][(addr & 0xFFF) >> 6] & (1ULL << (addr & 0x3F)))) return;
	for (auto &e : _pages[page]) {
		if (e.first <= addr && addr < e.first + e.second) _blocks.erase(e.first);
	}
}

void Stjr86Jit::flushAll() {
	_blocks.clear();
	for (auto &v : _pages) v.clear();
	for (auto &bm : _codeBitmap) bm.fill(0);
	_cacheUsed = 0;
}

} // namespace Startrek
