// stjr86kbd.h - the PC/AT keyboard stack, transcribed from DOSBox 0.74-3
// (src/hardware/keyboard.cpp + src/ints/bios_keyboard.cpp).  This is the model the
// live path needs: the game polls INT 16h ~45M times, and its INT 09h handler
// (F000:E987) is the ROM trampoline `push ax; in al,60h; mov ah,4Fh; stc; int 15h;
// jc skip; cmp al,0; je skip; sti; out 20h,al; pop ax; iret`.
//
// The pieces, all ported 1:1:
//   * the 8042 port layer: read_p64/read_p60/write_p60/write_p64 + the KEYDELAY=300 ms
//     transfer-buffer timer (KEYBOARD_TransferBuffer),
//   * the BIOS BDA ring at 0040:1E-3D (BIOS_AddKeyToBuffer/GetKey/CheckKey),
//   * IRQ1_Handler: scancode -> scan_to_scanascii translation + the flag bytes,
//   * INT16_Handler: AH=00/01/02/03/05/10/11/12/55.
//
// Timing note: the oracle delivers the byte to port 0x60 KEYDELAY seconds after the
// write via PIC_AddEvent.  This model delivers it immediately - the game only ever
// *polls* port 0x60/INT 16h, never counts microseconds, so the delay is invisible.
// The host drives this with pushKey(scancode) (live) or injectKey(code) (test/probe).
#ifndef STARTREK_STJR86KBD_H
#define STARTREK_STJR86KBD_H

#include <cstdint>
#include <string>
#include <vector>
#include "stjr86.h"   // full Stjr86Cpu (readMem8/writeMem8); a forward
                      // declaration is not enough because the inline BDA accessors
                      // below call its members.

namespace Startrek {

// scancode -> scan-ascii table.  Ported verbatim from DOSBox
// src/ints/bios_keyboard.cpp ("Nice table from BOCHS i should feel bad for ripping
// this").  {normal, shift, control, alt}; 0x0000 means "no mapping" (none).
struct ScanAscii { uint16_t normal, shift, control, alt; };
extern const ScanAscii kScanToScanAscii[89];   // MAX_SCAN_CODE = 0x58 (include/bios.h)

// scancode -> "ret" code (KEYBOARD_AddKey), used by the 0xE0-extended and the
// alt/ctrl/shift modifier paths.  0 means "not a key" (e.g. F11=87, F12=88 are
// handled, but the modifier scancodes themselves are not keys).
extern const uint8_t kScanRet[89];

class StjrKbd {
public:
	// --- 8042 controller layer (keyboard.cpp) --------------------------------
	void reset();                                  // KEYBOARD_Init-ish
	uint8_t readPort60();                          // read_p60
	uint8_t readPort64();                          // read_p64
	void    writePort60(uint8_t val);              // write_p60
	void    writePort64(uint8_t val);              // write_p64
	uint8_t readPort61();                          // read_p61 (toggle speaker/gate bits)
	void    writePort61(uint8_t val);              // write_p61
	uint8_t port61() const { return _port61; }     // raw 0x61 state (for the PIT gate edge detect)

	// --- BIOS BDA ring (bios_keyboard.cpp) -----------------------------------
	// The ring lives in guest RAM (the BDA).  The cpu pointer is set by the kernel
	// at init so the model can read/write 0040:1E-3D + the flag bytes directly.
	void attach(Stjr86Cpu *cpu) { _cpu = cpu; }
	bool addKeyToBuffer(uint16_t code);            // add_key (skips code==0); IRQ1 path
	bool biosAddKeyToBuffer(uint16_t code);        // BIOS_AddKeyToBuffer (no guard); INT16 AH=05
	bool getKey(uint16_t &code);                   // get_key (reads + pops)
	bool checkKey(uint16_t &code);                 // check_key (peeks)
	void irq1(uint8_t scancode);                   // IRQ1_Handler (one scancode)
	// INT16_Handler: returns the INT 15h AH=4F "keyboard data" flag CF.  `al` is the
	// incoming AX low byte (AH is the function).  Sets AH/AL on return like the BIOS.
	bool int16(Stjr86Cpu &cpu, uint8_t ah);        // INT16_Handler

	// --- host-side input (live path / tests / probes) ------------------------
	// queue a scancode for delivery to the 8042 on the next transfer (pushKey),
	// or push an already-translated scan-ascii code straight into the BDA ring
	// (injectKey, used by the probe to feed the ring without the 8042 timing).
	void pushKey(uint8_t scancode) { _kbdQueue.push_back(scancode); }
	void injectKey(uint16_t code) { addKeyToBuffer(code); }
	bool hasKeys() const { return !_kbdQueue.empty(); }
	void drainKeys();                              // flush the queue into the ring (live)

	// state accessors for the test/probe
	uint8_t port60() const { return _p60data; }
	uint8_t status64() const { return (uint8_t)(0x1c | (_p60changed ? 1 : 0)); }
	uint8_t command() const { return _command; }
	bool    active() const { return _active; }
	uint8_t ringHead() const; uint8_t ringTail() const; uint8_t ringStart() const; uint8_t ringEnd() const;
	uint8_t flags1() const; uint8_t flags2() const; uint8_t flags3() const; uint8_t leds() const; uint8_t token() const;
	bool readRing(uint16_t idx, uint16_t &code) const;   // for the probe

private:
	enum Command { CMD_NONE = 0, CMD_SETLEDS = 1, CMD_SETTYPERATE = 2, CMD_SETOUTPORT = 3 };

	// BDA offsets (include/bios.h)
	static constexpr int BDA_FLAGS1  = 0x417;   // BIOS_KEYBOARD_STATE
	static constexpr int BDA_FLAGS2  = 0x418;
	static constexpr int BDA_TOKEN   = 0x419;
	static constexpr int BDA_HEAD    = 0x41A;   // BIOS_KEYBOARD_BUFFER_HEAD
	static constexpr int BDA_TAIL    = 0x41C;
	static constexpr int BDA_START   = 0x480;
	static constexpr int BDA_END     = 0x482;
	static constexpr int BDA_FLAGS3  = 0x496;
	static constexpr int BDA_LEDS    = 0x497;
	static constexpr int BDA_BUFFER  = 0x41E;   // ring: 0x41E..0x43D (16 words / 32 bytes)
	static constexpr int BDA_RINGN   = 16;      // ring slot count (START=0x1E..END=0x3E)

	uint8_t rd8(int phys) const { return _cpu ? _cpu->readMem8((uint32_t)phys) : 0; }
	uint16_t rd16(int phys) const { return _cpu ? _cpu->readMem16((uint32_t)phys) : 0; }
	void wr8(int phys, uint8_t v) { if (_cpu) _cpu->writeMem8((uint32_t)phys, v); }
	void wr16(int phys, uint16_t v) { if (_cpu) _cpu->writeMem16((uint32_t)phys, v); }

	// write_p60 command dispatch
	void addBuffer(uint8_t data);
	void transferBuffer();
	void clearBuffer();

	Stjr86Cpu *_cpu = nullptr;
	uint8_t _p60data = 0;
	bool    _p60changed = false;
	bool    _active = false;
	bool    _scanning = false;
	bool    _scheduled = false;
	Command _command = CMD_NONE;
	// the KEYDELAY timer is collapsed: _kbdQueue is delivered on the next
	// transferBuffer() (read_p60) or immediately by drainKeys()
	std::vector<uint8_t> _kbdQueue;
	// typematic state (kept for completeness; the game never sets a typematic rate
	// that matters here, and the live path re-injects key events from the host)
	struct Repeat { uint8_t key = 0; int wait = 0; int pause = 500; int rate = 100; } _repeat;
	uint8_t _port61 = 0;                // 0x61 port state (port_61_data in DOSBox)
	uint8_t _a20 = 0;                   // A20 gate state (write_p60 CMD_SETOUTPORT)
	uint8_t _ledBlink = 0;   // not used by the game, kept for LED write visibility
};

} // namespace Startrek

#endif
