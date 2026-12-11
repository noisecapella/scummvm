/* ScummVM - Graphic Adventure Engine
 *
 * VccSoundBank / VccAudioStream: play ACMP-compressed .VCC speech and sound
 * effect clips (the Star Trek: Judgment Rites voice/sfx format) through the
 * mixer. The decoder itself is in acmp_decoder.{h,cpp}.
 *
 * The VCC containers live at the root of the game's CD image. On init we scan
 * for every *.VCC file, parse each footer, and build a clip-name -> (file,
 * offset, size) index. On a play request by name we read that clip's bytes,
 * decode them to 8-bit unsigned PCM, and hand the mixer a 16-bit signed stream.
 */

#ifndef STARTREK_VCCSOUNDBANK_H
#define STARTREK_VCCSOUNDBANK_H

#include "startrek/acmp_decoder.h"

#include "audio/audiostream.h"
#include "common/array.h"
#include "common/str.h"

#include <map>

namespace StarTrek {

/**
 * An AudioStream over a single decoded VCC clip. The whole clip is decoded to a
 * 16-bit signed buffer on construction (clips are small, a few hundred KB at
 * most), then served from readBuffer.
 */
class VccAudioStream : public Audio::RewindableAudioStream {
public:
	/** Decode `pcm8` (8-bit unsigned mono) at `rate` Hz into a 16-bit buffer. */
	VccAudioStream(const uint8_t *pcm8, size_t numSamples, uint32_t rate);
	~VccAudioStream() override;

	int readBuffer(int16 *buffer, const int numSamples) override;
	bool isStereo() const override { return false; }
	int getRate() const override { return _rate; }
	bool endOfData() const override { return _pos >= _size; }
	bool endOfStream() const override { return endOfData(); }

	// Rewindable so it can be wrapped in a LoopingAudioStream (room ambience).
	bool rewind() override { _pos = 0; return true; }

private:
	Common::Array<int16> _samples;  // 16-bit signed PCM
	size_t _pos;
	size_t _size;
	uint32_t _rate;
};

/**
 * Indexes and decodes ACMP clips across every .VCC container in the data dir.
 */
class VccSoundBank {
public:
	VccSoundBank();
	~VccSoundBank();

	/**
	 * Scan the data sources for *.VCC files, parse their footers, and build the
	 * clip index. Returns the number of clips indexed (0 if no VCC files found).
	 */
	int init();

	bool hasClip(const Common::String &name) const;

	/**
	 * Decode the clip with the given (case-insensitive) name into a 16-bit
	 * signed audio stream. Returns nullptr if the clip is not found or is not
	 * an ACMP clip (e.g. one of DATA.VCC's plain .VOC entries).
	 */
	Audio::RewindableAudioStream *makeStream(const Common::String &name) const;

	int clipCount() const { return (int)_index.size(); }

private:
	struct Entry {
		Common::String vccName;  // file name to open via SearchMan
		int32_t offset;          // file-absolute mini-header offset
		int32_t size;            // clip size, mini-header inclusive
	};

	// Upper-cased clip name -> entry. First occurrence wins; duplicates (NOMAN's
	// two ~RPLAN) are resolved by appending #2, #3, ... so none are lost.
	std::map<Common::String, Entry> _index;
	std::map<Common::String, int> _nameCounts;
};

} // namespace StarTrek

#endif
