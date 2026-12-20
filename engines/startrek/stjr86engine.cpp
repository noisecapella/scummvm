// ScummVM - Graphic Adventure Engine
// Copyright (C) 2026 ScummVM contributors
// SPDX-License-Identifier: GPL-2.0-or-later
//
// stjr86engine.cpp — Glue between the STJR engine and the 8086 emulator:
// locates the game data dir (C:) and CD image (D:) and hands off to the
// driver in stjr86emu.cpp.

#define FORBIDDEN_SYMBOL_EXCEPTION_FILE  // stjr86kern.h pulls in stdio for DOS file I/O

#include "engines/startrek/startrek.h"
#include "engines/startrek/stjr86emu.h"
#include "common/config-manager.h"
#include "common/path.h"
#include "common/debug-channels.h"
#include "common/fs.h"

#include <string>

namespace StarTrek {

Common::Error StarTrekEngine::runSTJR86Emulator() {
	debug(kDebugGeneral, "STJR86: starting the real-mode 8086 emulator");

	const Common::Path dataDirPath = ConfMan.getPath("path");
	std::string dataDir = dataDirPath.toString().c_str();

	// The CD image (D:) sits next to the TREK2 install: either in the game root
	// (the folder holding TREK2/) or, when the user pointed at the TREK2 dir
	// itself, in its parent. Probe both, in the kernel's priority order.
	std::string isoPath;
	static const char *const kIsoNames[] = { "STJR1.dat", "stjr1.dat", "STJR2.dat" };
	Common::Path parent = Common::FSNode(dataDirPath).getParent().getPath();
	const Common::Path *dirs[] = { &dataDirPath, &parent };
	for (const Common::Path *dir : dirs) {
		for (const char *name : kIsoNames) {
			Common::Path cand = *dir / name;
			if (Common::FSNode(cand).exists()) {
				isoPath = cand.toString(Common::Path::kNativeSeparator).c_str();
				break;
			}
		}
		if (!isoPath.empty()) break;
	}

	return Startrek::Stjr86Emu::bootAndRun(dataDir, isoPath);
}

} // namespace StarTrek
