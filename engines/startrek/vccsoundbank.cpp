/* ScummVM - Graphic Adventure Engine
 *
 * See vccsoundbank.h. Scans the data sources for *.VCC containers, indexes
 * their ACMP clips by name, and decodes a named clip on demand into a 16-bit
 * signed audio stream for the mixer.
 */

#include "startrek/vccsoundbank.h"
#include "startrek/startrek.h"

#include "common/archive.h"
#include "common/debug.h"
#include "common/file.h"
#include "common/ustr.h"

namespace StarTrek {

// ---------------------------------------------------------------------------
// VccAudioStream
// ---------------------------------------------------------------------------

VccAudioStream::VccAudioStream(const uint8_t *pcm8, size_t numSamples, uint32_t rate)
	: _pos(0), _size(numSamples), _rate(rate) {
	// 8-bit unsigned -> 16-bit signed, full scale.
	_samples.resize(numSamples);
	for (size_t i = 0; i < numSamples; i++)
		_samples[i] = (int16)((int)pcm8[i] - 128) << 8;
}

VccAudioStream::~VccAudioStream() {
}

int VccAudioStream::readBuffer(int16 *buffer, const int numSamples) {
	int n = 0;
	while (n < numSamples && _pos < _size) {
		buffer[n++] = _samples[_pos++];
	}
	return n;
}

// ---------------------------------------------------------------------------
// VccSoundBank
// ---------------------------------------------------------------------------

VccSoundBank::VccSoundBank() {
}

VccSoundBank::~VccSoundBank() {
}

int VccSoundBank::init() {
	// Enumerate every *.VCC file reachable through the search manager.
	Common::ArchiveMemberList vccFiles;
	SearchMan.listMatchingMembers(vccFiles, "*.VCC");

	int total = 0;
	Common::ArchiveMemberList::const_iterator it;
	for (it = vccFiles.begin(); it != vccFiles.end(); ++it) {
		const Common::ArchiveMemberPtr &member = *it;
		if (member->isDirectory())
			continue;

		Common::String vccPath = member->getPathInArchive().toString();
		Common::SeekableReadStream *stream = member->createReadStream();
		if (!stream)
			continue;

		// Read the whole container. These are big (up to ~110 MB), so only do
		// this once at init and keep just the footer index, not the data.
		const uint32_t fileSize = stream->size();
		Common::Array<uint8_t> data(fileSize);
		stream->read(data.data(), fileSize);
		delete stream;

		Common::Array<ACMP::Clip> clips;
		if (!ACMP::ParseContainer(data.data(), data.size(), clips)) {
			warning("VccSoundBank: '%s' is not a valid VCC container", vccPath.c_str());
			continue;
		}

		debugC(4, kDebugSound, "VccSoundBank: indexed %zu clips from '%s'", clips.size(), vccPath.c_str());

		for (size_t i = 0; i < clips.size(); i++) {
			// Upper-case the clip name for the index key.
			Common::String upper = clips[i].name;
			upper.toUppercase();

			// Clip names are not unique within a container (NOMAN.VCC has two
			// ~RPLAN). First occurrence wins; repeats get a #N suffix so none
			// are silently dropped.
			Common::String key = upper;
			int count = ++_nameCounts[upper];
			if (count > 1)
				key = upper + Common::String::format("#%d", count);

			Entry e;
			e.vccName = vccPath;
			e.offset = clips[i].offset;
			e.size = clips[i].size;
			_index[key] = e;
			total++;
		}
	}

	return total;
}

bool VccSoundBank::hasClip(const Common::String &name) const {
	Common::String upper = name;
	upper.toUppercase();
	return _index.find(upper) != _index.end();
}

Audio::RewindableAudioStream *VccSoundBank::makeStream(const Common::String &name) const {
	Common::String upper = name;
	upper.toUppercase();
	std::map<Common::String, Entry>::const_iterator it = _index.find(upper);
	if (it == _index.end())
		return nullptr;

	const Entry &e = it->second;

	// Open the VCC and read just this clip's bytes.
	Common::SeekableReadStream *stream = SearchMan.createReadStreamForMember(Common::Path(e.vccName));
	if (!stream) {
		warning("VccSoundBank: cannot reopen '%s' for clip '%s'", e.vccName.c_str(), name.c_str());
		return nullptr;
	}

	if (e.offset < 0 || e.offset + e.size > (int)stream->size()) {
		delete stream;
		warning("VccSoundBank: clip '%s' out of range in '%s'", name.c_str(), e.vccName.c_str());
		return nullptr;
	}

	Common::Array<uint8_t> clipBytes(e.size);
	stream->seek(e.offset);
	stream->read(clipBytes.data(), e.size);
	delete stream;

	// Read the mini-header to get the rate and sample count. The clip bytes were
	// read starting at the mini-header, so it sits at offset 0 here.
	ACMP::Clip localClip;
	localClip.name = name;
	localClip.offset = 0;
	localClip.size = e.size;
	ACMP::ClipHeader hdr = ACMP::ReadClipHeader(clipBytes.data(), clipBytes.size(), localClip);
	if (hdr.kind != ACMP::ClipKind::kACMP)
		return nullptr;  // e.g. one of DATA.VCC's plain .VOC entries

	// The payload is everything after the 30-byte mini-header.
	const int payOffset = 30;
	const uint32_t paySize = (e.size > payOffset) ? (uint32_t)(e.size - payOffset) : 0;

	Common::Array<uint8_t> pcm8 = ACMP::DecodeClip(
			clipBytes.data() + payOffset, paySize, 256, hdr.samples, "fir");
	if (pcm8.empty())
		return nullptr;

	return new VccAudioStream(pcm8.data(), pcm8.size(), hdr.rate);
}

} // namespace StarTrek
