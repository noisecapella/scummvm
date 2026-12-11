#ifndef STJR86DOS_H
#define STJR86DOS_H

#include "stjr86.h"

namespace Startrek {

class Stjr86Dos {
public:
	Stjr86Dos();
	~Stjr86Dos();

	// Handle a DOS/BIOS interrupt. Returns true if handled.
	bool interrupt(int vector, Stjr86Cpu &cpu);

	// Set the working directory
	void setWorkDir(const char *dir);

	// Get exit code
	uint16_t getExitCode() const { return _exitCode; }

private:
	// DOS INT 21h handlers
	bool int21h(Stjr86Cpu &cpu);
	bool int21_terminate(Stjr86Cpu &cpu, uint8 ah);
	bool int21_keyboard(Stjr86Cpu &cpu, uint8 ah);
	bool int21_file(Stjr86Cpu &cpu, uint8 ah);
	bool int21_memory(Stjr86Cpu &cpu, uint8 ah);
	bool int21_misc(Stjr86Cpu &cpu, uint8 ah);

	// BIOS INT 10h handlers
	bool int10h(Stjr86Cpu &cpu);

	// BIOS INT 16h handlers (keyboard)
	bool int16h(Stjr86Cpu &cpu);

	// File handles
	struct FileHandle {
		bool open;
		void *handle; // FILE* in practice
		uint32_t pos;
	};

	FileHandle _files[256];
	int _nextFile;
	uint16_t _exitCode;
	char _workDir[260];
	bool _halted;
};

} // namespace Startrek

#endif
