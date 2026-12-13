# v0.10.26

* The repair window (512 ticks) and the repair backtrack limit (4) are now mod settings, so the local search around a death can be widened or made to roll back further without a rebuild.

# v0.10.25

* The death detail (nearest objects with IDs, positions and types) is now logged for every death that gets further than all before, not just the first three, so frontier deaths of a long search can be read from the log. The stall warning's last death tick matches those lines.

# v0.10.24

* Deaths reported without a kill object now log the nearest objects with their IDs, positions and types, so a frontier death at a wall, a spike or in open space can be told apart from the log alone.

# v0.10.23

* Search and Self Test now work while Globed is loaded: Globed's hooks are suspended for the lifetime of the hidden simulation and restored afterwards, using only Geode's public hook API, so it works with the standard Globed too. If the game dies in between, they stay off until the next launch, which the log reports.
* Native autoplay is allowed with Globed loaded as well: it plays the real level, so other players see you, and the game may save progress like in ordinary play.

# v0.10.22

* Removed automatic hidden PlayLayer prewarming on level-page entry. Simulation starts only after an explicit Route Pilot action; an ordinary page exit no longer restores audio without a simulation.
* Blocked search, Self Test and autoplay while Globed is loaded, using Geode's public loaded-mod check. For offline use, disable Globed in Geode and restart the game; disconnecting from a server is not enough. Ordinary manual play remains available with both mods.
* The level page's ordinary Play button no longer arms a prepared route and cancels pending autoplay requests. An explicit Route Pilot request follows native deferred loading, with claim access scoped to the actual PlayLayer creation step; failed or cancelled requests cannot arm a later manual Play.
* Explicitly reset hidden simulation copies to level ID 0.
* Added standalone compatibility and native launch authorization regressions. The private scheduler and other mods' hooks are unchanged.

# v0.10.21

* Fixed an out-of-bounds crash after checkpoint rollback: contact and touch anchors are restored with the checkpoint and clamped to the surviving prefix before repair generation.
* Contact pulse spans are also bounded by the actual route-frame vector, and the rollback regression now includes a later orb contact.

# v0.10.20

* Raised the per-search simulation budget from 5M to 50M ticks, so a productive repair queue is not discarded into the non-resumable fresh-chunk path at the old budget boundary.

# v0.10.19

* Added a 60-second no-improvement heartbeat after searches and chunk restarts, reporting phase, repair queue usage, backtracks, deepest death and memory instead of leaving long stalls opaque.

# v0.10.18

* Try long ball gravity flips before the larger orb-pair family, preventing the 192-candidate escalation queue from discarding every long solid-wall repair.
* Added a two-stage regression requiring an early orb activation and a preserved long flip 512 ticks before the later wall.

# v0.10.17

* Completed the Nightmare native wall fixture with the missing solid ID 5 at native Y=345, preserving the full-height obstacle instead of creating a false gap.

# v0.10.16

* Added a native Nightmare 43% ball fixture with the real solid ID 5 wall, ceiling approach, orb and gravity portal; Self Test now covers 30 cases.

# v0.10.15

* Restore menu audio after the deferred hidden PlayLayer teardown, including global pause flags that a fade-in alone does not clear.
* Separate global deferred release from popup-owned session release, so a repeated empty onExit cannot close a newer session.
* Keep deferred audio restoration out of foreground gameplay on both Windows and Android.

# v0.10.14

* Defer hidden PlayLayer teardown during director shutdown and level-page exit, preventing a native use-after-free crash that left Steam showing Geometry Dash as running after a crash.

# v0.10.13

* Keep the displayed explored-best percentage monotonic across chunk restarts instead of resetting it to the fresh chunk's early progress.

# v0.10.12

* Added buffered orb activation with early holds from 24 to 192 ticks before contact, for orbs that cannot be activated reliably at the last moment.
* Added a regression test requiring an early held button through the orb contact.

# v0.10.11

* Added deterministic two-part repairs that release an orb and independently flip gravity before a later wall, covering routes that need both edits rather than random multi-span search.
* Preserved orb/pad contact anchors across snapshots and checkpoints instead of losing them whenever the contact preceded the snapshot tick.
* Added a regression test where neither orb avoidance nor the wall flip works alone.

# v0.10.10

* Added explicit release windows around orb contacts, so the ball can skip an orb that launches it into a wall instead of always activating it.
* Added an orb-avoidance regression test alongside the existing interaction-first cases.

# v0.10.9

* Added long gravity-flip windows for the ball from 64 to 512 ticks, tried after contact-anchored repairs during a local stall.
* Added a regression test for a required flip 256 ticks before the fatal solid-wall contact.

# v0.10.8

* The main Route Pilot solver now supports repair prefixes up to 32768 ticks, while legacy search scenarios retain the 8192-tick ceiling.
* Bounded queued routes by 2048 actions and frame/checkpoint storage separately, keeping the larger repair budget compact.
* Added a long-prefix solve regression test with snapshot capture beyond tick 8192.

# v0.10.7

* Cube, ship and robot repairs now add long jump windows from 64 to 320 ticks after 48 non-improving candidates on an established prefix.
* Added a cube regression test whose only successful input is 224 ticks before the death, outside the classic short-window queue.

# v0.10.6

* The main Route Pilot solver now replays the best repair prefix and captures a live snapshot one tick before the repair death instead of restarting random exploration from tick zero.
* Added an explicit `hillFromRepair` mode and a regression test for the handoff, while legacy search scenarios retain their previous fallback behavior.

# v0.10.5

* Repeated rollback to the same death now skips the already-used checkpoint and restores an older branch instead of spending all four rollbacks in a loop.
* Kept the v0.10.4 route-acceptance rules and four-rollback limit: a physically identical death may still be useful on a different input route.

# v0.10.4

* Repair now restores up to six earlier checkpoints when a locally deeper route becomes a dead end, with at most four rollbacks per frontier.
* Chunk seeds retain the globally deepest route even while the working repair prefix is rolled back.
* Added backtrack diagnostics and a regression test for the 250-to-100 rollback case.

# v0.10.3

* Added single-tick ball flips around recent landings and ceiling takeoffs, alongside the existing hold-through-contact repairs.
* Added a separate regression test for a landing that accepts only a one-tick tap.

# v0.10.2

* Ball contact repairs now escalate only after 48 non-improving candidates on the same best prefix, preserving the classic repair route through early sections.
* The landing regression test covers both delayed contact escalation and full-prefix confirmation from a snapshot.

# v0.10.1

* Ball repairs now target real landing and ceiling-contact transitions, including holds through contact and release alternatives.
* Chunk restarts retain the deepest repair prefix instead of losing their seed when local repair exits.
* Full-prefix confirmation after a snapshot fast path resets all route cursors, preventing early deaths from being accepted as deeper prefixes.
* Added the Nightmare ceiling-edge native fixture; Self Test now covers 29 cases.

# v0.10.0

* Hazard and wall clearance now guides flying modes (ship, UFO, wave, swing) through corridors.
* Repair can flip gravity just before a pad that must be avoided, anchored on the exact native contact tick.
* Desynced routes are repaired locally from a seed instead of a blind restart; native playback stops if it diverges from the studied trajectory.
* Long levels are solved in chunks from the best verified prefix; platformer levels use distance-based progress and a hold-right warm start.
* Optional debug overlay with trajectory, expected position and hazard hitboxes.
* Self Test covers 28 native cases including pad-avoidance; hill-climb failures fall back to a clean beam restart.

# v0.9.3

* Study steps now use the same logical tick as playback: one full 240 Hz step, or one pair of Click-Between-Steps halves.
* A study update that runs a second logical tick fails instead of recording one action for two physics steps.
* Added the index metadata: about page, changelog, logo, and source link.

# v0.9.2

* Death-repair search, beam search, and a checked playback of the verified route.
* Hidden simulation does not save progress. Saving records during autoplay is optional and off by default.
