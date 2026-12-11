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

#include "startrek/stjr_room.h"

#include "common/memstream.h"
#include "common/str.h"

#include <utility>

#include <cstring>

namespace StarTrek {

namespace {

// A label/object name: 2-16 chars, lowercase/digits/underscore only (no '?'/'A-Z').
bool isLabelName(const Common::String &s) {
	if (s.size() < 2 || s.size() > 16) {
		return false;
	}
	for (size_t i = 0; i < s.size(); i++) {
		byte c = (byte)s[i];
		bool ok = (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_';
		if (!ok) {
			return false;
		}
	}
	return true;
}

// A printable ASCII string (for dialogue text / verb stubs).
bool isPrintable(const Common::String &s) {
	for (size_t i = 0; i < s.size(); i++) {
		byte c = (byte)s[i];
		if (c < 32 || c >= 127) {
			return false;
		}
	}
	return !s.empty();
}

bool stringListContains(const std::vector<Common::String> &list, const Common::String &s) {
	for (size_t i = 0; i < list.size(); i++) {
		if (list[i] == s) {
			return true;
		}
	}
	return false;
}

// Read a NUL-terminated C string from a byte buffer.
Common::String cstr(const byte *data, size_t off, size_t len, size_t maxLen = 64) {
	if (off >= len) {
		return Common::String();
	}
	size_t e = off;
	while (e < len && e - off < maxLen && data[e] != 0) {
		e++;
	}
	return Common::String((const char *)data + off, e - off);
}

// Read a run of NUL-terminated strings from a byte buffer (stops at first non-matching).
std::vector<Common::String> stringTable(const byte *data, size_t off, size_t len,
										bool (*match)(const Common::String &), size_t maxCount) {
	std::vector<Common::String> out;
	size_t pos = off;
	while (out.size() < maxCount) {
		Common::String s = cstr(data, pos, len, 40);
		if (!match(s)) {
			break;
		}
		out.push_back(s);
		size_t e = pos;
		while (e < len && data[e] != 0) {
			e++;
		}
		if (e >= len) {
			break;
		}
		pos = e + 1;
	}
	return out;
}

// Find the "SP" marker: an even offset whose next byte looks like x86 code.
size_t findSpMarker(const byte *data, size_t len) {
	for (size_t i = 0; i + 3 <= len; i++) {
		if (data[i] == 'S' && data[i + 1] == 'P' && (i % 2 == 0)) {
			byte next = data[i + 2];
			switch (next) {
			case 0x6a: case 0x68: case 0x50: case 0x51: case 0x52:
			case 0x53: case 0x54: case 0x55: case 0x56: case 0x57:
			case 0xbb: case 0xb8: case 0xba: case 0xbc: case 0xbe:
			case 0xb0: case 0xb4: case 0xb6: case 0x2e: case 0x8b:
				return i;
			default:
				break;
			}
		}
	}
	return (size_t)-1;
}

// Scan for the label-name table: a run of 4+ consecutive pure name strings.
std::vector<Common::String> findLabelTable(const byte *data, size_t len, size_t start) {
	std::vector<Common::String> out;
	for (size_t pos = start; pos + 12 <= len; pos += 2) {
		size_t cnt = 0;
		size_t p = pos;
		while (cnt < 6) {
			size_t e = p;
			while (e < len && e - p < 18 && data[e] != 0) {
				e++;
			}
			if (e >= len || e - p < 2 || e - p > 16) {
				break;
			}
			Common::String s((const char *)data + p, e - p);
			if (!isLabelName(s)) {
				break;
			}
			cnt++;
			p = e + 1;
		}
		if (cnt >= 4) {
			// Found the start; collect the full run.
			p = pos;
			while (out.size() < 128) {
				size_t e = p;
				while (e < len && data[e] != 0) {
					e++;
				}
				if (e >= len || e - p < 2 || e - p > 16) {
					break;
				}
				Common::String s((const char *)data + p, e - p);
				if (!isLabelName(s)) {
					break;
				}
				out.push_back(s);
				p = e + 1;
			}
			break;
		}
	}
	return out;
}

// Extract the clickable-object anchor records (0xffff, id, x, y) from the
// object/verb block. Records are 8 bytes each and appear as the longest
// consecutive (step 8) run of valid records. A record is valid when:
//   - the leading u16 is 0xffff (record marker)
//   - 0 < id < 0x40   (object index, small)
//   - x < 0x300, y < 0x240   (screen coords within 640x480, with margin)
void extractObjects(const byte *data, size_t len, std::vector<StjrObject> &out) {
	struct Rec { size_t off; uint16 id; int16 x; int16 y; };
	std::vector<Rec> recs;
	for (size_t p = 0; p + 8 <= len; p += 2) {
		uint16 m = (uint16)(data[p] | (data[p + 1] << 8));
		if (m != 0xffff) {
			continue;
		}
		uint16 id = (uint16)(data[p + 2] | (data[p + 3] << 8));
		int16 x = (int16)(data[p + 4] | (data[p + 5] << 8));
		int16 y = (int16)(data[p + 6] | (data[p + 7] << 8));
		if (id > 0 && id < 0x40 && x >= 0 && x < 0x300 && y >= 0 && y < 0x240) {
			recs.push_back(Rec{p, id, x, y});
		}
	}
	if (recs.empty()) {
		return;
	}
	// Find the longest consecutive (step 8) run.
	std::vector<Rec> best, cur;
	best.push_back(recs[0]);
	cur.push_back(recs[0]);
	for (size_t i = 1; i < recs.size(); i++) {
		if (recs[i].off == recs[i - 1].off + 8) {
			cur.push_back(recs[i]);
		} else {
			if (cur.size() > best.size()) {
				best = cur;
			}
			cur.clear();
			cur.push_back(recs[i]);
		}
	}
	if (cur.size() > best.size()) {
		best = cur;
	}
	for (size_t i = 0; i < best.size(); i++) {
		StjrObject o;
		o.id = best[i].id;
		o.x = best[i].x;
		o.y = best[i].y;
		out.push_back(o);
	}
}

// Extract "#TAG-N#text" dialogue records from a byte buffer.
void extractDialogue(const byte *data, size_t len, std::vector<StjrDialogue> &out) {
	size_t i = 0;
	while (i < len) {
		while (i < len && data[i] != '#') {
			i++;
		}
		if (i >= len) {
			break;
		}
		size_t j = i + 1;
		while (j < len && data[j] != '#') {
			j++;
		}
		if (j >= len || j - (i + 1) > 16) {
			i++;
			continue;
		}
		Common::String tag((const char *)data + i + 1, j - (i + 1));
		size_t e = j + 1;
		while (e < len && data[e] != 0 && data[e] != '#') {
			e++;
		}
		Common::String text((const char *)data + j + 1, e - (j + 1));
		if (tag.size() >= 2 && isPrintable(tag) && !text.empty()) {
			StjrDialogue d;
			d.tag = tag;
			d.text = text;
			out.push_back(d);
		}
		i = j + 1;
	}
}

} // namespace

// Classify each dialogue line as speech (Talk) or description (LOOK). The room's
// dialogue pool mixes character speech with object descriptions / tricorder
// scans. A line is a *description* when it starts with an article/demonstrative
// ("A ", "The ", "This ", "These ", ...) or is a tricorder scan ("My tricorder",
// "The tricorder", "Nothing unusual") AND it contains no second-person / address
// markers ("you", "Jim", "Colonel", "Herr", "Captain", ...). Everything else is
// treated as speech. This keeps the Talk verb from surfacing pure object
// descriptions (e.g. "A large wooden table") while leaving LOOK lines intact.
namespace {
	const char *const kSpeechMarkers[] = {
		"you", "you're", "you'll", "I ", "I'm", "I've", "we ", "we're", "Jim",
		"Colonel", "Captain", "Herr", "Doctor", "Spock", "McCoy", "Kirk", "Sulu",
		"Fraulein", "my", "me", "don't", "won't", "can't", "should", "would",
		"could", "please", "thank", "right", "here", "that", "what", "why",
		"how", "do you", "is it", "are you", "aren't", "didn't",
	};
	// Case-insensitive substring search (Common::String has no containsIgnoreCase).
	bool ciContains(const Common::String &hay, const char *needle) {
		const size_t nl = strlen(needle);
		if (hay.size() < nl) {
			return false;
		}
		for (size_t i = 0; i + nl <= hay.size(); i++) {
			bool match = true;
			for (size_t k = 0; k < nl; k++) {
				char c = (char)hay[i + k];
				if (c >= 'A' && c <= 'Z') {
					c = (char)(c - 'A' + 'a');
				}
				if (c != needle[k]) {
					match = false;
					break;
				}
			}
			if (match) {
				return true;
			}
		}
		return false;
	}
	bool containsSpeechMarker(const Common::String &s) {
		for (size_t i = 0; i < sizeof(kSpeechMarkers) / sizeof(kSpeechMarkers[0]); i++) {
			if (ciContains(s, kSpeechMarkers[i])) {
				return true;
			}
		}
		return false;
	}
	bool startsWithDesc(const Common::String &s) {
		static const char *const kDescPrefixes[] = {
			"A ", "An ", "The ", "This ", "These ", "My tricorder", "The tricorder",
			"Nothing", "Except", "It's", "Human", "James T.", "Mr. Spock", "Dr. ",
			"Lieutenant", "Vulcans", "It is",
		};
		for (size_t i = 0; i < sizeof(kDescPrefixes) / sizeof(kDescPrefixes[0]); i++) {
			if (s.hasPrefix(kDescPrefixes[i])) {
				return true;
			}
		}
		return false;
	}
	void classifyDialogue(std::vector<StjrDialogue> &dlg) {
		for (StjrDialogue &d : dlg) {
			if (startsWithDesc(d.text) && !containsSpeechMarker(d.text)) {
				d.isSpeech = false;
			} else {
				d.isSpeech = true;
			}
		}
	}
} // namespace

void parseStjrRoom(const Common::String &name, Common::MemoryReadStreamEndian *stream, StjrRoom &out) {
	out = StjrRoom();
	out.name = name;
	if (!stream) {
		return;
	}
	int32 len = stream->size();
	if (len <= 0) {
		return;
	}
	std::vector<byte> buf((size_t)len);
	stream->read(buf.data(), (size_t)len);
	const byte *data = buf.data();

	size_t sp = findSpMarker(data, (size_t)len);
	if (sp == (size_t)-1) {
		// No header: pure script (dialogue only).
		out.valid = true;
		out.isScript = true;
		extractDialogue(data, (size_t)len, out.dialogue);
		classifyDialogue(out.dialogue);
		return;
	}

	out.valid = true;
	size_t n = sp / 2;
	out.header.resize(n);
	for (size_t k = 0; k < n; k++) {
		out.header[k] = (uint16)(data[k * 2] | (data[k * 2 + 1] << 8));
	}
	if (n > 3) {
		out.version = out.header[3];
	}
	if (n > 4) {
		out.objectTableOffset = out.header[4];
	}
	out.isEpisode = (out.version == 0x211);

	// Label table: try header[11], else scan for the name run.
	std::vector<Common::String> labels;
	if (n > 11 && out.header[11] < (size_t)len) {
		labels = stringTable(data, out.header[11], (size_t)len, isLabelName, 128);
	}
	if (labels.size() < 4) {
		labels = findLabelTable(data, (size_t)len, 0x30);
	}
	out.labels = labels;

	// Clickable object anchor records (0xffff, id, x, y).
	extractObjects(data, (size_t)len, out.objects);

	// Verbs: null-terminated "?verb?" strings. Sub-rooms store them at
	// header[6]/header[7]; episode headers point u[6]/u[7] at other data, so
	// the verb table also lives at a fixed 0x111 offset in the file.
	const size_t kVerbArea = 0x111;
	for (size_t idx : {size_t(6), size_t(7)}) {
		if (n <= idx || out.header[idx] >= (size_t)len) {
			continue;
		}
		const std::vector<Common::String> vt =
			stringTable(data, out.header[idx], (size_t)len, isPrintable, 24);
		for (size_t vi = 0; vi < vt.size(); vi++) {
			if (!stringListContains(out.verbs, vt[vi])) {
				out.verbs.push_back(vt[vi]);
			}
		}
	}
	// Fixed 0x111 verb area (present in every room/episode file).
	if (kVerbArea < (size_t)len) {
		const std::vector<Common::String> vt =
			stringTable(data, kVerbArea, (size_t)len, isPrintable, 24);
		for (size_t vi = 0; vi < vt.size(); vi++) {
			if (!stringListContains(out.verbs, vt[vi])) {
				out.verbs.push_back(vt[vi]);
			}
		}
	}

	// Dialogue: "#TAG-N#text" records anywhere in the file.
	extractDialogue(data, (size_t)len, out.dialogue);
	classifyDialogue(out.dialogue);

	// Compute the dominant dialogue-tag prefix (the character that owns most of
	// the room's lines). Tag format is "PREFIX-N" (e.g. "NM2-12" -> prefix
	// "NM2", but we want the alphabetic character prefix "NM"). We count the
	// alphabetic run at the start of each tag.
	// Count dialogue-tag prefixes (the alphabetic run at the start of each tag,
	// e.g. "NM2-12" -> "NM"). A small vector of (prefix, count) pairs is enough
	// for the handful of distinct characters in a room.
	std::vector<std::pair<Common::String, int> > prefixCount;
	for (const StjrDialogue &d : out.dialogue) {
		const Common::String &t = d.tag;
		size_t p = 0;
		while (p < t.size() && t[p] >= 'A' && t[p] <= 'Z') {
			p++;
		}
		if (p == 0 || p >= t.size()) {
			continue;  // no alphabetic prefix
		}
		Common::String pref = t.substr(0, p);
		bool found = false;
		for (size_t i = 0; i < prefixCount.size(); i++) {
			if (prefixCount[i].first == pref) {
				prefixCount[i].second++;
				found = true;
				break;
			}
		}
		if (!found) {
			prefixCount.push_back(std::make_pair(pref, 1));
		}
	}
	int best = 0;
	for (size_t i = 0; i < prefixCount.size(); i++) {
		if (prefixCount[i].second > best) {
			best = prefixCount[i].second;
			out.dominantPrefix = prefixCount[i].first;
		}
	}
	// Only treat it as dominant if it holds a clear majority (>= 50% of lines)
	// AND there are enough lines to matter. Otherwise leave it empty (the Talk
	// verb then uses the whole pool).
	const int total = (int)out.dialogue.size();
	if (total < 4 || best * 2 < total) {
		out.dominantPrefix.clear();
	}
}

// Does this dialogue line belong to the room's dominant character? The line's
// tag must start with the dominant prefix. If no dominant prefix is set, every
// line is accepted (the caller uses the whole pool).
bool StjrRoom::isDominantLine(const StjrDialogue &d) const {
	if (dominantPrefix.empty()) {
		return true;
	}
	if (d.tag.size() < dominantPrefix.size()) {
		return false;
	}
	return d.tag.substr(0, dominantPrefix.size()) == dominantPrefix;
}

// Number of speech (Talk) lines in this room.
int StjrRoom::speechCount() const {
	int n = 0;
	for (const StjrDialogue &d : dialogue) {
		if (d.isSpeech) {
			n++;
		}
	}
	return n;
}

} // End of namespace StarTrek
