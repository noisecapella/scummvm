/* ScummVM - Graphic Adventure Engine
 *
 * A bytecode interpreter for the STJR RDF "bytecode", which is in fact real
 * 16-bit x86 machine code (see STJR_NOTES.md §2.0). Each command is a stub:
 * a series of `push` instructions followed by the dispatch call `lcall cs:[0]`
 * (2e ff 1e 00 00), then `add sp, NN` to pop the args. The interpreter walks
 * the code PC-driven, simulates the stack + 16-bit registers, and captures
 * each dispatch (cmdId + args) so the command handlers can be re-implemented
 * in C++ (Option B: the "middle ground").
 *
 * The RDF interleaves code blocks (dense command stubs) with data blocks
 * (object tables, label tables, dialogue strings). The interpreter walks a
 * code block until it reaches a block boundary (a gap where the next dispatch
 * is far away = a data block), then resumes at the next code block. The
 * dispatch offsets are found by scanning for the 2e ff 1e 00 00 pattern, which
 * is robust against the interleaved data.
 */

#ifndef STARTREK_STJR_BYTECODE_H
#define STARTREK_STJR_BYTECODE_H

#include "common/array.h"
#include "common/str.h"
#include "common/scummsys.h"

namespace StarTrek {
namespace StjrBytecode {

// A single decoded command (one dispatch call).
struct Command {
	uint16 pc;        // offset of the dispatch call in the RDF
	uint16 cmdId;     // the command id (top of stack at dispatch)
	Common::Array<uint16> args; // the pushed args, first-pushed first (cmdId excluded)
};

// A 16-bit x86 register file (the subset the bytecode uses).
struct Regs {
	uint16 ax = 0, bx = 0, cx = 0, dx = 0;
	uint16 si = 0, di = 0, bp = 0;
};

// The interpreter: loads an RDF, finds all dispatches, and decodes each
// command (cmdId + args) by walking the code and simulating the stack.
class Interpreter {
public:
	Interpreter();
	~Interpreter();

	// Load and parse an RDF buffer. Returns the number of commands decoded.
	bool load(const byte *data, size_t size);

	const Common::Array<Command> &commands() const { return _commands; }
	const byte *data() const { return _data; }
	size_t size() const { return _size; }

	// The code entry point (SP marker + 2), or 0 if not found.
	uint16 entry() const { return _entry; }

	// Dump the decoded commands to the debug log. `channel` is the engine's
	// debug channel (e.g. StarTrek::kDebugGeneral). For RE/verification.
	void dumpDebug(uint32 channel, const Common::String &roomName) const;

	// The set of object indices that have a 0x0f (Talk) command — i.e. the
	// talkable NPCs in this room. Used to gate the Talk verb so only the real
	// talkable characters respond (others fall through to the default).
	void talkableObjectIndices(Common::Array<uint16> &out) const;

	// Per-NPC dialogue line associations, decoded from the 0x0f (Talk) -> 0x01
	// (dialogue line) command structure. For each talkable object index, returns
	// the list of *label pointers* (arg3 of the 0x01 commands that follow its
	// 0x0f, up to the next 0x0f) that identify the dialogue lines that NPC says.
	// The label pointer resolves (via the label table) to a label name, whose
	// prefix identifies the NPC. This is the decoded per-NPC routing *structure*;
	// the exact line-to-conversation-state mapping still needs the register
	// simulation, but this gives the line *ownership* per NPC.
	void npcDialogueLineLabels(uint16 objIndex,
	                           Common::Array<uint16> &outLineLabelPtrs) const;

	// True if `cmdId` is the Talk command (0x0f).
	static bool isTalkCommand(uint16 cmdId) { return cmdId == 0x0f; }
	// True if `cmdId` is the dialogue-line command (0x01).
	static bool isLineCommand(uint16 cmdId) { return cmdId == 0x01; }

private:
	const byte *_data = nullptr;
	size_t _size = 0;
	uint16 _entry = 0;
	Common::Array<Command> _commands;
	Common::Array<uint16> _dispatches; // offsets of every dispatch call

	// Find the code entry (SP marker + 2).
	uint16 findEntry() const;
	// Find every dispatch call (2e ff 1e 00 00) in the buffer.
	void findDispatches();
	// Decode a single command at a dispatch offset by scanning backwards for
	// the push instructions that feed it. Returns true on success.
	bool decodeCommand(uint16 dispatchOff, Command &out) const;
	// Decode one 16-bit x86 instruction at `off`. Fills `mnemonic`/`size` and
	// returns the next PC. Returns false if the bytes are not a valid
	// instruction (i.e. we hit data).
	bool decodeInsn(uint16 off, Common::String &mnemonic, uint16 &size,
	                uint16 &imm, bool &hasImm) const;
};

} // End of namespace StjrBytecode
} // End of namespace StarTrek

#endif
