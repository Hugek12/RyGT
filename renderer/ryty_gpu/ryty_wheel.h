// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once
#include "common/types.h"

namespace RytyWheel {

void Start(u8* exe_base); ///< FEAT-GT7-450: once, when the game's patches are applied
void CarData(const u8* packet, double seconds); ///< FEAT-GT7-1101: the game's Simulator Interface packet (ryty_rig_core.h), after each of its steps

} // namespace RytyWheel
