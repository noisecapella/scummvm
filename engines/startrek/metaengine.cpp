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

// Minimal metaengine for the STJR emulator build.
//
// The previous metaengine listed/parsed native savegame metadata
// (SavegameMetadata / saveOrLoadMetadata from the removed native engine).  The
// emulator manages its own savegames via the emulated DOS filesystem, so the
// ScummVM-side save listing is not needed; we keep only engine registration
// and instance creation.

#include "base/plugins.h"

#include "engines/advancedDetector.h"

#include "startrek/startrek.h"
#include "startrek/detection.h"

class StarTrekMetaEngine : public AdvancedMetaEngine<StarTrek::StarTrekGameDescription> {
public:
	const char *getName() const override {
		return "startrek";
	}

	Common::Error createInstance(OSystem *syst, Engine **engine,
	                             const StarTrek::StarTrekGameDescription *desc) const override {
		*engine = new StarTrek::StarTrekEngine(syst, desc);
		return Common::kNoError;
	}
};

#if PLUGIN_ENABLED_DYNAMIC(STARTREK)
	REGISTER_PLUGIN_DYNAMIC(STARTREK, PLUGIN_TYPE_ENGINE, StarTrekMetaEngine);
#else
	REGISTER_PLUGIN_STATIC(STARTREK, PLUGIN_TYPE_ENGINE, StarTrekMetaEngine);
#endif
