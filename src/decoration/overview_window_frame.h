// Copyright 2026 Reion Wong <reionwong@gmail.com>
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#ifndef ORBITAL_DECORATION_OVERVIEW_WINDOW_FRAME_H_
#define ORBITAL_DECORATION_OVERVIEW_WINDOW_FRAME_H_

#include "scene/overview_node.h"

namespace orbital::decoration {

class Theme;

scene::OverviewWindowFrame overviewWindowFrame(const Theme *theme);

} // namespace orbital::decoration

#endif // ORBITAL_DECORATION_OVERVIEW_WINDOW_FRAME_H_
