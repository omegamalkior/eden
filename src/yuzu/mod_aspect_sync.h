// SPDX-License-Identifier: GPL-3.0-or-later
// Custom build addition, not part of official Eden: see mod_aspect_sync.cpp.

#pragma once

#include "common/common_types.h"

class GRenderWindow;
class QWidget;
namespace Core {
class System;
}

namespace ModAspectSync {

/// Starts the timer that keeps aspect / ultrawide mods in step (call once, after render_window has
/// been created).
void Install(QWidget* parent, GRenderWindow* render_window, Core::System& system);

/// Called in BootGame after the per-game config is loaded and before the game (and its mods) are
/// loaded: reads the aspect_sync descriptors for the title, logs the ones that match and writes
/// the ratio for this boot into the mod files they name.
void BeforeBoot(u64 title_id, QWidget* window);

} // namespace ModAspectSync
