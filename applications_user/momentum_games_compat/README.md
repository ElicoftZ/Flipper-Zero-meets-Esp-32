# momentum_games_compat

Ported from the Momentum reference tree's `applications_user/momentum_games_compat/math.c`.

`math.c` provides the `fabsf`, `roundf`, `bzero`, and C++ runtime/allocation
symbols needed by the ported games and tools on the local ESP32 build. It is
kept as a shared source unit; apps that need it include it through a tiny
`compat_math.c` wrapper in their own directory so either the firmware object
build or a standalone `buildFap.sh` build can link it without changing the
local FAM generator. `geometry_flip` (the built-in Geometry Dash app) uses the
same wrapper.
