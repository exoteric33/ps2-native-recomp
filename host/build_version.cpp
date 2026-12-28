// The log line that says which version of this project the program was built from. A game keeps its program until it is built again, while
// the app updates itself, so a log has to name the version of the program.
// scripts/port.sh writes the version and the day into build_stamp.h, beside the game's generated code (the program of a one-file pack is
// built from the same folder, so it says the same). Only this file includes it: a new version compiles this file again and no other.
#if __has_include("build_stamp.h")
#include "build_stamp.h"
#endif
#ifndef PS2_BUILD_VERSION
#define PS2_BUILD_VERSION "unknown (built without scripts/port.sh)"
#endif
#ifndef PS2_BUILD_DATE
#define PS2_BUILD_DATE "an unknown day"
#endif

const char *ps2_build_line();
const char *ps2_build_line() { return "[run] built from version " PS2_BUILD_VERSION " on " PS2_BUILD_DATE; }
