/* ScummVM - Graphic Adventure Engine
 *
 * ScummVM is the legal property of its developers, whose names are
 * too numerous to list here. Please refer to the COPYRIGHT
 * file distributed with this source distribution.
 *
 * This program is free software; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation; either version 2 of the License, or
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

#ifndef STARTTREK_STARTREK_H
#define STARTTREK_STARTREK_H

// Minimal engine wrapper for the Star Trek: Judgment Rites *emulator*.
//
// This file used to declare the full native bytecode-interpreter engine
// (Star Trek 25th Anniversary + the legacy STJR interpreter) and pulled in
// every subsystem header.  The emulator path (the built-in real-mode 8086
// core in stjr86*.{h,cpp}, driven by stjr86emu.cpp) is entirely self-contained
// and does not need any of that.  This header now provides only what ScummVM's
// engine registration / detection (metaengine.cpp, detection.cpp) and the
// emulator entry point (stjr86engine.cpp) require:
//   * the debug-channel enum used by detection.cpp, and
//   * a StarTrekEngine that runs TREKJR.EXE through the emulator.

#include "common/language.h"
#include "common/platform.h"
#include "common/system.h"
#include "common/error.h"
#include "engines/engine.h"

#include "startrek/detection.h"

namespace StarTrek {

// Debug channels referenced by detection.cpp's debugFlagList.  Keep the values
// stable: they are surfaced to the user via the detection plugin's debug list.
enum kDebugLevels {
	kDebugSound = 1,
	kDebugGraphics,
	kDebugSavegame,
	kDebugSpace,
	kDebugGeneral,
};

class StarTrekEngine : public ::Engine {
public:
	StarTrekEngine(OSystem *syst, const StarTrekGameDescription *gameDesc);
	~StarTrekEngine() override;

	// Engine API.
	Common::Error run() override;

	// Run TREKJR.EXE via the built-in real-mode 8086 emulator.  Defined in
	// stjr86engine.cpp; that TU is the thin glue into stjr86emu.cpp.
	Common::Error runSTJR86Emulator();

	// Convenience accessors over the detected game description.
	uint32 getFeatures() const { return _gameDescription->features; }
	Common::Platform getPlatform() const { return _gameDescription->desc.platform; }
	uint8 getGameType() const { return _gameDescription->gameType; }
	Common::Language getLanguage() const { return _gameDescription->desc.language; }

	bool hasFeature(EngineFeature f) const override { return false; }

private:
	const StarTrekGameDescription *_gameDescription;
};

} // End of namespace StarTrek

#endif // STARTTREK_STARTREK_H
