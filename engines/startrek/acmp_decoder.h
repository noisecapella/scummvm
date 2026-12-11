/* ScummVM - Graphic Adventure Engine
 *
 * A C++ port of Interplay's ACMP speech codec decoder (1993), as used by
 * Star Trek: Judgment Rites. Ported from the reference implementation in
 * re/acmp_ref/acmp_reference.py (verified byte-exact against MAKEVCC.EXE,
 * the original encoder). See re/acmp_ref/ACMP_FORMAT.md for the full spec.
 *
 * The header intentionally uses only ScummVM types (Common::String /
 * Common::Array) so it can be included in any order relative to the
 * ScummVM core headers. The implementation pulls in its own std headers.
 */

#ifndef STARTREK_ACMP_DECODER_H
#define STARTREK_ACMP_DECODER_H

#include "common/array.h"
#include "common/str.h"

#include <cstdint>

namespace ACMP {

/**
 * A single clip entry from a VCC container's footer.
 *
 * The clip name is a fixed 8-byte ASCII id (e.g. "BOLDLY"), NUL-padded. It is
 * stored as a Common::String with the trailing NULs stripped.
 */
struct Clip {
	Common::String name;
	int32_t offset;  // FILE-ABSOLUTE position of the clip's 30-byte mini-header
	int32_t size;    // Bytes from `offset`, mini-header INCLUSIVE
};

/** The kind of data a clip entry holds. */
enum class ClipKind {
	kACMP,    // Interplay ACMP compressed
	kVOC,     // Plain Creative Voice file (DATA.VCC holds four of these)
	kUnknown
};

struct ClipHeader {
	ClipKind kind;
	uint32_t rate;     // 22050 or 11025 (valid for kACMP only)
	uint32_t samples;  // decoded sample count the game plays (valid for kACMP only)
};

/**
 * Parse the footer of a VCC container and return its clip list.
 * Returns false if `data` is not a valid VCC container.
 */
bool ParseContainer(const uint8_t *data, size_t size, Common::Array<Clip> &clipsOut);

/**
 * Read a clip's 30-byte mini-header.
 */
ClipHeader ReadClipHeader(const uint8_t *data, size_t size, const Clip &clip);

/**
 * Decode one ACMP clip's payload (the bytes after its 30-byte mini-header)
 * into 8-bit unsigned mono PCM samples.
 *
 * @param payload  pointer to the bitstream (from mini-header end to clip end).
 * @param size     number of payload bytes.
 * @param count    block sample count (256 normally); passed for the quiet-block math.
 * @param maxSamples  if >0, stop after producing this many samples (the game plays
 *                    exactly the header's sample count; a decode that runs past it is
 *                    trimmed, as the game does).
 * @param upsample "fir" (default, the encoder's half-band kernel) or "hold"
 *                    (plain sample doubling) for quiet-block reconstruction.
 * @return 8-bit unsigned samples, empty on failure.
 */
Common::Array<uint8_t> DecodeClip(const uint8_t *payload, size_t size,
                                  int count = 256, uint32_t maxSamples = 0,
                                  const char *upsample = "fir");

} // namespace ACMP

#endif
