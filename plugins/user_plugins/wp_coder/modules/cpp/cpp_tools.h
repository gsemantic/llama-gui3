#pragma once

/*
 * cpp_tools.h — C++-специфичные инструменты.
 */

#include "../../core/module_api.h"
#include <vector>

namespace coder {
namespace cpp {

void register_cpp_tools();
std::vector<Skill> get_cpp_skills();

} // namespace cpp
} // namespace coder