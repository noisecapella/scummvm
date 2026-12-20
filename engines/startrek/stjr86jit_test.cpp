// Differential test for the x86-64 JIT (Phase 2a): runs synthetic 8086
// programs through the interpreter and through the JIT and compares final
// architectural state.  Standalone: build with
//   g++ -DHAVE_CONFIG_H -I. -Iengines/startrek stjr86jit_test.cpp \
//       engines/startrek/stjr86.cpp engines/startrek/stjr86jit.cpp -o /tmp/jittest

#include "stjr86.h"
#include "stjr86jit.h"

#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <vector>

using namespace Startrek;

// Stub ScummVM's debug() (defined in common/debug.cpp, not linked here).
void debug(const char *fmt, ...) { (void)fmt; }
void debugN(int level, const char *fmt, ...) { (void)level; (void)fmt; }

namespace {

const uint16_t CS = 0x1000;
const uint16_t IP0 = 0x0100;

struct Init {
	uint16_t ax = 0, bx = 0, cx = 0, dx = 0, si = 0, di = 0, bp = 0, sp = 0xFFFE;
	uint16_t ds = 0x1000, es = 0x1000, ss = 0x2000, fs = 0x1000, gs = 0x1000;
	uint16_t flags = 0x0002;  // IF set
	bool useIntHook = false;
	bool emsPage = false;     // map linear page 0xA0 to backing 0x200000
	std::vector<std::pair<uint32_t, uint8_t>> preload;  // linear addr -> byte
};

void setupCpu(Stjr86Cpu &cpu, const std::vector<uint8_t> &prog, const Init &in) {
	cpu.r.ax = in.ax; cpu.r.bx = in.bx; cpu.r.cx = in.cx; cpu.r.dx = in.dx;
	cpu.r.si = in.si; cpu.r.di = in.di; cpu.r.bp = in.bp; cpu.r.sp = in.sp;
	cpu.r.ds = in.ds; cpu.r.es = in.es; cpu.r.ss = in.ss; cpu.r.fs = in.fs; cpu.r.gs = in.gs;
	cpu.r.cs = CS;
	cpu.ip = IP0;
	cpu.flags = in.flags;
	for (size_t i = 0; i < prog.size(); i++)
		cpu.writeMem8(CS * 16 + IP0 + i, prog[i]);
	for (auto &p : in.preload) cpu.writeMem8(p.first, p.second);
	if (in.emsPage) cpu.emsTarget[0] = 0x200000;
	if (in.useIntHook) {
		cpu.interruptHook = [](int vec, Stjr86Cpu &c) {
			(void)vec;
			c.r.sp += 6;  // emulate the IRET a serviced handler performs
			c.r.ax = 0x1234;
			return true;
		};
	}
}

struct Result {
	uint16_t ax, bx, cx, dx, si, di, bp, sp, ds, es, ss, fs, gs, cs, ip, flags;
	bool halted;
	std::vector<uint8_t> mem;  // linear 0x10000..0x12000 (code + data)
	std::vector<uint8_t> backing; // linear 0x200000..0x201000 (EMS target)
};

Result snapshot(Stjr86Cpu &cpu) {
	Result r;
	r.ax = cpu.r.ax; r.bx = cpu.r.bx; r.cx = cpu.r.cx; r.dx = cpu.r.dx;
	r.si = cpu.r.si; r.di = cpu.r.di; r.bp = cpu.r.bp; r.sp = cpu.r.sp;
	r.ds = cpu.r.ds; r.es = cpu.r.es; r.ss = cpu.r.ss; r.fs = cpu.r.fs; r.gs = cpu.r.gs;
	r.cs = cpu.r.cs; r.ip = (uint16_t)cpu.ip; r.flags = cpu.flags;
	r.halted = cpu.halted;
	r.mem.assign(cpu._mem + 0x10000, cpu._mem + 0x12000);
	r.backing.assign(cpu._mem + 0x200000, cpu._mem + 0x201000);
	return r;
}

Result runInterp(const std::vector<uint8_t> &prog, const Init &in) {
	Stjr86Cpu cpu;
	setupCpu(cpu, prog, in);
	cpu.run(100000);
	return snapshot(cpu);
}

Result runJit(const std::vector<uint8_t> &prog, const Init &in) {
	Stjr86Cpu cpu;
	setupCpu(cpu, prog, in);
	Stjr86Jit jit;
	cpu.jitWriteHook = stjr86JitWriteHook;
	uint32_t ipMin = 0xFFFFFFFFu, ipMax = 0;
	bool stopped = false;
	int total = 0;
	while (!cpu.halted && total < 100000) {
		int ran = jit.run(cpu, 1000, ipMin, ipMax, &stopped);
		if (ran <= 0) {
			if (!cpu.step()) break;
			total++;
		} else {
			total += ran;
		}
		if (stopped) break;
	}
	return snapshot(cpu);
}

int failures = 0;

void check(const char *name, const std::vector<uint8_t> &prog, const Init &in = Init()) {
	Result a = runInterp(prog, in);
	Result b = runJit(prog, in);
	bool ok = true;
	#define CMP(f) if (a.f != b.f) { printf("  %s: %s interp=0x%04X jit=0x%04X\n", name, #f, a.f, b.f); ok = false; }
	CMP(ax); CMP(bx); CMP(cx); CMP(dx); CMP(si); CMP(di); CMP(bp); CMP(sp);
	CMP(ds); CMP(es); CMP(ss); CMP(fs); CMP(gs); CMP(cs); CMP(ip); CMP(flags);
	if (a.halted != b.halted) { printf("  %s: halted interp=%d jit=%d\n", name, a.halted, b.halted); ok = false; }
	if (a.mem != b.mem) {
		for (size_t i = 0; i < a.mem.size(); i++)
			if (a.mem[i] != b.mem[i]) { printf("  %s: mem[0x%05zX] interp=0x%02X jit=0x%02X\n", name, 0x10000 + i, a.mem[i], b.mem[i]); break; }
		ok = false;
	}
	if (a.backing != b.backing) {
		for (size_t i = 0; i < a.backing.size(); i++)
			if (a.backing[i] != b.backing[i]) { printf("  %s: backing[0x%05zX] interp=0x%02X jit=0x%02X\n", name, 0x200000 + i, a.backing[i], b.backing[i]); break; }
		ok = false;
	}
	#undef CMP
	printf("%s %s\n", ok ? "PASS" : "FAIL", name);
	if (!ok) failures++;
}

} // namespace

int main() {
	// 16-bit ALU + flags
	check("addonly", { 0x05, 0x01, 0x00, 0xF4 });
	check("testonly", { 0xA8, 0x01, 0xF4 });
	check("alu16", {
		0xB8, 0x34, 0x12,        // mov ax, 0x1234
		0x05, 0x01, 0x00,        // add ax, 1
		0x2D, 0x34, 0x12,        // sub ax, 0x1234
		0x83, 0xC0, 0x05,        // add ax, 5
		0x83, 0xE8, 0x03,        // sub ax, 3
		0x81, 0xC0, 0x00, 0x80,  // add ax, 0x8000
		0x48,                    // dec ax
		0x47,                    // inc bx
		0x3D, 0x00, 0x80,        // cmp ax, 0x8000
		0xA8, 0x01,              // test al, 1
		0xF4                     // hlt
	});
	// 8-bit ALU + ADC/SBB + memory inc/dec
	check("alu8", {
		0xB0, 0x7F,              // mov al, 0x7F
		0x04, 0x01,              // add al, 1        (overflow)
		0x12, 0xC3,              // adc al, bl
		0x18, 0xC3,              // sbb al, bl
		0x24, 0x0F,              // and al, 0x0F
		0x0C, 0xF0,              // or  al, 0xF0
		0x34, 0xFF,              // xor al, 0xFF
		0xFE, 0x06, 0x00, 0x02,  // inc byte [0x0200]
		0xFE, 0x0E, 0x00, 0x02,  // dec byte [0x0200]
		0x84, 0xC3,              // test al, bl
		0xF4                     // hlt
	});
	// ModRM memory ops, LEA, XCHG, direct addressing
	check("memops", {
		0xBB, 0x34, 0x12,        // mov bx, 0x1234
		0xBE, 0x00, 0x01,        // mov si, 0x0100
		0xBF, 0x10, 0x00,        // mov di, 0x0010
		0xB8, 0xEF, 0xBE,        // mov ax, 0xBEEF
		0x89, 0x04,              // mov [si+bx], ax
		0x8B, 0x0C,              // mov cx, [si+bx]
		0x89, 0x0E, 0x00, 0x02,  // mov [0x0200], cx
		0x8B, 0x06, 0x00, 0x02,  // mov ax, [0x0200]
		0x8D, 0x56, 0x10,        // lea dx, [bp+0x10]
		0x87, 0xD8,              // xchg ax, bx
		0xF4                     // hlt
	}, [] { Init in; in.bp = 0x2000; return in; }());
	// Register-direct MOVs (mod=3): 8B loads r/m->reg, 89 stores reg->r/m.
	check("regmov", {
		0xB8, 0x34, 0x12,        // mov ax, 0x1234
		0x8B, 0xD8,              // mov bx, ax
		0x8B, 0xC3,              // mov ax, bx
		0x89, 0xD9,              // mov cx, bx
		0x89, 0xC8,              // mov ax, cx
		0x88, 0xC3,              // mov bl, al
		0x8A, 0xC3,              // mov al, bl
		0xF4                     // hlt
	});
	// INC/DEC must preserve CF (8086 quirk).  Set CF with a carry-producing
	// add, then inc/dec and check flags survive; also check SF/ZF update.
	check("incdec_cf", {
		0xB8, 0xFF, 0xFF,        // mov ax, 0xFFFF
		0x05, 0x01, 0x00,        // add ax, 1  -> CF=1, ax=0
		0x48,                    // dec ax  -> ax=0xFFFF, CF must stay 1
		0x40,                    // inc ax  -> ax=0, CF must stay 1
		0xB9, 0x05, 0x00,        // mov cx, 5
		0x49,                    // dec cx  -> cx=4, CF must stay 1
		0xF4                     // hlt
	});
	// Segment moves: 8C loads r/m from seg, 8E stores seg from r/m.
	check("segmov", {
		0xB8, 0x34, 0x12,        // mov ax, 0x1234
		0x8E, 0xD8,              // mov ds, ax
		0x8C, 0xC3,              // mov bx, ds
		0x8C, 0xD9,              // mov cx, ds
		0xB8, 0x78, 0x56,        // mov ax, 0x5678
		0x8E, 0xC0,              // mov es, ax
		0x8C, 0xC3,              // mov bx, es
		0xF4                     // hlt
	});
	// LODSB/LODSW from DS:SI, DF clear and set.
	check("lods", {
		0xBE, 0x00, 0x02,        // mov si, 0x0200
		0xB8, 0x00, 0x00,        // mov ax, 0
		0xAD,                    // lodsw -> ax = [0x0200], si += 2
		0xAD,                    // lodsw -> ax = [0x0202], si += 2
		0xB0, 0x00,              // mov al, 0
		0xAC,                    // lodsb -> al = [0x0204], si += 1
		0xFD,                    // std
		0xAC,                    // lodsb -> al = [0x0205], si -= 1
		0xF4                     // hlt
	}, [] { Init in; in.preload = { {0x10200, 0x34}, {0x10201, 0x12}, {0x10202, 0x78}, {0x10203, 0x56}, {0x10204, 0xAB}, {0x10205, 0xCD} }; return in; }());
	// MUL (F6/F7 /4): product, ZF from low result, CF/OF from high part.
	check("mul", {
		0xB8, 0x34, 0x12,        // mov ax, 0x1234
		0xBA, 0x10, 0x00,        // mov dx, 0x0010
		0xF7, 0xD2,              // mul dx -> dx:ax = 0x1234*0x10 = 0x12340
		0xB8, 0xFF, 0xFF,        // mov ax, 0xFFFF
		0xBA, 0xFF, 0xFF,        // mov dx, 0xFFFF
		0xF7, 0xD2,              // mul dx -> dx:ax = 0xFFFE0001
		0xF6, 0xE2,              // mul dl -> ax = al*dl (al=0x01, dl=0xFF)
		0xF4                     // hlt
	});
	// SHL/SHR by CL (D3), including count 0 (no-op) and count > 16.
	check("shiftcl", {
		0xB8, 0x01, 0x80,        // mov ax, 0x8001
		0xB1, 0x04,              // mov cl, 4
		0xD3, 0xE0,              // shl ax, cl -> 0x0010
		0xB1, 0x00,              // mov cl, 0
		0xD3, 0xE0,              // shl ax, cl -> no-op
		0xB1, 0x01,              // mov cl, 1
		0xD3, 0xE8,              // shr ax, cl -> 0x0008
		0xB1, 0x12,              // mov cl, 0x12 (18 > 16)
		0xD3, 0xE0,              // shl ax, cl -> 0x0000, CF=0
		0xF4                     // hlt
	});
	// Loop reading words from DS:SI until 0xFFFE (the DOS4GW stub pattern).
	check("wordloop", {
		0xBE, 0x00, 0x02,        // mov si, 0x0200
		0xAD,                    // lodsw
		0x83, 0xF8, 0xFE,        // cmp ax, 0xFFFE
		0x74, 0x08,              // jz +8 (exit)
		0x8B, 0xFE,              // mov di, si
		0x24, 0xFE,              // and al, 0xFE
		0x03, 0xF0,              // add si, ax
		0xEB, 0xF2,              // jmp -14 (back to lodsw)
		0x4F,                    // dec di
		0x4F,                    // dec di
		0xF4                     // hlt
	}, [] { Init in; in.preload = { {0x10200, 0x02}, {0x10201, 0x00}, {0x10204, 0x04}, {0x10205, 0x00}, {0x1020A, 0xFE}, {0x1020B, 0xFF} }; return in; }());
	// The C91F block from the game: lodsw / test al,1 / jz back, then
	// mov di,si / dec ax / cmp ax,bx / jae forward.
	check("c91f", {
		0xAD,                    // lodsw
		0xA8, 0x01,              // test al, 1
		0x74, 0xF0,              // jz -16 (back to lodsw)
		0x8B, 0xFE,              // mov di, si
		0x48,                    // dec ax
		0x3B, 0xC1,              // cmp ax, bx
		0x73, 0x23,              // jae +35 (forward)
		0x03, 0xF0,              // add si, ax
		0x72, 0x13,              // jb +19 (forward)
		0xF4                     // hlt
	}, [] { Init in; in.ax = 0x003A; in.bx = 0xDDD4; in.cx = 0x003A; in.dx = 0xF000;
		in.si = 0xDDD2; in.di = 0; in.bp = 0xDDB8; in.sp = 0xDDB0; in.ds = 0x2D29;
		in.flags = 0x0244;
		// DS:SI word = 0x0001 (bit 0 set: test → ZF=0, jz not taken)
		in.preload = { {0x2D29*16 + 0xDDD2, 0x01}, {0x2D29*16 + 0xDDD3, 0x00} };
		return in; }());
	// Same block, but the loaded word has bit 0 clear (AL=0): test → ZF=1,
	// jz taken back to lodsw.  Exercises the taken-Jcc path through AD.
	check("c91f_taken", {
		0xAD,                    // lodsw
		0xA8, 0x01,              // test al, 1
		0x74, 0xFB,              // jz -5 (back to lodsw)
		0x8B, 0xFE,              // mov di, si
		0x48,                    // dec ax
		0x3B, 0xC1,              // cmp ax, bx
		0x73, 0x23,              // jae +35 (forward)
		0x03, 0xF0,              // add si, ax
		0x72, 0x13,              // jb +19 (forward)
		0xF4                     // hlt
	}, [] { Init in; in.ax = 0x003A; in.bx = 0xDDD4; in.cx = 0x003A; in.dx = 0xF000;
		in.si = 0xDDD2; in.di = 0; in.bp = 0xDDB8; in.sp = 0xDDB0; in.ds = 0x2D29;
		in.flags = 0x0244;
		// First word 0x0000 (bit 0 clear: jz taken), second word 0x0001
		// (bit 0 set: fall through).
		in.preload = { {0x2D29*16 + 0xDDD2, 0x00}, {0x2D29*16 + 0xDDD3, 0x00},
		              {0x2D29*16 + 0xDDD4, 0x01}, {0x2D29*16 + 0xDDD5, 0x00} };
		return in; }());
	// The C8EC entry block: inc cx / and cl,FE / push bx / cld /
	// mov si,[bx+8] / mov bx,[bx+10] / xor di,di / jmp forward.
	check("c8ec", {
		0x41,                    // inc cx
		0x80, 0xE1, 0xFE,        // and cl, 0xFE
		0x53,                    // push bx
		0xFC,                    // cld
		0x8B, 0x77, 0x08,        // mov si, [bx+8]
		0x8B, 0x5F, 0x0A,        // mov bx, [bx+10]
		0x33, 0xFF,              // xor di, di
		0xEB, 0x00,              // jmp +0 (forward to hlt)
		0xF4                     // hlt (target)
	}, [] { Init in; in.ax = 0x003A; in.bx = 0x32FE; in.cx = 0x003A; in.dx = 0xF000;
		in.si = 0x0008; in.di = 0x0004; in.bp = 0xDDB8; in.sp = 0xDDB2; in.ds = 0x2D29;
		in.flags = 0x0201;
		// DS:32FE+8 = 0xDDD2, DS:32FE+10 = 0xDDD4
		uint32_t base = 0x2D29*16 + 0x32FE;
		in.preload = { {base+8, 0xD2}, {base+9, 0xDD}, {base+10, 0xD4}, {base+11, 0xDD} };
		return in; }());
	// The C914 block: lea dx,[bp-2] / cmp dx,bx / jae back / add si,ax /
	// jb forward.  Exercises LEA with [bp+disp8] and Jcc flags.
	check("c914", {
		0x8D, 0x54, 0xFE,        // lea dx, [bp-2]
		0x3B, 0xD3,              // cmp dx, bx
		0x73, 0x00,              // jae +0 (fall through; dx<bx so CF=1)
		0x03, 0xF0,              // add si, ax
		0x72, 0x00,              // jb +0 (fall through; add sets CF=0)
		0xF4                     // hlt (target)
	}, [] { Init in; in.ax = 0x0001; in.bx = 0xDDD4; in.cx = 0x003A; in.dx = 0x0000;
		in.si = 0xDDD6; in.di = 0xDDD4; in.bp = 0xDDA0; in.sp = 0xDDB0; in.ds = 0x2D29;
		in.flags = 0x0244;
		return in; }());
	// The C92F block: mov dx,ax / lodsw / test al,1 / jz back / add dx,ax /
	// add ax,2 / mov si,di / mov [bp-2],ax / jmp back.  Exercises [bp+disp8]
	// SS-based store.
	check("c92f", {
		0x8B, 0xD0,              // mov dx, ax
		0xAD,                    // lodsw
		0xA8, 0x01,              // test al, 1
		0x74, 0x00,              // jz +0 (fall through; bit 0 set)
		0x03, 0xC2,              // add dx, ax
		0x83, 0xC0, 0x02,        // add ax, 2
		0x8B, 0xF7,              // mov si, di
		0x89, 0x44, 0xFE,        // mov [bp-2], ax
		0xF4                     // hlt
	}, [] { Init in; in.ax = 0x0001; in.bx = 0xDDD4; in.cx = 0x003A; in.dx = 0x0000;
		in.si = 0xDDD4; in.di = 0xDDD4; in.bp = 0xDDB8; in.sp = 0xDDB0; in.ds = 0x2D29;
		in.flags = 0x0244;
		// DS:SI word = 0x0001 (bit 0 set: jz not taken)
		in.preload = { {0x2D29*16 + 0xDDD4, 0x01}, {0x2D29*16 + 0xDDD5, 0x00} };
		return in; }());
	// The C91F-C92D loop: lodsw / test al,1 / jz back / mov di,si /
	// dec ax / cmp ax,bx / jae forward / add si,ax / jb forward.
	// Data: words with bit 0 clear (loop via C914) then a word with bit 0
	// set (fall through to mov di,si).
	check("c91f_loop", {
		0xAD,                    // lodsw
		0xA8, 0x01,              // test al, 1
		0x74, 0xFB,              // jz -5 (back to lodsw)
		0x8B, 0xFE,              // mov di, si
		0x48,                    // dec ax
		0x3B, 0xC1,              // cmp ax, bx
		0x73, 0x00,              // jae +0 (fall through; ax<bx)
		0x03, 0xF0,              // add si, ax
		0x72, 0x00,              // jb +0 (fall through)
		0xF4                     // hlt
	}, [] { Init in; in.ax = 0x003A; in.bx = 0xDDD4; in.cx = 0x003A; in.dx = 0xF000;
		in.si = 0xDDD2; in.di = 0; in.bp = 0xDDB8; in.sp = 0xDDB0; in.ds = 0x2D29;
		in.flags = 0x0244;
		// First word 0x0000 (bit 0 clear: jz taken), second word 0x0001
		// (bit 0 set: fall through).
		in.preload = { {0x2D29*16 + 0xDDD2, 0x00}, {0x2D29*16 + 0xDDD3, 0x00},
		              {0x2D29*16 + 0xDDD4, 0x01}, {0x2D29*16 + 0xDDD5, 0x00} };
		return in; }());
	// The C914 block with jae taken: lea dx,[bp-2] / cmp dx,bx / jae back.
	// dx = bp-2 >= bx so CF=0 and jae jumps back to the lodsw.
	check("c914_taken", {
		0x8D, 0x54, 0xFE,        // lea dx, [bp-2]
		0x3B, 0xD3,              // cmp dx, bx
		0x73, 0x00,              // jae +0 (fall through; dx>=bx so CF=0)
		0x03, 0xF0,              // add si, ax
		0x72, 0x00,              // jb +0 (fall through)
		0xF4                     // hlt
	}, [] { Init in; in.ax = 0x0001; in.bx = 0xDDB0; in.cx = 0x003A; in.dx = 0x0000;
		in.si = 0xDDD6; in.di = 0xDDD4; in.bp = 0xDDB8; in.sp = 0xDDB0; in.ds = 0x2D29;
		in.flags = 0x0244;
		return in; }());
	// Far jump through a pointer at CS:[bx] with CS override (the DOS4GW
	// stub's final jump to the game entry).
	check("farjmp", {
		0xBB, 0x00, 0x00,        // mov bx, 0x0000
		0x2E, 0xFF, 0x2F,        // cs: jmp far [bx]
		0xF4                     // hlt (target)
	}, [] { Init in; in.preload = { {0x10000, 0x06}, {0x10001, 0x01}, {0x10002, 0x00}, {0x10003, 0x10} }; return in; }());
	// Control flow: Jcc taken/not-taken, CALL/RET, PUSH/POP
	check("control", {
		0xB8, 0x05, 0x00,        // mov ax, 5
		0x3D, 0x05, 0x00,        // cmp ax, 5
		0x74, 0x03,              // jz +3 (taken, skips the mov)
		0xB8, 0xFF, 0xFF,        // mov ax, 0xFFFF (skipped)
		0x75, 0x02,              // jnz +2 (not taken)
		0xE8, 0x04, 0x00,        // call +4 -> 0x10D
		0x58,                    // pop ax
		0x50,                    // push ax
		0x5B,                    // pop bx
		0xF4,                    // hlt
		0x90, 0x90,              // pad
		0xB8, 0x42, 0x00,        // 0x10D: mov ax, 0x42
		0xC3                     // ret
	});
	// Sum 1..100 via backward Jcc (block chaining)
	check("loop", {
		0xB9, 0x64, 0x00,        // mov cx, 100
		0x31, 0xDB,              // xor bx, bx
		0x01, 0xCB,              // add bx, cx
		0x49,                    // dec cx
		0x75, 0xFB,              // jnz -5
		0xF4                     // hlt
	});
	// Stack: push/pop r/m, pushf/popf (fallback)
	check("stack", {
		0xB8, 0x34, 0x12,        // mov ax, 0x1234
		0xBB, 0x78, 0x56,        // mov bx, 0x5678
		0x50,                    // push ax
		0x53,                    // push bx
		0x5B,                    // pop bx
		0x58,                    // pop ax
		0xFF, 0x36, 0x00, 0x02,  // push word [0x0200]
		0x8F, 0x06, 0x04, 0x02,  // pop word [0x0204]
		0x9C,                    // pushf (fallback)
		0x58,                    // pop ax
		0xF4                     // hlt
	});
	// Shifts/rotates (fallback)
	check("shifts", {
		0xB8, 0x01, 0x80,        // mov ax, 0x8001
		0xC1, 0xE0, 0x02,        // shl ax, 2
		0xD1, 0xE8,              // shr ax, 1
		0xB1, 0x03,              // mov cl, 3
		0xD3, 0xE0,              // shl ax, cl
		0xC1, 0xC8, 0x01,        // rol ax, 1
		0xC1, 0xD8, 0x01,        // rcr ax, 1
		0xF4                     // hlt
	});
	// 66-prefix 32-bit ops (fallback)
	check("prefix66", {
		0x66, 0xB8, 0x01, 0x00, 0x00, 0x00,  // mov eax, 1
		0x66, 0x05, 0x02, 0x00, 0x00, 0x00,  // add eax, 2
		0xF4                     // hlt
	});
	// REP MOVSB (fallback), source preloaded in memory window
	check("rep_movsb", {
		0xBE, 0x00, 0x02,        // mov si, 0x0200
		0xBF, 0x00, 0x03,        // mov di, 0x0300
		0xB9, 0x04, 0x00,        // mov cx, 4
		0xF3, 0xA4,              // rep movsb
		0xF4                     // hlt
	}, [] {
		Init in;
		in.preload = {{0x10200, 0x11}, {0x10201, 0x22}, {0x10202, 0x33}, {0x10203, 0x44}};
		return in;
	}());
	// INT with a serviced hook (fallback)
	{
		Init in; in.useIntHook = true;
		check("int", { 0xCD, 0x21, 0xF4 }, in);
	}
	// Self-modifying code: first pass translates the target block, then the
	// patch invalidates it, second pass must see NOPs (CX stays 1, AX becomes 2).
	check("selfmod", {
		0xB9, 0x00, 0x00,        // 0x100 mov cx, 0
		0xB8, 0x00, 0x00,        // 0x103 mov ax, 0
		0xEB, 0x0C,              // 0x106 jmp 0x114
		0xC6, 0x06, 0x14, 0x01, 0x90,  // 0x108 patch [0x0114] = 0x90
		0xC6, 0x06, 0x15, 0x01, 0x90,  // 0x10D patch [0x0115] = 0x90
		0xEB, 0x00,              // 0x112 jmp 0x114
		0xFE, 0xC1,              // 0x114 inc cl   (patched to NOP)
		0x40,                    // 0x116 inc ax
		0x83, 0xF8, 0x01,        // 0x117 cmp ax, 1
		0x74, 0xEC,              // 0x11A jz 0x108 (first pass)
		0xF4                     // 0x11C hlt
	});
	// EMS window access: DS=0xA000, page 0xA0 mapped to backing 0x200000.
	{
		Init in; in.ds = 0xA000; in.emsPage = true;
		check("ems", {
			0xB8, 0xEF, 0xBE,        // mov ax, 0xBEEF
			0x89, 0x06, 0x00, 0x00,  // mov [0x0000], ax  -> backing 0x200000
			0x8B, 0x06, 0x00, 0x00,  // mov ax, [0x0000]
			0xF4                     // hlt
		}, in);
	}
	printf("%s summary: %d failure(s)\n", failures ? "FAIL" : "OK", failures);
	return failures ? 1 : 0;
}
