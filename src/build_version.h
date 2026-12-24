// =============================================================================
// build_version.h -- which build of the port this is
// =============================================================================
//
// Three kinds of builds:
//   a release        "0.2.2-alpha.5"
//   an EXPERIMENTAL  "0.3.0-alpha-exp-12": made by GitHub for (nearly)
//                    every push to the `experimental` branch
//                    (.github/workflows/experimental.yml): the 12th build on
//                    the way to 0.3.0-alpha. 0.3.1-alpha starts at exp-1.
//   a developer's    VERSION.txt's version, built from a clone: people see
//                    the experimental build it's on the way to and "local
//                    build" ("0.3.0-alpha-exp-13 (local build)"). For online
//                    play it stays plain "0.3.0-alpha": it can't pass for the
//                    published exp-13, whose code may differ.
//
// The values come from cmake/build_version.cmake (at every build), and only
// build_version.cpp includes them: a new number recompiles one small file.
// Shown by the corner overlay (version_overlay.h), the log's first line, the
// crash window, and compared by online co-op.
// =============================================================================
#pragma once

#include <string>

namespace build_version {

const char* Version();       // "0.3.0-alpha-exp-12"
const char* Commit();        // "a1b2c3d" ("" = unknown, "+" at the end = uncommitted changes)
bool Experimental();         // an experimental build?
// For people (the corner overlay, the window's title): "0.3.0-alpha-exp-12",
// "0.3.0-alpha-exp-13 (local build)". No commit: a published build's number
// says it all, and the log's first line has it.
std::string Label();

// What two copies compare before playing online together. The version itself,
// except for experimental builds: there it is the last build that changed the
// GAME, so an update of one system's launcher doesn't part the players.
const char* OnlineVersion();

}  // namespace build_version
