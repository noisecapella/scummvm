// ScummVM - Graphic Adventure Engine
// Copyright (C) 2026 ScummVM contributors
// SPDX-License-Identifier: GPL-2.0-or-later
//
// stjr86emu.h — top-level STJR 8086 emulator (P8: rebuild against the live tree).
//
// Milestone 1 (build port): this is a thin placeholder. The live golden-verified
// CPU core (stjr86), kernel (stjr86kern), and hardware models (stjr86vga/kbd/pit)
// are now linked in. The actual ScummVM driver loop — boot state, frame loop,
// PIT timing + IRQ0, framebuffer blit, input, file-system plumbing — is built up
// in subsequent milestones; see STJR_PROGRESS.md §P8.

#ifndef STARTREK_STJR86EMU_H
#define STARTREK_STJR86EMU_H

#include "common/types.h"
#include "common/error.h"

#include <string>

namespace Startrek {

class Stjr86EmuStub {
public:
	// Returns kUnsupportedFeature until Milestone 2 lands the live boot path.
	static Common::Error bootAndRun(const std::string &dataDir,
	                                const std::string &isoPath);
};

} // namespace Startrek

#endif
