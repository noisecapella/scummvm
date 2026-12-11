/* ScummVM - Graphic Adventure Engine
 *
 * ScummVM is the legal property of its developers, whose names
 * are too numerous to list here. Please refer to the COPYRIGHT
 * file distributed with this source distribution.
 *
 * This program is free software: you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation, either version 3 of the License, or
 * (at your option) any later version.
 *
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License
 * along with this program.  If not, see <http://www.gnu.org/licenses/>.
 *
 */

#ifndef STARTREK_STJR_ROOM_H
#define STARTREK_STJR_ROOM_H

#include "common/str.h"

#include <vector>

namespace Common {
class MemoryReadStreamEndian;
}

namespace StarTrek {

/** One dialogue line: "#<roomTag>-<n>#<text>" (see STJR_NOTES 15.4 / 15.6). */
struct StjrDialogue {
	Common::String tag;   // e.g. "NM2-12"
	Common::String text;  // the spoken line
	// True if this line is character *speech* (a line someone says in a Talk
	// exchange). False if it is an object *description* / tricorder scan (a
	// LOOK line). The room's dialogue pool mixes both; the Talk verb should
	// only surface speech lines so talking to a person doesn't show "A large
	// wooden table". Classified by stjrClassifyDialogue() at parse time.
	bool isSpeech = true;
};

/**
 * An interactive object's screen anchor point, parsed from the RDF object/verb
 * block (see STJR_NOTES 16.x).
 *
 * In the object table, primary interactable objects are stored as 8-byte
 * records: 0xffff, id, x, y (little-endian u16 each). The 0xffff is a per-
 * record marker; `id` indexes the object (correlates with the label table);
 * (x,y) is the object's screen anchor in the 640x480 room (verified against
 * rendered screenshots - the anchors land on the door, crates, etc.).
 *
 * A special id of 32 (0x20) with a small x (near the left edge) is present in
 * most rooms and appears to be a room-marker (spawn/exit trigger), not a
 * normal clickable object.
 */
struct StjrObject {
	uint16 id = 0;
	int16 x = 0;
	int16 y = 0;
};

/**
 * Parsed STJR RDF room file.
 *
 * An RDF file is: <u16 header> + "SP" marker + room code + data section.
 *   - Episode/main rooms (header u16[3] == 0x211): 8-word header.
 *   - Sub-rooms (header u16[3] == 0x111/0x110):     23-word header.
 *   - Pure scripts (*S.RDF, RANDOM.RDF): no header, dialogue only.
 *
 * header[3] = version, header[4] = offset of the object/clickable/verb block
 * (STJR_NOTES 15.6 / 15.7c: NOT an exit offset - the room-transition mechanism
 * is elsewhere; see the 0x18 gate commands in episode files). The object/label
 * table holds the room's clickable object, NPC, item and dialogue-trigger names.
 */
struct StjrRoom {
	Common::String name;      // e.g. "noman2" (without extension)
	bool valid = false;
	bool isScript = false;
	bool isEpisode = false;   // version 0x211
	bool isBridge = false;    // the Enterprise bridge hub room (synthesized)
	uint16 version = 0;
	uint16 objectTableOffset = 0;  // header[4]: offset of the object/verb block
	std::vector<uint16> header;
	std::vector<Common::String> labels;  // object/NPC/item/dialogue-trigger names
	std::vector<Common::String> verbs;   // "?verb?" strings
	std::vector<StjrDialogue> dialogue;
	std::vector<StjrObject> objects;     // clickable object anchor points (id,x,y)
	// Object indices that have a 0x0f (Talk) bytecode command — the talkable
	// NPCs in this room (decoded by the StjrBytecode interpreter). Empty if the
	// bytecode wasn't decoded. Used to gate the Talk verb so only real talkable
	// characters respond.
	std::vector<uint16> talkableObjects;

	// The dominant dialogue-tag prefix in this room (e.g. "NM" for the Nomans,
	// "F" for the Federation). Most rooms are dominated by a single character,
	// so the Talk verb can filter dialogue to this character's lines. Empty if
	// there is no clear dominant prefix.
	Common::String dominantPrefix;

	bool empty() const { return !valid; }
	int dialogueCount() const { return (int)dialogue.size(); }
	int objectCount() const { return (int)objects.size(); }

	// Does this dialogue line belong to the dominant character? (Used by the
	// Talk verb to show the right character's lines.) If no dominant prefix is
	// set, every line is accepted.
	bool isDominantLine(const StjrDialogue &d) const;

	// Number of speech (Talk) lines in this room.
	int speechCount() const;
};

/**
 * Parse an STJR RDF room file from an already-loaded memory stream.
 * The stream must point at the start of the .RDF file.
 */
void parseStjrRoom(const Common::String &name, Common::MemoryReadStreamEndian *stream, StjrRoom &out);

} // End of namespace StarTrek

#endif
