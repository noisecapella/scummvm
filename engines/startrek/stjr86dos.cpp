#include "stjr86dos.h"
#include <cstdio>
#include <cstring>
#include <cstdlib>
#include <string>

using namespace Startrek;

Stjr86Dos::Stjr86Dos() {
	for (int i = 0; i < 256; i++) {
		_files[i].open = false;
		_files[i].handle = nullptr;
		_files[i].pos = 0;
	}
	_nextFile = 3;
	_exitCode = 0;
	_workDir[0] = 0;
	_halted = false;
}

Stjr86Dos::~Stjr86Dos() {
	for (int i = 0; i < 256; i++) {
		if (_files[i].open && _files[i].handle) {
			fclose((FILE *)_files[i].handle);
			_files[i].handle = nullptr;
		}
	}
}

void Stjr86Dos::setWorkDir(const char *dir) {
	strncpy(_workDir, dir, sizeof(_workDir) - 1);
	_workDir[sizeof(_workDir) - 1] = 0;
}

bool Stjr86Dos::interrupt(int vector, Stjr86Cpu &cpu) {
	switch (vector) {
	case 0x21: return int21h(cpu);
	case 0x10: return int10h(cpu);
	case 0x16: return int16h(cpu);
	case 0x33:
		cpu.r.ax = 0;
		return true;
	default:
		return true;
	}
}

// Helper: read a null-terminated string from emulated memory
static void readStr(Stjr86Cpu &cpu, uint32_t addr, char *buf, int maxLen) {
	int i = 0;
	while (i < maxLen - 1) {
		char c = (char)cpu.readMem8(addr + i);
		if (c == 0) break;
		buf[i++] = c;
	}
	buf[i] = 0;
}

// Helper: build full path
static void fullPath(const char *workDir, const char *name, char *out, int maxLen) {
	if (workDir && workDir[0])
		snprintf(out, maxLen, "%s/%s", workDir, name);
	else
		snprintf(out, maxLen, "%s", name);
}

bool Stjr86Dos::int21h(Stjr86Cpu &cpu) {
	uint8 ah = cpu.ah();
	uint32_t dsdx = cpu.r.ds * 16 + cpu.r.dx;
	
	switch (ah) {
	case 0x00:
		cpu.halted = true; _exitCode = 0; return true;
	case 0x01: {
		int c = getchar();
		cpu.setAl((c == EOF) ? 0 : (uint8)c);
		return true;
	}
	case 0x02:
		putchar((int)(cpu.r.dx & 0xFF)); fflush(stdout); return true;
	case 0x09: {
		while (true) {
			uint8 c = cpu.readMem8(dsdx);
			if (c == '$' || c == 0) break;
			putchar(c); dsdx++;
		}
		fflush(stdout); return true;
	}
	case 0x3C: { // Create file
		char name[260], full[520];
		readStr(cpu, dsdx, name, sizeof(name));
		fullPath(_workDir, name, full, sizeof(full));
		FILE *f = fopen(full, "wb");
		if (!f) { cpu.r.ax = 2; return true; }
		int fh = _nextFile++;
		_files[fh].open = true; _files[fh].handle = f; _files[fh].pos = 0;
		cpu.r.ax = fh; return true;
	}
	case 0x3D: { // Open file
		char name[260], full[520];
		readStr(cpu, dsdx, name, sizeof(name));
		uint8 mode = cpu.al();
		const char *fmode = (mode & 2) ? "rb" : "r+b";
		fullPath(_workDir, name, full, sizeof(full));
		FILE *f = fopen(full, fmode);
		if (!f) { cpu.r.ax = 2; return true; }
		int fh = _nextFile++;
		_files[fh].open = true; _files[fh].handle = f; _files[fh].pos = 0;
		cpu.r.ax = fh; return true;
	}
	case 0x3E: { // Close file
		int fh = cpu.r.ax;
		if (fh < 256 && _files[fh].open) {
			fclose((FILE *)_files[fh].handle);
			_files[fh].handle = nullptr; _files[fh].open = false;
		}
		return true;
	}
	case 0x3F: { // Read file
		int fh = cpu.r.ax;
		uint16 count = cpu.r.cx;
		uint32_t bufAddr = cpu.r.ds * 16 + cpu.r.dx;
		if (fh >= 256 || !_files[fh].open) { cpu.r.ax = 6; return true; }
		uint8_t buf[4096];
		int toRead = (count > 4096) ? 4096 : count;
		int n = (int)fread(buf, 1, toRead, (FILE *)_files[fh].handle);
		for (int i = 0; i < n; i++) cpu.writeMem8(bufAddr + i, buf[i]);
		_files[fh].pos += n;
		cpu.r.ax = n; return true;
	}
	case 0x40: { // Write file
		int fh = cpu.r.ax;
		uint16 count = cpu.r.cx;
		uint32_t bufAddr = cpu.r.ds * 16 + cpu.r.dx;
		if (fh >= 256 || !_files[fh].open) { cpu.r.ax = 6; return true; }
		uint8_t buf[4096];
		int toWrite = (count > 4096) ? 4096 : count;
		for (int i = 0; i < toWrite; i++) buf[i] = cpu.readMem8(bufAddr + i);
		int n = (int)fwrite(buf, 1, toWrite, (FILE *)_files[fh].handle);
		fflush((FILE *)_files[fh].handle);
		_files[fh].pos += n;
		cpu.r.ax = n; return true;
	}
	case 0x42: { // File seek
		int fh = cpu.r.ax;
		uint16 startType = cpu.r.cx;
		int32 offset = (int32)(((uint32)cpu.r.dx << 16) | (uint16)cpu.r.bx);
		if (fh >= 256 || !_files[fh].open) { cpu.r.ax = 6; return true; }
		long newPos;
		switch (startType) {
		case 0: newPos = offset; break;
		case 1: newPos = (long)_files[fh].pos + offset; break;
		case 2: {
			FILE *f = (FILE *)_files[fh].handle;
			fseek(f, 0, SEEK_END);
			newPos = ftell(f) + offset;
		} break;
		default: newPos = offset; break;
		}
		if (newPos < 0) newPos = 0;
		_files[fh].pos = (uint32_t)newPos;
		fseek((FILE *)_files[fh].handle, newPos, SEEK_SET);
		cpu.r.ax = (uint16)(newPos & 0xFFFF);
		cpu.r.dx = (uint16)((newPos >> 16) & 0xFFFF);
		return true;
	}
	case 0x43:
		cpu.r.ax = 0x20; return true;
	case 0x44:
		cpu.r.ax = 0; return true;
	case 0x4C:
		cpu.halted = true; _exitCode = cpu.r.ax; return true;
	case 0x4E: case 0x4F:
		cpu.r.ax = 2; return true;
	case 0x50: return true;
	case 0x56: return true;
	case 0x58: {
		uint32_t buf = cpu.r.ds * 16 + cpu.r.dx;
		cpu.writeMem16(buf + 0, 0x3000);
		cpu.writeMem16(buf + 2, 0x0000);
		cpu.writeMem16(buf + 4, 0x0000);
		cpu.writeMem16(buf + 6, 0x0000);
		return true;
	}
	case 0x59: {
		uint32_t buf = cpu.r.ds * 16 + cpu.r.dx;
		cpu.writeMem16(buf + 0, 1);
		cpu.writeMem8(buf + 2, 1);
		cpu.writeMem16(buf + 3, 0);
		cpu.writeMem16(buf + 5, 0);
		return true;
	}
	case 0x60: case 0x61:
		if (ah == 0x61) cpu.setAl(0);
		return true;
	case 0x62: case 0x63:
		return true;
	case 0x65:
		cpu.r.ax = 0x09; return true;
	case 0x66: case 0x67:
		cpu.r.ax = 0; return true;
	case 0x70: case 0x72:
		cpu.setAl(2); return true;
	case 0x71:
		cpu.r.ax = 0; cpu.r.dx = 0x0500; return true;
	case 0x73: return true;
	case 0x78:
		cpu.r.ax = 0; return true;
	case 0x7A:
		cpu.r.ax = 0x0080; return true;
	case 0x80: case 0x81:
		cpu.r.ax = 0; return true;
	case 0x85: case 0x86:
		cpu.r.ax = 2; return true;
	case 0x87: return true;
	case 0x88:
		cpu.r.cx = 0x5831; cpu.r.dx = 0x0005; return true;
	case 0x8C:
		cpu.r.cx = 0x6000; return true;
	case 0x8D: return true;
	case 0x90: case 0x91:
		cpu.setAl(1); return true;
	case 0x97: return true;
	case 0x98:
		cpu.writeMem16(cpu.r.ds * 16 + cpu.r.dx, 0); return true;
	case 0x99: return true;
	case 0x9A:
		cpu.r.ax = 0; return true;
	case 0xAA:
		cpu.setAl(1); return true;
	case 0xB8: return true;
	case 0xB9:
		cpu.r.ax = 0; cpu.r.bx = 0; cpu.r.cx = 0; cpu.r.dx = 0; return true;
	default:
		cpu.r.ax = 0; return true;
	}
}

bool Stjr86Dos::int10h(Stjr86Cpu &cpu) {
	uint8 ah = cpu.ah();
	switch (ah) {
	case 0x00: return true;
	case 0x01: case 0x02: case 0x05: return true;
	case 0x03:
		cpu.r.dx = 0; cpu.r.cx = 0; return true;
	case 0x06: case 0x07: return true;
	case 0x08:
		cpu.setAl(0x20); cpu.setAh(0x07); return true;
	case 0x09: return true;
	case 0x0A:
		cpu.setAl(0x20); cpu.setAh(0x07); return true;
	case 0x0C:
		cpu.r.ax = 0; return true;
	case 0x0E:
		putchar((int)cpu.al()); fflush(stdout); return true;
	case 0x0F:
		cpu.setAl(0x13); cpu.setAh(25); return true;
	case 0x10: case 0x12: return true;
	case 0x13: return true;
	case 0x14:
		cpu.setAl(0x20); cpu.setAh(0x07); return true;
	case 0x1A: case 0x1B:
		cpu.r.ax = 0; return true;
	case 0x40: case 0x41:
		cpu.r.ax = 0x4F; return true;
	default:
		cpu.r.ax = 0; return true;
	}
}

bool Stjr86Dos::int16h(Stjr86Cpu &cpu) {
	uint8 ah = cpu.ah();
	switch (ah) {
	case 0x00: case 0x01:
		cpu.r.ax = 0; return true;
	case 0x02:
		cpu.setAl(0); return true;
	default:
		cpu.r.ax = 0; return true;
	}
}
