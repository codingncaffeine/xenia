# Per-game settings

Xenia settings that a game needs to run right in Xenia for Emutastic. Emutastic
downloads this folder as part of the Xbox 360 game data (Preferences, Cores /
Extras) into `System/xenia-data/settings/`, and the core applies a game's file
when the game starts. The values last until the game ends; the next game starts
from the core's own settings again.

One file per game, named by its title ID in capital hex:
`<TITLEID>.config.toml`, for example `4D5307E6.config.toml`. The format is
Xenia's game config: the section and name of each setting as in
`xenia-canary.config.toml`.

```toml
# What goes wrong without it, and what the setting changes.
[GPU]
framerate_limit = 30
```

Only settings a game needs go here: no personal preferences (resolution,
controls, sound volume), which stay in Emutastic's core options. Each setting
gets a comment saying what goes wrong without it.
