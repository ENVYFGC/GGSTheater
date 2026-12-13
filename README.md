# GGSTheater

Replay browser and recorder for Guilty Gear -Strive- (PC, Steam).

Source: https://github.com/ENVYFGC/GGSTheater  
Copyright (C) 2026 ENVY. Licensed under GPL-3.0 (see LICENSE).

- Search online replays by player name, characters, match type (All / Duel Tower / Ranked), rank and floor.
- Player page in the style of Rating Update / puddle.farm: avatar, comment, rank and DR/RP per character, rating chart,
  match history grouped into sets, matchups.
- Add replays to a list, then play them all or record them with OBS. Recording starts at Duel 1, stops at the last frame,
  and the video is named after the players.
- Game window: normal, minimized, or moved off-screen ("headless") while replays run.
- Launch settings: resolution, display mode and graphics for the games the app starts.
- Fast start: skips the title screen.
- Local replays (your saved REPxxx) work too.

It only plays replays. It never touches matchmaking, lobbies, ranked or any online match.

## Requirements

- Windows, Steam, Guilty Gear -Strive-
- OBS Studio, only for recording

## Use

Run `GGSTheater.exe`. Keep `GGSTheater.dll` next to it.

Command line:

```
GGSTheater.exe 93                        play and record local REP093
GGSTheater.exe <online replay id>        play and record an online replay
GGSTheater.exe 93 --no-record            play only
GGSTheater.exe 93 --window headless      normal | minimized | headless
GGSTheater.exe --steam-login             refresh the online session
```

## What it does to your PC and the game

- Online search uses your Steam login. At start-up the app checks its saved session; if it is missing or refused, it gets
  a Steam web ticket for GGST and logs in to the GGST server, the same login the game does (if the game is open, it logs in
  through the game instead). The session token is saved in plain text in `session.json` next to the exe. Don't share it.
- Files written next to the exe: `session.json`, `launch_settings.ini`, `app_log.txt` and `app_log.old.txt` (your own
  player ID, and names and IDs of what you played), `session_log.txt`, and `work\` with the last 10 jobs.
- The game is started by the app with `GGSTheater.dll` injected. Only games the app starts are affected.
  Inside that game the DLL:
  - skips the logos, the save notice wait and the title screen (sends Enter to the game window while the title is up),
  - skips the R-Code sync at launch (changes after a match still upload as usual),
  - shortens the VS screen, starts the replay and pauses the game for a moment at Duel 1 while OBS starts,
  - turns the replay HUD (Gauge Display) on and the Input Display off before each replay; turn the Input Display back on
    with the game's replay controls,
  - moves or minimizes the game window for the window modes,
  - sets Unreal console variables for the Launch settings (resolution, quality levels, VSync, motion blur, AO); with
    Launch settings on, the game is also started with that resolution.
  The app does not write your save or the game's config files. The HUD and Input Display change is made to the game's
  replay settings in memory; the game may save it along with your other settings.
- OBS: the app uses its own profile and scene collection, both named "GGST Replays", and creates them if missing
  (new profile: 1920x1080 at 60 fps, `Videos\GGST Replays`; desktop and mic audio muted in the new collection). It switches
  to them while recording and back afterwards. If OBS is streaming or recording, it is left alone. If the OBS WebSocket
  server is off and OBS is closed, the app turns it on by rewriting OBS's `obs-websocket\config.json` (server on,
  authentication on, alerts off, password created if there is none). OBS is started with `--minimize-to-tray
  --disable-shutdown-check --disable-updater`.
- Closing the app force-closes a game window it moved off-screen. The "Close game" button force-closes the game.

## Notes

- The DLL finds what it needs in the game by byte patterns. A game update can break it until those are updated.
- Not affiliated with Arc System Works.

## Build

`build.bat` with Visual Studio 2019 Build Tools. Output goes to `bin\`.

## Credits

- [Rating Update](https://github.com/halvnykterist/rating-update) by halvnykterist and its successor
  [puddle-farm](https://github.com/nemasu/puddle-farm) by nemasu: the player page layout; puddle-farm also for the
  Steam web-API login, profile and avatar requests, and match history sets
- [totsugeki](https://github.com/optix2000/totsugeki): the idea of cutting the title screen server calls
- [Dear ImGui](https://github.com/ocornut/imgui) (MIT), zlib
