// Copyright 2026 Reion Wong <reionwong@gmail.com>
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "core/logging.h"

namespace orbital::core {

void setLoggingRules(std::string_view rules)
{
    base::logging::setRules(rules);
}

} // namespace orbital::core

const orbital::core::LogCategory cfWayland("dot.wayland");
const orbital::core::LogCategory cfSession("dot.session");
const orbital::core::LogCategory cfDrm("dot.drm");
const orbital::core::LogCategory cfRender("dot.render");
const orbital::core::LogCategory cfScene("dot.scene");
const orbital::core::LogCategory cfCompositor("dot.compositor");
const orbital::core::LogCategory cfInput("dot.input");
const orbital::core::LogCategory cfInputTransitions("dot.input.transitions");
const orbital::core::LogCategory cfCursorTransitions("dot.cursor.transitions");
