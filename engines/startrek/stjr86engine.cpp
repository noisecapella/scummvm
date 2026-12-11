// ScummVM - Graphic Adventure Engine
// Copyright (C) 2026 ScummVM contributors
// SPDX-License-Identifier: GPL-2.0-or-later
//
// stjr86engine.cpp — Glue between the STJR engine and the 8086 emulator.
//
// Milestone 1: thin shim that calls the live-tree stub in stjr86emu.cpp.
// Subsequent milestones replace the stub with the real driver: live boot,
// frame loop with PIT/IRQ0 + VGA retrace, framebuffer blit, keyboard/mouse,
// GOG data dir as C:, ISO as D:, save/load. See STJR_PROGRESS.md §P8.

#define FORBIDDEN_SYMBOL_EXCEPTION_FILE  // stjr86kern.h pulls in stdio for DOS file I/O

#include "engines/startrek/startrek.h"
#include "engines/startrek/stjr86emu.h"
#include "common/config-manager.h"
#include "common/path.h"
#include "common/debug-channels.h"

#include <string>

namespace StarTrek {

Common::Error StarTrekEngine::runSTJR86Emulator() {
	debug(kDebugGeneral, "STJR86: starting the real-mode 8086 emulator (P8 Milestone 1 stub)");

	const Common::Path dataDirPath = ConfMan.getPath("path");
	std::string dataDir = dataDirPath.toString().c_str();
	std::string isoPath;     // P8 Milestone 5: derive from the GOG install layout

	return Startrek::Stjr86EmuStub::bootAndRun(dataDir, isoPath);
}

} // namespace StarTrek
