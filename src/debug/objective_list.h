// The debug console's `objectives`: the level scripts running now and the
// step each stands at (world/objective_steps.h says what they are). Two PCs
// of an online game can be compared line by line (sorted by name).
#pragma once

#include <string>

namespace objective_list {

// `objectives` = one line per script; `objectives <hash or its start>` = every
// step of the matching scripts, with its first words. Console thread.
std::string Report(const std::string& filter);

}  // namespace objective_list
