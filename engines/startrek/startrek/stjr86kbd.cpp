// stjr86kbd.cpp - see stjr86kbd.h.  Transcribed from DOSBox 0.74-3
// src/hardware/keyboard.cpp and src/ints/bios_keyboard.cpp.
#include "stjr86kbd.h"
#include "stjr86.h"   // full Stjr86Cpu (readMem8/writeMem8)
#include <cstring>

namespace Startrek {

// The BOCHS-derived scan-to-scan-ascii table (bios_keyboard.cpp:42-138).
// 84 entries: index = scancode, {normal, shift, control, alt}.
const ScanAscii kScanToScanAscii[89] = {
	{0x0000,0x0000,0x0000,0x0000}, // 00 none
	{0x011b,0x011b,0x011b,0x01f0}, // 01 escape
	{0x0231,0x0221,0x0000,0x7800}, // 02 1!
	{0x0332,0x0340,0x0300,0x7900}, // 03 2@
	{0x0433,0x0423,0x0000,0x7a00}, // 04 3#
	{0x0534,0x0524,0x0000,0x7b00}, // 05 4$
	{0x0635,0x0625,0x0000,0x7c00}, // 06 5%
	{0x0736,0x075e,0x071e,0x7d00}, // 07 6^
	{0x0837,0x0826,0x0000,0x7e00}, // 08 7&
	{0x0938,0x092a,0x0000,0x7f00}, // 09 8*
	{0x0a39,0x0a28,0x0000,0x8000}, // 0a 9(
	{0x0b30,0x0b29,0x0000,0x8100}, // 0b 0)
	{0x0c2d,0x0c5f,0x0c1f,0x8200}, // 0c -_
	{0x0d3d,0x0d2b,0x0000,0x8300}, // 0d =+
	{0x0e08,0x0e08,0x0e7f,0x0ef0}, // 0e backspace
	{0x0f09,0x0f00,0x9400,0x0000}, // 0f tab
	{0x1071,0x1051,0x1011,0x1000}, // 10 Q
	{0x1177,0x1157,0x1117,0x1100}, // 11 W
	{0x1265,0x1245,0x1205,0x1200}, // 12 E
	{0x1372,0x1352,0x1312,0x1300}, // 13 R
	{0x1474,0x1454,0x1414,0x1400}, // 14 T
	{0x1579,0x1559,0x1519,0x1500}, // 15 Y
	{0x1675,0x1655,0x1615,0x1600}, // 16 U
	{0x1769,0x1749,0x1709,0x1700}, // 17 I
	{0x186f,0x184f,0x180f,0x1800}, // 18 O
	{0x1970,0x1950,0x1910,0x1900}, // 19 P
	{0x1a5b,0x1a7b,0x1a1b,0x1af0}, // 1a [{
	{0x1b5d,0x1b7d,0x1b1d,0x1bf0}, // 1b ]}
	{0x1c0d,0x1c0d,0x1c0a,0x0000}, // 1c Enter
	{0x0000,0x0000,0x0000,0x0000}, // 1d L Ctrl
	{0x1e61,0x1e41,0x1e01,0x1e00}, // 1e A
	{0x1f73,0x1f53,0x1f13,0x1f00}, // 1f S
	{0x2064,0x2044,0x2004,0x2000}, // 20 D
	{0x2166,0x2146,0x2106,0x2100}, // 21 F
	{0x2267,0x2247,0x2207,0x2200}, // 22 G
	{0x2368,0x2348,0x2308,0x2300}, // 23 H
	{0x246a,0x244a,0x240a,0x2400}, // 24 J
	{0x256b,0x254b,0x250b,0x2500}, // 25 K
	{0x266c,0x264c,0x260c,0x2600}, // 26 L
	{0x273b,0x273a,0x0000,0x27f0}, // 27 ;:
	{0x2827,0x2822,0x0000,0x28f0}, // 28 '"
	{0x2960,0x297e,0x0000,0x29f0}, // 29 `~
	{0x0000,0x0000,0x0000,0x0000}, // 2a L shift
	{0x2b5c,0x2b7c,0x2b1c,0x2bf0}, // 2b | (backslash)
	{0x2c7a,0x2c5a,0x2c1a,0x2c00}, // 2c Z
	{0x2d78,0x2d58,0x2d18,0x2d00}, // 2d X
	{0x2e63,0x2e43,0x2e03,0x2e00}, // 2e C
	{0x2f76,0x2f56,0x2f16,0x2f00}, // 2f V
	{0x3062,0x3042,0x3002,0x3000}, // 30 B
	{0x316e,0x314e,0x310e,0x3100}, // 31 N
	{0x326d,0x324d,0x320d,0x3200}, // 32 M
	{0x332c,0x333c,0x0000,0x33f0}, // 33 ,<
	{0x342e,0x343e,0x0000,0x34f0}, // 34 .>
	{0x352f,0x353f,0x0000,0x35f0}, // 35 /?
	{0x0000,0x0000,0x0000,0x0000}, // 36 R Shift
	{0x372a,0x372a,0x9600,0x37f0}, // 37 *
	{0x0000,0x0000,0x0000,0x0000}, // 38 L Alt
	{0x3920,0x3920,0x3920,0x3920}, // 39 space
	{0x0000,0x0000,0x0000,0x0000}, // 3a caps lock
	{0x3b00,0x5400,0x5e00,0x6800}, // 3b F1
	{0x3c00,0x5500,0x5f00,0x6900}, // 3c F2
	{0x3d00,0x5600,0x6000,0x6a00}, // 3d F3
	{0x3e00,0x5700,0x6100,0x6b00}, // 3e F4
	{0x3f00,0x5800,0x6200,0x6c00}, // 3f F5
	{0x4000,0x5900,0x6300,0x6d00}, // 40 F6
	{0x4100,0x5a00,0x6400,0x6e00}, // 41 F7
	{0x4200,0x5b00,0x6500,0x6f00}, // 42 F8
	{0x4300,0x5c00,0x6600,0x7000}, // 43 F9
	{0x4400,0x5d00,0x6700,0x7100}, // 44 F10
	{0x0000,0x0000,0x0000,0x0000}, // 45 num lock
	{0x0000,0x0000,0x0000,0x0000}, // 46 scroll lock
	{0x4700,0x4737,0x7700,0x0007}, // 47 7 Home
	{0x4800,0x4838,0x8d00,0x0008}, // 48 8 UP
	{0x4900,0x4939,0x8400,0x0009}, // 49 9 PgUp
	{0x4a2d,0x4a2d,0x8e00,0x4af0}, // 4a -
	{0x4b00,0x4b34,0x7300,0x0004}, // 4b 4 Left
	{0x4cf0,0x4c35,0x8f00,0x0005}, // 4c 5
	{0x4d00,0x4d36,0x7400,0x0006}, // 4d 6 Right
	{0x4e2b,0x4e2b,0x9000,0x4ef0}, // 4e +
	{0x4f00,0x4f31,0x7500,0x0001}, // 4f 1 End
	{0x5000,0x5032,0x9100,0x0002}, // 50 2 Down
	{0x5100,0x5133,0x7600,0x0003}, // 51 3 PgDn
	{0x5200,0x5230,0x9200,0x0000}, // 52 0 Ins
	{0x5300,0x532e,0x9300,0x0000}, // 53 Del
	{0x0000,0x0000,0x0000,0x0000}, // 54
	{0x0000,0x0000,0x0000,0x0000}, // 55
	{0x565c,0x567c,0x0000,0x0000}, // 56 (102-key)
	{0x8500,0x8700,0x8900,0x8b00}, // 57 F11
	{0x8600,0x8800,0x8a00,0x8c00}, // 58 F12
};

// KEYBOARD_AddKey's scancode->ret map (keyboard.cpp:221-360).  Index = scancode.
const uint8_t kScanRet[89] = {
	0,   // 0
	1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16,
	17, 18, 19, 20, 21, 22, 23, 24, 25, 26, 27, 28, 29, 30,
	31, 32, 33, 34, 35, 36, 37, 38, 39, 40, 41, 42, 43, 44,
	45, 46, 47, 48, 49, 50, 51, 52, 53, 54, 55, 56, 57, 58,
	59, 60, 61, 62, 63, 64, 65, 66, 67, 68, 69, 70, 71, 72,
	73, 74, 75, 76, 77, 78, 79, 80, 81, 82, 83, 84, 86, 87, 88,
};

// ----------------------------------------------------------------------------
void StjrKbd::reset() {
	_p60data = 0; _p60changed = false; _active = false; _scanning = false;
	_scheduled = false; _command = CMD_NONE; _kbdQueue.clear();
	_repeat = Repeat{};
	// BIOS_SetupKeyboard/InitBiosSegment (bios_keyboard.cpp:625): head=tail=start=0x1e,
	// end=0x3e, flags1=0, flags2=0, flags3=0x10 (enhanced), token=0, leds=0x10.
	if (_cpu) {
		wr16(BDA_START, 0x001e); wr16(BDA_END, 0x003e);
		wr16(BDA_HEAD, 0x001e);  wr16(BDA_TAIL, 0x001e);
		wr8(BDA_FLAGS1, 0); wr8(BDA_FLAGS2, 0); wr8(BDA_FLAGS3, 0x10);
		wr8(BDA_TOKEN, 0); wr8(BDA_LEDS, 0x10);
		for (int i = 0; i < BDA_RINGN; i++) wr16(BDA_BUFFER + i * 2, 0);
	}
}

// KEYBOARD_ClrBuffer (keyboard.cpp:75)
void StjrKbd::clearBuffer() {
	_kbdQueue.clear();
	_scheduled = false;
}

// KEYBOARD_AddBuffer (keyboard.cpp:82) - enqueue a scancode for the 8042 output
// buffer.  The oracle schedules a KEYDELAY(0.3s) timer; here the queue is drained
// by the next read_p60 (or by drainKeys() on the live path), so timing is collapsed.
void StjrKbd::addBuffer(uint8_t data) {
	_kbdQueue.push_back(data);
	_scheduled = true;
}

// KEYBOARD_TransferBuffer (keyboard.cpp:63) - move the head of the buffer to port 60.
// Collapsed: take one queued byte now (the oracle does this after KEYDELAY seconds).
void StjrKbd::transferBuffer() {
	_scheduled = false;
	if (_kbdQueue.empty()) return;
	_p60data = _kbdQueue.front();
	_kbdQueue.erase(_kbdQueue.begin());
	_p60changed = true;
}

uint8_t StjrKbd::readPort64() {
	// read_p64 (keyboard.cpp:216): 0x1c | output-buffer-has-data
	return (uint8_t)(0x1c | (_p60changed ? 1 : 0));
}

void StjrKbd::writePort64(uint8_t val) {
	// write_p64 (keyboard.cpp:190)
	switch (val) {
	case 0xae:                                   // activate keyboard
		_active = true;
		if (!_kbdQueue.empty() && !_scheduled) { _scheduled = true; }
		break;
	case 0xad:                                   // deactivate keyboard
		_active = false;
		break;
	case 0xd0:                                   // read output port: A20 state
		_p60data = 0x02;                         // A20 enabled (DOSBox MEM_A20_Enabled)
		_p60changed = true;
		_scheduled = true;
		break;
	case 0xd1:                                   // write to output port: next 0x60 write
		_command = CMD_SETOUTPORT;               //   is the A20 gate byte
		break;
	default: break;                              // ignored (logged by the oracle)
	}
}

uint8_t StjrKbd::readPort60() {
	// read_p60 (keyboard.cpp:99): clear the "output buffer full" flag.  In DOSBox
	// the KEYDELAY=0.3s timer schedules transferBuffer() after addBuffer/pushKey.
	// Our model collapses the delay: any queued scancode (host pushKey) or ACK
	// (addBuffer) is delivered to the output buffer on the *next* read, which is
	// what the BIOS INT 09 trampoline's `in al, 0x60` then sees.
	_p60changed = false;
	if (!_kbdQueue.empty()) transferBuffer();
	return _p60data;
}

void StjrKbd::writePort60(uint8_t val) {
	// write_p60 (keyboard.cpp:108)
	switch (_command) {
	case CMD_SETOUTPORT:                         // the 0xd1 command byte follows
		// MEM_A20_Enable((val & 2) > 0); DOSBox keeps the A20 gate in memory.cpp.
		// The kernel's portWrite(0x92) owns A20, so only the command state matters.
		_command = CMD_NONE;
		break;
	case CMD_SETTYPERATE:                        // typematic rate/delay (unused here)
		_command = CMD_NONE;
		// fallthrough to setleds: clear buffer + ack
		clearBuffer();
		addBuffer(0xfa);
		break;
	case CMD_SETLEDS:
		_command = CMD_NONE;
		clearBuffer();
		addBuffer(0xfa);
		break;
	case CMD_NONE:
	default:
		clearBuffer();                           // "None: no active command"
		switch (val) {
		case 0xed: _command = CMD_SETLEDS; addBuffer(0xfa); break;   // set leds + ack
		case 0xee: addBuffer(0xfa); break;                            // echo
		case 0xf2: addBuffer(0xfa); break;                            // identify
		case 0xf3: _command = CMD_SETTYPERATE; addBuffer(0xfa); break;// typematic rate
		case 0xf4: addBuffer(0xfa); _scanning = true; break;          // enable
		case 0xf5: addBuffer(0xfa); _scanning = false; break;         // reset, disable
		case 0xf6: addBuffer(0xfa); _scanning = false; break;         // reset, enable
		default:   addBuffer(0xfa); break;                            // ack anything
		}
		break;
	}
}

void StjrKbd::drainKeys() {
	// Live path: the host pushes key events; move any queued scancode into the
	// 8042 output buffer now (the oracle would wait KEYDELAY=0.3s; the game polls,
	// so an immediate transfer is observationally equivalent).
	if (!_kbdQueue.empty()) transferBuffer();
}

// ----------------------------------------------------------------------------
// --- Port 0x61 (speaker/gate/timer, DOSBox keyboard.cpp:174-188) ---
uint8_t StjrKbd::readPort61() { _port61 ^= 0x30; return _port61; }   // read_p61: XOR 0x20 then 0x10
void StjrKbd::writePort61(uint8_t val) { _port61 = val; }           // write_p61 (speaker/gate side effects not modelled)

// // BDA ring (bios_keyboard.cpp)
uint8_t StjrKbd::ringHead() const { return (uint8_t)rd16(BDA_HEAD); }
uint8_t StjrKbd::ringTail() const { return (uint8_t)rd16(BDA_TAIL); }
uint8_t StjrKbd::ringStart() const { return (uint8_t)rd16(BDA_START); }
uint8_t StjrKbd::ringEnd() const { return (uint8_t)rd16(BDA_END); }
uint8_t StjrKbd::flags1() const { return rd8(BDA_FLAGS1); }
uint8_t StjrKbd::flags2() const { return rd8(BDA_FLAGS2); }
uint8_t StjrKbd::flags3() const { return rd8(BDA_FLAGS3); }
uint8_t StjrKbd::leds() const { return rd8(BDA_LEDS); }
uint8_t StjrKbd::token() const { return rd8(BDA_TOKEN); }
bool StjrKbd::readRing(uint16_t idx, uint16_t &code) const {
	uint16_t start = rd16(BDA_START), end = rd16(BDA_END);
	if (idx < start || idx >= end) return false;
	code = rd16(BDA_BUFFER + (idx - start));   // fork: real_readw(0x40, idx) = phys 0x400+idx
	return true;
}

// BIOS_AddKeyToBuffer (bios_keyboard.cpp:142).  NOTE: there is NO code==0 guard here -
// INT16 AH=05 calls this directly, so a 0 code IS stored in the ring.  Returns false
// only when the ring is full.  Slot addressing: the fork uses real_writew(0x40, tail,..)
// = phys 0x400+tail; with start=0x1E that is exactly BDA_BUFFER + (tail - start).
bool StjrKbd::biosAddKeyToBuffer(uint16_t code) {
	if (rd8(BDA_FLAGS2) & 0x08) return true;          // pause flag: swallow
	uint16_t start = rd16(BDA_START), end = rd16(BDA_END);
	uint16_t head = rd16(BDA_HEAD), tail = rd16(BDA_TAIL);
	uint16_t ttail = tail + 2;
	if (ttail >= end) ttail = start;
	if (ttail == head) return false;                  // full
	wr16(BDA_BUFFER + (tail - start), code);          // fork: real_writew(0x40, tail, code)
	wr16(BDA_TAIL, ttail);
	return true;
}
// add_key (bios_keyboard.cpp:169): skips a zero code.  This is the IRQ1 path
// (IRQ1_Handler -> add_key).  Returns true for a skipped zero so callers can ignore it.
bool StjrKbd::addKeyToBuffer(uint16_t code) {
	if (code == 0) return true;
	return biosAddKeyToBuffer(code);
}

bool StjrKbd::getKey(uint16_t &code) {
	uint16_t start = rd16(BDA_START), end = rd16(BDA_END);
	uint16_t head = rd16(BDA_HEAD), tail = rd16(BDA_TAIL);
	if (head == tail) return false;
	uint16_t thead = head + 2;
	if (thead >= end) thead = start;
	wr16(BDA_HEAD, thead);
	code = rd16(BDA_BUFFER + (head - start));         // fork: real_readw(0x40, head_old)
	return true;
}

bool StjrKbd::checkKey(uint16_t &code) {
	uint16_t head = rd16(BDA_HEAD), tail = rd16(BDA_TAIL);
	if (head == tail) return false;
	code = rd16(BDA_BUFFER + (head - rd16(BDA_START))); // fork: real_readw(0x40, head)
	return true;
}

// ----------------------------------------------------------------------------
// IRQ1_Handler (bios_keyboard.cpp:233) - one scancode in, BDA ring + flags out.
// This is what the ROM INT 09 trampoline calls through INT 15h AH=4F.
void StjrKbd::irq1(uint8_t scancode) {
	uint8_t flags1 = rd8(BDA_FLAGS1), flags2 = rd8(BDA_FLAGS2),
	        flags3 = rd8(BDA_FLAGS3), leds = rd8(BDA_LEDS);
	// CAN_USE_LOCK is defined for SDL >= 1.2.14, so the SDL-state hacks are off.

	// The ROM INT 09 calls INT 15h AH=4F first (keyboard-inhibit / "data in output
	// buffer" check); a CF=1 result would skip this scancode.  In this model the
	// output buffer is always drained (collapsed KEYDELAY), so the check passes.

	switch (scancode) {
	case 0xfa: break;                                  // ack: do nothing
	case 0xe1: flags3 |= 0x01; break;                  // extended key (pause)
	case 0xe0: flags3 |= 0x02; break;                  // extended key prefix
	case 0x1d:                                          // left ctrl press
		if (!(flags3 & 0x01)) {
			flags1 |= 0x04;
			if (flags3 & 0x02) flags3 |= 0x04; else flags2 |= 0x01;
		}
		break;
	case 0x9d:                                          // left ctrl release
		if (!(flags3 & 0x01)) {
			if (flags3 & 0x02) flags3 &= ~0x04; else flags2 &= ~0x01;
			if (!((flags3 & 0x04) || (flags2 & 0x01))) flags1 &= ~0x04;
		}
		break;
	case 0x2a: flags1 |= 0x02; break;                   // left shift press
	case 0xaa: flags1 &= ~0x02; break;                  // left shift release
	case 0x36: flags1 |= 0x01; break;                   // right shift press
	case 0xb6: flags1 &= ~0x01; break;                  // right shift release
	case 0x38:                                          // left alt press
		flags1 |= 0x08;
		if (flags3 & 0x02) flags3 |= 0x08; else flags2 |= 0x02;
		break;
	case 0xb8:                                          // left alt release
		if (flags3 & 0x02) flags3 &= ~0x08; else flags2 &= ~0x02;
		if (!((flags3 & 0x08) || (flags2 & 0x02))) {
			flags1 &= ~0x08;
			uint8_t token = rd8(BDA_TOKEN);
			if (token != 0) { addKeyToBuffer(token); wr8(BDA_TOKEN, 0); }
		}
		break;
	case 0x3a: flags2 |= 0x40; break;                           // caps lock press
	case 0xba: flags1 ^= 0x40; flags2 &= ~0x40; leds ^= 0x04; break;  // caps lock release
	case 0x45:                                                  // num lock press
		if (flags3 & 0x01) {                                    // part of pause (e1 45)
			flags3 &= ~0x01;
			wr8(BDA_FLAGS3, flags3);
			if (flags2 & 1) { /* ctrl-pause: not handled */ }
			else if ((flags2 & 8) == 0) { /* pause loop: not modelled */ }
		} else {
			flags2 |= 0x20;                                     // num lock (CAN_USE_LOCK)
		}
		break;
	case 0xc5:                                                  // num lock release
		if (flags3 & 0x01) { flags3 &= ~0x01; }
		else { flags1 ^= 0x20; leds ^= 0x02; flags2 &= ~0x20; }
		break;
	case 0x46: flags2 |= 0x10; break;                           // scroll lock press
	case 0xc6: flags1 ^= 0x10; flags2 &= ~0x10; leds ^= 0x01; break;  // scroll lock release
	case 0xd2:                                                  // insert (keypad)
		if (flags3 & 0x02) { flags1 ^= 0x80; flags2 &= ~0x80; }
		else { flags3 &= ~0x02; break; }                        // normal release
		break;
	case 0x47: case 0x48: case 0x49: case 0x4b: case 0x4c: case 0x4d:
	case 0x4f: case 0x50: case 0x51: case 0x52: case 0x53: {     // keypad / arrows
		if (flags3 & 0x02) {                                   // extended (e0 prefix)
			if (scancode == 0x52) flags2 |= 0x80;            // insert pressed
			uint16_t asc;
			if (flags1 & 0x08) asc = (uint16_t)(kScanToScanAscii[scancode].alt + 0x5000);
			else if (flags1 & 0x04) asc = (uint16_t)(kScanToScanAscii[scancode].control & 0xff00) | 0xe0;
			else if ((flags1 & 0x03) || (flags1 & 0x20)) asc = (uint16_t)(kScanToScanAscii[scancode].shift & 0xff00) | 0xe0;
			else asc = (uint16_t)(kScanToScanAscii[scancode].normal & 0xff00) | 0xe0;
			addKeyToBuffer(asc);
			break;
		}
		uint16_t asc;
		if (flags1 & 0x08) {                                   // alt: accumulate token
			uint8_t token = rd8(BDA_TOKEN);
			token = (uint8_t)(token * 10 + (kScanToScanAscii[scancode].alt & 0xff));
			wr8(BDA_TOKEN, token);
		} else if (flags1 & 0x04) asc = kScanToScanAscii[scancode].control;
		else if ((flags1 & 0x03) || (flags1 & 0x20)) asc = kScanToScanAscii[scancode].shift;
		else asc = kScanToScanAscii[scancode].normal;
		addKeyToBuffer(asc);
		break;
	}
	default: {                                                // normal key
		if (scancode & 0x80) { flags3 &= ~0x02; break; }      // key release
		if (scancode > 83) { flags3 &= ~0x02; break; }        // > MAX_SCAN_CODE: ignore
		uint16_t asc;
		if (flags1 & 0x08) asc = kScanToScanAscii[scancode].alt;
		else if (flags1 & 0x04) asc = kScanToScanAscii[scancode].control;
		else if (flags1 & 0x03) asc = kScanToScanAscii[scancode].shift;
		else asc = kScanToScanAscii[scancode].normal;
		if (flags1 & 0x40) {                                   // caps lock active
			if (flags1 & 0x03) {                               // shift held: cancel
				if (((asc & 0xff) > 0x40) && ((asc & 0xff) < 0x5b))
					asc = kScanToScanAscii[scancode].normal;
			} else {
				if (((asc & 0xff) > 0x60) && ((asc & 0xff) < 0x7b))
					asc = kScanToScanAscii[scancode].shift;
			}
		}
		if (flags3 & 0x02) {                                   // extended (e0 prefix)
			if (scancode == 0x1c) {                            // enter on keypad
				if (flags1 & 0x08) asc = 0xa600;
				else asc = (asc & 0xff) | 0xe000;
			} else if (scancode == 0x35) {                     // slash on keypad
				if (flags1 & 0x08) asc = 0xa400;
				else if (flags1 & 0x04) asc = 0x9500;
				else asc = 0xe02f;
			}
		}
		addKeyToBuffer(asc);
		break;
	}
	}
	// irq1_end (bios_keyboard.cpp:442)
	if (scancode != 0xe0) flags3 &= ~0x02;
	if ((scancode & 0x80) == 0) flags2 &= 0xf7;
	wr8(BDA_FLAGS1, flags1);
	wr8(BDA_FLAGS2, flags2);
	wr8(BDA_FLAGS3, flags3);
	wr8(BDA_LEDS, leds);
}

static bool isEnhancedKeyLocal(uint16_t &key);

// ----------------------------------------------------------------------------
// INT16_Handler (bios_keyboard.cpp:500).  Returns the INT 15h AH=4F CF result
// (true = "keyboard data in the output buffer", i.e. the ROM trampoline will
// NOT call IRQ1_Handler).  In this model there is never pending 8042 output
// data, so it always returns false.
bool StjrKbd::int16(Stjr86Cpu &cpu, uint8_t ah) {
	// The ROM INT 09 trampoline already did `in al,60h; mov ah,4Fh; stc; int 15h`.
	// AH=4F asks "is there keyboard data in the output buffer?"; CF=1 means yes.
	// Our 8042 model drains the buffer on every read, so the answer is always no.
	// (If we ever model the KEYDELAY timer for real, return _p60changed here.)
	uint16_t temp = 0;
	switch (ah) {
	case 0x00:                                   // get keystroke (blocking)
		if (getKey(temp) && !isEnhancedKeyLocal(temp)) cpu.r.ax = temp;
		else { /* idle loop: no key */ }
		return false;
	case 0x10:                                   // get keystroke (enhanced)
		if (getKey(temp)) {
			if (((temp & 0xff) == 0xf0) && (temp >> 8)) temp &= 0xff00;
			cpu.r.ax = temp;
		}
		return false;
	case 0x01:                                   // check for keystroke
		cpu.setFlag(Stjr86Cpu::fIF, true);       // STI after IRET (the BIOS does this)
		// The fork loops, dropping enhanced keys at the head until a normal key or empty:
		for (;;) {
			if (checkKey(temp)) {
				if (!isEnhancedKeyLocal(temp)) { cpu.r.ax = temp; cpu.setFlag(Stjr86Cpu::fZF, false); break; }
				else { getKey(temp); }            // drop enhanced key, keep looping
			} else {
				cpu.setFlag(Stjr86Cpu::fZF, true);
				break;
			}
		}
		return false;
	case 0x11:                                   // check for keystroke (enhanced)
		if (!checkKey(temp)) cpu.setFlag(Stjr86Cpu::fZF, true);
		else {
			cpu.setFlag(Stjr86Cpu::fZF, false);
			if (((temp & 0xff) == 0xf0) && (temp >> 8)) temp &= 0xff00;
			cpu.r.ax = temp;
		}
		return false;
	case 0x02: cpu.r.ax = (uint16_t)((cpu.r.ax & 0xff00) | rd8(BDA_FLAGS1)); return false;        // get shift flags
	case 0x03: {                                 // set typematic rate and delay
		// The game never calls this (it uses the BIOS default); modelled for
		// completeness.  IO_Write(0x60,...) -> writePort60.
		uint8_t al = (uint8_t)(cpu.r.ax & 0xff), bh = (uint8_t)(cpu.r.bx >> 8), bl = (uint8_t)(cpu.r.bx & 0xff);
		if (al == 0x00) { writePort60(0xf3); writePort60(0x20); }
		else if (al == 0x05) { writePort60(0xf3); writePort60((uint8_t)(((bh & 3) << 5) | (bl & 0x1f))); }
		return false;
	}
	// AH=05: fork calls BIOS_AddKeyToBuffer directly (NO code==0 guard) - a 0 CX is stored.
	case 0x05: cpu.r.ax = (uint16_t)((cpu.r.ax & 0xff00) | (biosAddKeyToBuffer(cpu.r.cx) ? 0 : 1)); return false;  // store keystroke
	case 0x12: cpu.r.ax = (uint16_t)((rd8(BDA_FLAGS2) << 8) | rd8(BDA_FLAGS1)); return false;  // extended shift
	case 0x55: return false;                     // TSR-compatible call (no-op)
	default:
		// INT16:Unhandled - DOSBox logs an error and returns.  The ROM trampoline
		// for an unknown AH would INT 15h with the unknown AH; we return CF=0.
		return false;
	}
}

// IsEnhancedKey (bios_keyboard.cpp:472)
static bool isEnhancedKeyLocal(uint16_t &key) {
	if ((key >> 8) == 0xe0) {
		if ((key & 0xff) == 0x0a || (key & 0xff) == 0x0d) key = (key & 0xff) | 0x1c00;
		else key = (key & 0xff) | 0x3500;
		return false;
	}
	if ((key >> 8) > 0x84 || ((key & 0xff) == 0xf0 && (key >> 8))) return true;
	if ((key >> 8) && ((key & 0xff) == 0xe0)) key &= 0xff00;
	return false;
}

} // namespace Startrek
