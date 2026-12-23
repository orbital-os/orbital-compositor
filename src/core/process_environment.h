// Copyright 2026 Reion Wong <reionwong@gmail.com>
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#ifndef ORBITAL_CORE_PROCESS_ENVIRONMENT_H_
#define ORBITAL_CORE_PROCESS_ENVIRONMENT_H_

#include <string>
#include <vector>

namespace orbital {

std::vector<std::string> childEnvironment();

} // namespace orbital

#endif // ORBITAL_CORE_PROCESS_ENVIRONMENT_H_
