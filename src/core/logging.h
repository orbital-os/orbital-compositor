// Copyright 2026 Reion Wong <reionwong@gmail.com>
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#ifndef ORBITAL_CORE_LOGGING_H_
#define ORBITAL_CORE_LOGGING_H_

#include <string_view>

#include "base/logging.h"

namespace orbital::core {

using LogCategory = base::LogCategory;

// Applies `rules` (base::logging::setRules syntax) to every category.
void setLoggingRules(std::string_view rules);

} // namespace orbital::core

extern const orbital::core::LogCategory cfWayland;
extern const orbital::core::LogCategory cfSession;
extern const orbital::core::LogCategory cfDrm;
extern const orbital::core::LogCategory cfRender;
extern const orbital::core::LogCategory cfScene;
extern const orbital::core::LogCategory cfCompositor;
extern const orbital::core::LogCategory cfInput;
extern const orbital::core::LogCategory cfInputTransitions;
extern const orbital::core::LogCategory cfCursorTransitions;

#endif // ORBITAL_CORE_LOGGING_H_
