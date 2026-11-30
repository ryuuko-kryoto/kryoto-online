# achievement_tracker

KryotoOnline plugin that adds gbe_fork-style achievement tracking to games
running through KryotoOnline. Intercepts `ISteamUserStats` calls
(`SetAchievement`, `GetAchievement`, `StoreStats`, `IndicateAchievementProgress`,
...) and persists earned/unlocked state to disk so it survives game restarts.

KryotoOnline hooks the live Steam client (it is not a standalone emulator like
gbe_fork), so this plugin supplements what Steam already reports: it records
every `SetAchievement` the game makes and saves it, then answers `GetAchievement`
from the saved state on later launches.

## Build

```bat
msbuild plugins\achievement_tracker\achievement_tracker.vcxproj -p:Configuration=Release -p:Platform=x64
```

Output: `plugins\achievement_tracker\relbuild\x64\achievement_tracker.dll`

## Install

1. Build the plugin (x64 or x86 to match your game).
2. Copy `achievement_tracker.dll` into the game's `plugins` folder
   (the folder named by `PluginsFolder=` in `kryoto-online.ini`).
3. Add an `[Achievements]` section to `kryoto-online.ini` beside the game's
   executable:

   ```ini
   [Achievements]
   Enabled=true
   DefinitionsFile=steam_settings\achievements.json
   UserStateFile=steam_settings\user_achievements.json
   ```

   `Enabled` defaults to `true`. Both paths default to `steam_settings/` beside
   the executable and can be omitted.

## Achievement definitions (`steam_settings/achievements.json`)

Optional. When present, only listed achievements are tracked and hidden ones
are reported as unearned until unlocked. When absent, every name passed to
`SetAchievement` is tracked automatically.

```json
{
  "achievements": [
    { "name": "ACH_FIRST_WIN", "display_name": "First Win", "description": "Win your first match", "hidden": 0 },
    { "name": "ACH_MASTER",    "display_name": "Master",    "description": "Complete all levels",     "hidden": 1 }
  ]
}
```

Fields:
- `name` — required, the internal achievement name the game passes to `SetAchievement`
- `display_name` — optional, human-readable title
- `description` — optional, human-readable description
- `hidden` — optional, `1` to hide until earned, `0` or absent to show

## User state (`steam_settings/user_achievements.json`)

Written automatically by the plugin. Do not hand-edit while a game is running.

```json
{
  "ACH_FIRST_WIN": { "earned": true,  "unlock_time": 1733000000, "cur_progress": 0, "max_progress": 0 },
  "ACH_MASTER":    { "earned": false, "unlock_time": 0,          "cur_progress": 0, "max_progress": 0 }
}
```

## How it works

- `SetAchievement(name)` — marks the achievement earned, records the current
  Unix timestamp as the unlock time, and appends the entry to
  `user_achievements.json`. Returns `true`.
- `GetAchievement(name, &out)` — returns the saved earned state.
- `GetAchievementAndUnlockTime(name, &out, &time)` — returns saved state and
  unlock timestamp.
- `ClearAchievement(name)` — clears the saved state.
- `StoreStats()` — calls through to the real Steam client so it can queue its
  own `UserStatsStored_t` / `UserAchievementStored_t` callbacks.
- `IndicateAchievementProgress(name, cur, max)` — saves progress to the state
  file and calls through.

Hidden achievements (per `achievements.json`) report as not earned until the
game itself unlocks them via `SetAchievement`.

## Notes

- This plugin works alongside the real Steam client. It does not replace
  `steam_api64.dll` and does not emulate Steam entirely. For a fully offline
  emulator with achievements built in, use gbe_fork instead.
- The plugin hooks vtable slots 5–9 and 12 of `ISteamUserStats_INTERFACE_VERSION013`,
  which covers every title using that interface version. Games using an older
  or newer `ISteamUserStats` version are not hooked (the slot layout differs).
- Achievements are keyed by internal name. If two games share a `plugins`
  folder, their states are kept in the same `user_achievements.json` keyed by
  name, so name collisions are possible but harmless.
