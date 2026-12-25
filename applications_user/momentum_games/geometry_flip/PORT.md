# Local ESP32 build notes (Geometry Dash)

This directory was ported from the Momentum reference tree's
`applications_user/momentum_games/geometry_flip` app (`appid="geometry_dash"`)
as a built-in T-Embed (`lilygo_t_embed_cc1101`) application.

- `compat_math.c` includes `applications_user/momentum_games_compat/math.c`
  so `roundf`/`fabsf` and the C++ compatibility symbols are available to the
  app object library and to standalone FAP builds.
- Runtime levels are read from `/ext/apps_data/geometry_flip` (the app's
  `GD_APP_DATA_PATH` macro). The remote `Testing.gflvl` demo level is staged
  by the tracked SD-card mirror at
  `sd_card_build/apps_data/geometry_flip/Testing.gflvl`.
  If the file is absent on the SD card, the app still falls back to its
  built-in demo level.
- `Testing.gflvl` is also kept beside the app sources in this directory for
  reference; copying it to `/ext/apps_data/geometry_flip/` on the SD card
  activates the file-based level.
- `fam_config.py` adds `geometry_dash` to `APPS` only for
  `lilygo_t_embed_cc1101`.
