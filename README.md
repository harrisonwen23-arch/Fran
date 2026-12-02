# FLL Macro Recorder

Geode 6.1 / Geometry Dash 2.2091 project.

## Custom `.fll` macro format

The mod now saves and loads `macro.fll` in its Geode save directory. The file is plain text:

```text
FLL_MACRO 1
TICK_RATE 240
# EVENT tick button push player2 frameFix
EVENT 120 1 1 0 0
EVENT 121 1 0 0 0
```

Each event stores:
- Original physics tick.
- Button identifier.
- Press/release state.
- Player 1/player 2 flag.
- `frameFix`, a signed tick adjustment applied to that event.

## In-game controls

- **Mode** cycles Idle / Record / Playback.
- **Save / Load** writes and reads `macro.fll`.
- **Fix - / Fix +** adjusts the most recent player-1 press by one 240Hz tick and saves the file.
- **Analyze** tests the most recent player-1 press using offsets from -30 to +30 ticks.
- **Cancel** cancels the current recovery search.
- The pause menu's **FLL UI** button toggles the overlay.

## Automatic recovery behavior

When playback kills the player, the mod attempts to correct the most recent player-1 click. It retries the macro from the beginning with offsets -1,+1,-2,+2,...,-30,+30. A candidate is accepted if the player survives at least 240 simulation ticks after that adjusted click. The accepted frame fix is saved into `macro.fll`.

This is death-based recovery, not a general-purpose detector for every possible divergence. If the player drifts onto a different path without dying, this implementation cannot reliably recognize that by itself. Detecting non-death divergence would require comparing a recorded gameplay-state fingerprint (player position, velocity, mode, gravity, and relevant object/collision state) against a reference run, which is not yet implemented.

## Build and validation

The GitHub Actions workflow builds Windows, macOS, and Android64 packages using `geode-sdk/build-geode-mod`.

The code has been generated but not compiled or tested against an installed Geode SDK. Verify the hook signatures against the exact SDK for GD 2.2091 before release. In particular, the `processCommands` and `PlayLayer` hook signatures can vary with SDK bindings.


## Practice-mode checkpoint rollback

When recording in Practice Mode, placing a checkpoint stores the current event count and macro tick. If the player dies and Geometry Dash resets the level to the checkpoint, the recorder truncates all events after that saved event count, saves the shortened `.fll` file, and resumes recording at the checkpoint tick. A newer checkpoint replaces the previous rollback point. Normal Mode recording is unaffected.

This implementation hooks `PlayLayer::markCheckpoint()` and `PlayLayer::resetLevel()`. It has not yet been compiled or tested in-game; verify the hook signatures against the exact Geode SDK/build target before release.
