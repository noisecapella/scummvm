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

// Minimal StarTrekEngine for the STJR emulator path.
//
// The native bytecode engine (Star Trek 25th Anniversary / legacy STJR
// interpreter) has been removed; this build runs Star Trek: Judgment Rites by
// executing TREKJR.EXE on the built-in real-mode 8086 emulator.  run() simply
// hands off to runSTJR86Emulator() (defined in stjr86engine.cpp -> stjr86emu.cpp).

#include "common/error.h"
#include "common/debug.h"

#include "startrek/startrek.h"

namespace StarTrek {

StarTrekEngine::StarTrekEngine(OSystem *syst, const StarTrekGameDescription *gameDesc)
	: Engine(syst), _gameDescription(gameDesc) {
}

StarTrekEngine::~StarTrekEngine() {
}

Common::Error StarTrekEngine::run() {
	// The emulator runs TREKJR.EXE (Star Trek: Judgment Rites).  The removed
	// native engine was the only thing that could run Star Trek 25th Anniversary,
	// so ST25 titles are no longer supported in this build.
	if (getGameType() != GType_STJR) {
		debug("startrek: this build only supports Star Trek: Judgment Rites via the 8086 emulator");
		return Common::kUnsupportedGameidError;
	}

	return runSTJR86Emulator();
}

} // End of namespace StarTrek
