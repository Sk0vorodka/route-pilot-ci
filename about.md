# Route Pilot

Route Pilot looks for a normal-mode input route on the level page, checks that route from the start, and can then drive the level's own Play button.

Search uses a hidden copy of the level. It does not write attempts, completions, coins, or leaderboard progress. Playback follows the verified presses. **Save records during autoplay** is off by default; turn it on only if a finished playback should count like a normal attempt.

## How to use it

1. Download the level with the normal Geometry Dash button.
2. Open the level page and press the round auto button to the right of Play.
3. Wait for the search and the check from the start. You can cancel it.
4. If the route is verified, press Play. Pause, restart, and quit still work.
5. If the time limit runs out, press Retry or raise the limit in the mod settings.

Self Test runs a built-in matrix of modes, portals, orbs, pads, and hitboxes. The optional **Debug overlay** setting draws the studied trajectory, expected position and hazard hitboxes during playback. Long levels are solved in chunks: after a budget stop the search continues from the best verified section instead of starting over.

## Limits

A solution is not guaranteed. Strange triggers, huge levels, randomness, and other mods that change physics or input can make a route fail the final check. If the check fails, Play stays disabled.

The in-game text is English because Geometry Dash's bitmap font has no Cyrillic letters.
