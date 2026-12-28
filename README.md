# NFS13Fix

NFS13Fix is a plugin for the PC version of Need for Speed: Most Wanted (2012) that fixes several long-standing issues with the port
and adds a few modern options. The game runs in a borderless window instead of exclusive fullscreen, the 60 FPS cap is removed
without the game speeding up, and any controller supported by SDL works out of the box.
It also adds DLSS and FSR, and a simple mod loader: files placed in a `mods` folder next to the game replace the game's own files,
with no repacking needed. SpeedLists can also be played alone in friends-only and invite-only online games,
and a car the game does not have (such as another player's add-on car) loads a stand-in instead of freezing.

## Features

* Borderless window (a lower resolution sits centred on the desktop)
* Unlocked frame rate
* SDL controller input
* DLSS and FSR
* Mod loader
* Solo SpeedLists in private games
* Stand-in car for vehicles the game does not have
* Fewer random Autolog disconnects

## Installation

Install [Ultimate ASI Loader](https://github.com/ThirteenAG/Ultimate-ASI-Loader/releases) (32-bit)

Then extract the release archive into the game directory. Settings are stored in `NFS13Fix.ini`, created on first launch.

## Controllers

To use the SDL controller support, turn off Steam Input for the game (Steam > the game's Properties > Controller >
Disable Steam Input). With Steam Input on, Steam takes over the controller and the game only sees Steam's own virtual pad.

## Steering response (experimental)

NFS13Fix can optionally install its player-car steering response hook. It does **not** use
Windows Raw Input or poll the controller faster: it processes the steering value after the game
has already acquired controller/keyboard input.

The response is deliberately progressive rather than an instantaneous write. A monotonic
power curve shapes partial stick input, followed by a time-based smoothing filter. Lower
linearity values increasingly soften small and medium stick movements without reducing
full-lock steering. The filter uses elapsed time, not a fixed number of frames, to keep its
feel consistent at different frame rates. Long frame stalls (including collision transitions)
preserve the current filter state rather than resetting QuickSteer.

Add these keys to `NFS13Fix.ini`:

```ini
[Fix]
QuickSteer=1
SteeringLinearity=25
SteeringSmoothing=160
```

- `QuickSteer=0` leaves the game untouched (default); `1` enables the optional player-car hook.
- `SteeringLinearity=50` leaves the response curve neutral. Lower values increasingly soften partial stick movement; `5` is the strongest softening. Values above 50 add centre response. Supported range: 1–99.
- `SteeringSmoothing` is the response time constant in milliseconds (10–300). The default 160 ms gives a noticeably smoother, slower build-up. Higher values are smoother/slower; lower values are more immediate.
- These settings are independent of `SDLInput`. SDL continues to poll controller state on its own thread; this hook changes only the vehicle-side steering response.
- The hook only installs when both MW2012 code signatures are unique and the original seven-byte instruction matches. If the signatures are absent or ambiguous, the feature fails closed and leaves the original game code untouched.

The feature remains experimental until its response and stability are confirmed in-game, especially across collisions and vehicle recovery.

## The mods folder

The release ships with a `mods` folder that adds upscaling options to Settings > Graphics. If another mod already replaces the settings
screen or the game's text, leave it out; upscaling can still be configured in `NFS13Fix.ini`.

![Upscaling options in Settings > Graphics](docs/upscaling.png)

### Adding the upscaling options to another mod

A mod that ships its own settings screen or text replaces the `mods` folder files above. It can carry the two rows itself:
NFS13Fix provides the settings, and the rows are plain data. Everything below is relative to the retail (vanilla) files.

NFS13Fix adds two graphics settings to the game's own settings map. The menu reads, changes and applies them like any
built-in setting:

| setting | values |
|---|---|
| 14, method | 0 off, 1 DLSS, 2 FSR |
| 15, quality | 0 native AA (DLAA with DLSS), 1 quality, 2 balanced, 3 performance, 4 ultra performance |

**Settings screen.** In `UI\SCREENS2\469958.BNDL`, Genesys object `0x72bc6` holds the `GfxSettings` category, whose list
of rows (field `0x9b416e3f`) ends with SUPER SAMPLING (label string `0x23f321`, setting 13). Insert two copies of that row
after it, so they keep its "needs Apply" flag, and change these fields:

| field | hash | UPSCALING | UPSCALING QUALITY |
|---|---|---|---|
| extra string | `0x142a8f98` | 0 | 0 |
| label | `0x43bdad22` | `0x7fe5550d` | `0x7fcd5243` |
| options | `0xde1544a3` | `0x1cdb9` (retail OFF), `0x7fa114d2`, `0x7f5e3209` | `0x7f68e8b1`, `0x7f7dd8c4`, `0x7f96981e`, `0x7f0e4493`, `0x7f17cf8c` |
| option count | `0x63d5e568` | 3 | 5 |
| setting index | `0x50522185` | 14 | 15 |

Options are listed in value order. Every other row stays as it is.

**Text.** Add the new strings to every `UI\LANGUAGE\00NN.BNDL` string table, keeping its ids sorted:

| id | text |
|---|---|
| `0x7fe5550d` | UPSCALING |
| `0x7fa114d2` | DLSS |
| `0x7f5e3209` | FSR |
| `0x7fcd5243` | UPSCALING QUALITY |
| `0x7f68e8b1` | NATIVE AA |
| `0x7f7dd8c4` | QUALITY |
| `0x7f96981e` | BALANCED |
| `0x7f0e4493` | PERFORMANCE |
| `0x7f17cf8c` | ULTRA PERFORMANCE |

The ids are arbitrary (outside the retail range); NFS13Fix only looks at the setting index. The bundles in this release's
`mods` folder are exactly the retail files with these changes, and can serve as a reference.

Settings 14 and 15 only exist while NFS13Fix is loaded. A settings screen with these rows crashes the game without it,
so a mod that adds them requires NFS13Fix.

## Compilation requirements

* Visual Studio 2022 with the C++ desktop workload, CMake 3.21 or newer and the Windows SDK.
* SDL3, included as a submodule. Clone with `--recurse-submodules`.
* libmem, the DLSS SDK and the FidelityFX SDK, downloaded into `external` by `fetch_deps.ps1`.

Run `fetch_deps.ps1`, then `build.ps1`. Use `build.ps1 -Deploy -GameDir <path>` to copy the result into the game directory.

## License

NFS13Fix is licensed under the AGPL-3.0, as it links [libmem](https://github.com/rdbo/libmem).

## RolloutManager diagnostics (development)

The research build includes an opt-in trace for the two routines that rebuild the
vehicle-availability mask used by the vehicle category list. It records the
VehicleList mapping count, selected category, selected count, and the mask bits for
the donor vehicle at index 35 and the test ADDON at index 110. The hooks read these
values before and after the original routines; they do not intentionally change
game data.

Enable the trace in the NFS13Fix.ini file:

    [Fix]
    Log=1
    RolloutTrace=1

Then launch the game and use EasyDrive > Change Car. Inspect NFS13Fix.log for
lines beginning with [rollout]. Disable it again with RolloutTrace=0 after
the diagnostic pass. This is development instrumentation, not a feature intended
for a release build.


### Passive CarSwap candidate-constructor trace

For a focused investigation of the native `sub_73B440` candidate builder, enable this bounded passive trace:

~~~ini
[Fix]
Log=1
AddonDiagnostics=0
CarSwapCandidateBuildTrace=1
~~~

**This trace does not install a detour or hook on `sub_73B440`.** The previous detour implementation caused a reproducible game crash and has been removed. The current trace observes the native candidate rows already present in the HSM table when the ADDON candidate is appended. It logs the first 32 native rows plus any row matching a configured ADDON's donor ID, then records the arguments and resulting ADDON row around the existing direct native-builder call. It is limited to the first two candidate-table rebuilds.

Use it only for a short diagnostic session, then set `CarSwapCandidateBuildTrace=0` again. Inspect `NFS13Fix.log` for `mode=passive` records. Do not enable `AddonDiagnostics=1` for this test.


## Donorless ADDON architecture

The accepted target is a generic package runtime, not a per-car patch. The current legacy JSON/runtime still requires a native donor; Phase 1 is to remove this dependency end-to-end before starting the Forza Auto-Port, Garage/tuning, Career/Survival or optional DX11 roadmap.

See [Generic ADDON Runtime Architecture](docs/GENERIC_ADDON_RUNTIME_ARCHITECTURE.md), [Generic Resource Lookup Audit](docs/GENERIC_RESOURCE_LOOKUP_AUDIT_2026-12-28.md), and the [master five-phase specification](https://github.com/treizederfer-web/dumps-and-other-files/blob/main/contexte/MASTER_SPEC_NFS13_ADDON_PLATFORM.md).
