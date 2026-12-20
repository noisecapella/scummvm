// ScummVM - Graphic Adventure Engine
// Copyright (C) 2026 ScummVM contributors
// SPDX-License-Identifier: GPL-2.0-or-later
//
// stjr86emu.h — top-level STJR 8086 emulator driver: boots TREKJR.EXE on the
// CPU core (stjr86), kernel (stjr86kern), and hardware models (stjr86vga/kbd/pit)
// and runs the frame loop (PIT timing + IRQ0, framebuffer blit, input, audio).

#ifndef STARTREK_STJR86EMU_H
#define STARTREK_STJR86EMU_H

#include "common/types.h"
#include "common/error.h"

#include <string>

namespace Startrek {

class Stjr86Emu {
public:
	static Common::Error bootAndRun(const std::string &dataDir,
	                                const std::string &isoPath);
};

} // namespace Startrek

#endif
