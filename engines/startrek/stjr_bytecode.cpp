/* ScummVM - Graphic Adventure Engine
 *
 * Implementation of the STJR RDF bytecode interpreter (see stjr_bytecode.h).
 * See STJR_NOTES.md §2.0 for the bytecode format.
 */

#include "stjr_bytecode.h"

#include "common/debug.h"
#include "common/debug-channels.h"
#include "common/str.h"

namespace StarTrek {
namespace StjrBytecode {

namespace {

// The dispatch call: 2e ff 1e 00 00 (lcall cs:[0x0000]).
constexpr byte kDispatch[5] = { 0x2e, 0xff, 0x1e, 0x00, 0x00 };

bool isDispatch(const byte *d, uint16 off, size_t size) {
	if ((size_t)off + 5 > size) return false;
	return memcmp(d + off, kDispatch, 5) == 0;
}

// True if `b` is a push-reg opcode (50-57: push ax..di).
bool isPushReg(byte b) { return b >= 0x50 && b <= 0x57; }

} // End of anonymous namespace

Interpreter::Interpreter() = default;
Interpreter::~Interpreter() = default;

uint16 Interpreter::findEntry() const {
	// The header ends with an "SP" marker; code starts at SP+2.
	for (size_t i = 0; i + 1 < _size; i++) {
		if (_data[i] == 0x53 && _data[i + 1] == 0x50) {
			return (uint16)(i + 2);
		}
	}
	return 0;
}

void Interpreter::findDispatches() {
	_dispatches.clear();
	for (size_t i = 0; i + 5 <= _size; i++) {
		if (isDispatch(_data, (uint16)i, _size)) {
			_dispatches.push_back((uint16)i);
			i += 4; // skip the rest of this dispatch
		}
	}
}

bool Interpreter::load(const byte *data, size_t size) {
	_data = data;
	_size = size;
	_commands.clear();
	if (size < 0x40) return false;

	_entry = findEntry();
	findDispatches();

	for (uint16 d : _dispatches) {
		Command cmd;
		if (decodeCommand(d, cmd)) {
			_commands.push_back(cmd);
		}
	}
	return true;
}

bool Interpreter::decodeCommand(uint16 dispatchOff, Command &out) const {
	out.pc = dispatchOff;
	out.cmdId = 0;
	out.args.clear();

	// The number of pushed words is given by the 'add sp, NN' that follows the
	// dispatch (at dispatchOff+5, bytes 83 c4 NN): NN/2 words were pushed.
	size_t d = dispatchOff;
	size_t argCount = 0;
	if (d + 8 <= _size && _data[d + 5] == 0x83 && _data[d + 6] == 0xc4) {
		argCount = _data[d + 7] / 2;
	}

	// Walk backwards from the dispatch, collecting exactly argCount pushes.
	size_t j = dispatchOff;
	Common::Array<uint16> pushed; // in push order (first-pushed first)
	for (size_t k = 0; k < argCount && j > 0; k++) {
		uint16 pushVal = 0;
		size_t pushSize = 0;
		if (j >= 1 && isPushReg(_data[j - 1])) {
			// push reg (1 byte): value is a register (0 statically)
			pushVal = 0;
			pushSize = 1;
		} else if (j >= 2 && _data[j - 2] == 0x6a) {
			// push imm8 (2 bytes)
			pushVal = _data[j - 1];
			pushSize = 2;
		} else if (j >= 3 && _data[j - 3] == 0x68) {
			// push imm16 (3 bytes)
			pushVal = _data[j - 2] | (_data[j - 1] << 8);
			pushSize = 3;
		} else {
			break; // ran out of pushes
		}
		pushed.push_back(pushVal);
		j -= pushSize;
	}

	// The push immediately before the dispatch is the stack top at call time,
	// i.e. the cmdId (x86 pushes args right-to-left, so the last push is the
	// first arg the callee reads). Our backward scan found that push first, so
	// it is pushed[0]. The remaining pushes (further from the dispatch) are the
	// other args, but in REVERSE push order (last-pushed first). Reverse them so
	// out.args is in first-pushed-first order (matching rdftool2.py's
	// convention, where args[0] is the first value pushed = the primary arg,
	// e.g. the 0x0f Talk command's object index).
	if (!pushed.empty()) {
		out.cmdId = pushed[0];
		for (size_t i = pushed.size(); i-- > 1;) {
			out.args.push_back(pushed[i]);
		}
	}
	return true;
}

void Interpreter::talkableObjectIndices(Common::Array<uint16> &out) const {
	out.clear();
	for (const Command &c : _commands) {
		if (isTalkCommand(c.cmdId) && !c.args.empty()) {
			// The 0x0f Talk command's first arg is the object index of the NPC.
			out.push_back(c.args[0]);
		}
	}
}

void Interpreter::npcDialogueLineLabels(uint16 objIndex,
                                        Common::Array<uint16> &outLineLabelPtrs) const {
	outLineLabelPtrs.clear();
	// Walk the commands in order. A 0x0f (Talk) command sets the current speaker
	// (its arg0 = the object index); the 0x01 (dialogue-line) commands that follow
	// it, up to the next 0x0f, are that speaker's lines. Each 0x01's arg3 is a
	// label pointer identifying the line. Collect those for the requested NPC.
	bool inSpeaker = false;
	uint16 curSpeaker = 0;
	for (const Command &c : _commands) {
		if (isTalkCommand(c.cmdId)) {
			inSpeaker = true;
			curSpeaker = c.args.empty() ? 0 : c.args[0];
		} else if (isLineCommand(c.cmdId) && inSpeaker && curSpeaker == objIndex) {
			// The 0x01 args: [0, 0xff, 0xff, labelPtr, N] -> arg3 is the label pointer.
			if (c.args.size() >= 4) {
				outLineLabelPtrs.push_back(c.args[3]);
			}
		}
	}
}

void Interpreter::dumpDebug(uint32 channel, const Common::String &roomName) const {
	(void)channel;
	debug("STJR BYTECODE %s: entry=0x%04x, %d commands\n",
	      roomName.c_str(), _entry, (int)_commands.size());
	// Print the first 20 commands with args (the full histogram is computed by
	// the RE tools; we keep the dump simple).
	for (size_t i = 0; i < _commands.size() && i < 20; i++) {
		const Command &c = _commands[i];
		Common::String a;
		for (uint16 v : c.args) a.append(Common::String::format("0x%03x ", v));
		debug("  0x%04x cmd=0x%02x args=[%s]\n", c.pc, c.cmdId, a.c_str());
	}
	// cmdId histogram (for verification against rdftool2.py).
	int hist[256] = {0};
	for (const Command &c : _commands) {
		hist[c.cmdId & 0xff]++;
	}
	Common::String h;
	for (int i = 0; i < 256; i++) {
		if (hist[i]) {
			h += Common::String::format("0x%02x:%d ", i, hist[i]);
		}
	}
	debug("  histogram: %s\n", h.c_str());
	// Per-NPC dialogue line associations (0x0f speaker -> 0x01 line-label pointers).
	Common::Array<uint16> talkables;
	talkableObjectIndices(talkables);
	for (uint16 spk : talkables) {
		Common::Array<uint16> lines;
		npcDialogueLineLabels(spk, lines);
		Common::String l;
		for (uint16 lp : lines)
			l += Common::String::format("0x%04x ", lp);
		debug("  speaker 0x%02x: %d line-labels [%s]\n", spk, (int)lines.size(), l.c_str());
	}
}

bool Interpreter::decodeInsn(uint16 off, Common::String &mnemonic, uint16 &size,
                             uint16 &imm, bool &hasImm) const {
	// Minimal 16-bit x86 decoder for the instruction subset the bytecode uses.
	// This is used for the forward walk (glue simulation); the command decode
	// (decodeCommand) is the robust path.
	hasImm = false;
	imm = 0;
	size_t u = off;
	if (u + 1 > _size) return false;
	byte b0 = _data[u];

	switch (b0) {
	case 0x6a: // push imm8
		if (u + 2 > _size) return false;
		mnemonic = "push"; size = 2; imm = _data[u + 1]; hasImm = true;
		return true;
	case 0x68: // push imm16
		if (u + 3 > _size) return false;
		mnemonic = "push"; size = 3; imm = _data[u + 1] | (_data[u + 2] << 8); hasImm = true;
		return true;
	case 0x83: // add sp, imm8 (the bytecode only uses add sp,NN)
		if (u + 3 > _size) return false;
		if (_data[u + 1] == 0xc4) { // add sp, imm8
			mnemonic = "addsp"; size = 3; imm = _data[u + 2]; hasImm = true;
			return true;
		}
		mnemonic = "addimm"; size = 3; imm = _data[u + 2]; hasImm = true;
		return true;
	case 0xc3: // ret
		mnemonic = "ret"; size = 1; return true;
	case 0xc2: // ret imm16
		if (u + 3 > _size) return false;
		mnemonic = "ret"; size = 3; imm = _data[u + 1] | (_data[u + 2] << 8); hasImm = true;
		return true;
	case 0xeb: // jmp short
		if (u + 2 > _size) return false;
		mnemonic = "jmp"; size = 2;
		imm = (uint16)(off + 2 + (int16)(int8)_data[u + 1]); hasImm = true;
		return true;
	case 0xe9: // jmp near (16-bit target in a 16-bit image)
		if (u + 3 > _size) return false;
		mnemonic = "jmp"; size = 3;
		imm = _data[u + 1] | (_data[u + 2] << 8); hasImm = true;
		return true;
	case 0xb0: case 0xb1: case 0xb2: case 0xb3:
	case 0xb4: case 0xb5: case 0xb6: case 0xb7: // mov reg, imm8
		if (u + 2 > _size) return false;
		mnemonic = "mov"; size = 2; imm = _data[u + 1]; hasImm = true;
		return true;
	case 0xb8: case 0xb9: case 0xba: case 0xbb:
	case 0xbc: case 0xbd: case 0xbe: case 0xbf: // mov reg, imm16
		if (u + 3 > _size) return false;
		mnemonic = "mov"; size = 3; imm = _data[u + 1] | (_data[u + 2] << 8); hasImm = true;
		return true;
	default:
		if (isPushReg(b0)) { // push reg
			mnemonic = "pushreg"; size = 1; return true;
		}
		// 0f-prefixed and others: treat as a 1-byte skip (we don't model them).
		mnemonic = "skip"; size = 1; return true;
	}
}

} // End of namespace StjrBytecode
} // End of namespace StarTrek
