# FreeTheWheel for macOS

A modified version of FreeTheWheel adapted to work on Apple Silicon Macs, including M1-based systems.

Logitech steering wheel enabler based on [Feral Interactive's FreeTheWheel](http://support.feralinteractive.com/en/faqs/free_the_wheel/).

## macOS Catalina and later

This is a fork of [jackhumbert's FreeTheWheel](https://github.com/jackhumbert/FreeTheWheel), modified to work on newer versions of macOS and Apple Silicon.

The following steering wheels are supported:

- Logitech G27
- Logitech Driving Force GT (DFGT)

## Features for the Logitech Driving Force GT

- Full 900° steering rotation.
- All steering wheel buttons enabled and working.
- Steering wheel buttons and pedal commands are passed through to the game while FreeTheWheel is running.

## Important: FreeTheWheel must remain running

**Do not close FreeTheWheel after launching it.**

FreeTheWheel must remain running in the background throughout the gaming session. If the process is terminated, the game will no longer receive the steering wheel commands.

The executable waits for you to press ENTER before exiting.

## Bluetooth Magic Trackpad reconnection

Starting FreeTheWheel can make the configured Bluetooth pointing device temporarily unresponsive on some macOS systems. To recover it, FreeTheWheel automatically disconnects and reconnects **only the configured Apple Magic Trackpad** after detecting the native Logitech Driving Force GT.

**Requirement: `blueutil` must be installed for automatic Trackpad reconnection to work.** Install it with Homebrew:

```sh
brew install blueutil
```

FreeTheWheel looks for `blueutil` at `/opt/homebrew/bin/blueutil` or `/usr/local/bin/blueutil`. If it is not installed, or is not found at either location, the Trackpad reconnection is skipped; wheel setup and the FFB service can still continue.

**Important limitation:** this feature is configured specifically for one Apple Magic Trackpad Bluetooth address (set in `main.cpp`). It is not a general Bluetooth mouse/trackpad recovery feature and will not reconnect other pointing devices. The Magic Keyboard and other Bluetooth devices are not intentionally disconnected or modified. Anyone using a different Trackpad must replace the configured address in `main.cpp`.

## How to use it

1. Connect the Logitech steering wheel.
2. Run `./FreeTheWheel` (or double-click the executable).
3. Allow the configured Magic Trackpad reconnection to complete, if enabled and blueutil is installed.
4. Leave FreeTheWheel running.
5. Start your game.

You must repeat this procedure whenever you restart your Mac or reconnect the steering wheel.

## How to compile

Assuming you have a development environment installed, run `make`.

## Credits

Based on [Feral Interactive's FreeTheWheel](http://support.feralinteractive.com/en/faqs/free_the_wheel/) and [jackhumbert's FreeTheWheel](https://github.com/jackhumbert/FreeTheWheel).

## Force-feedback integration (ETS2 / ATS)

FreeTheWheel includes an experimental synthetic force-feedback system for the Logitech Driving Force GT, driven by ETS2 and ATS telemetry. The telemetry plugin sends data to FreeTheWheel over a same-user Unix-domain socket; **FreeTheWheel remains the only process that owns and writes to the wheel's HID device**.

Socket path:

`~/Library/Application Support/FreeTheWheel/ffb.sock`

The IPC interface supports `PING`, `STATUS`, `FORCE -127..127`, `STOP`, `AUTO_FFB ON|OFF`, and independent `SUSPENSION_FFB ON|OFF`, `SURFACE_FFB ON|OFF`, and `COLLISION_FFB ON|OFF` switches. A valid protocol-v3 telemetry session from ETS2 or ATS enables automatic centering. The plugin sends vehicle motion, world orientation, and indexed wheel telemetry at up to 100 Hz. Stale telemetry (more than 300 ms), pause, stop, or disconnect neutralizes the automatic effect. The legacy manual force command has a 2-second watchdog.

### Current verified automatic-centering model

The verified centering model provides a speed-dependent virtual steering spring with steering-rate damping. It is **not full tyre-force feedback**. The `suspension-bumps` branch developed and validated a separate suspension-transient effect. A separate collision-impact channel is implemented and physically validated in ETS2 for impacts with stationary and moving objects.

- No automatic centering force while stationary; force begins above 0.5 m/s.
- Steering deadband: 0.008 normalized input.
- Full spring displacement is reached at 0.22 normalized steering input.
- Speed gain rises progressively with road speed, using an exponent of 0.55, and reaches its maximum gain of 0.70 at 27 m/s (about 97 km/h).
- Steering-rate damping coefficient: 0.22, clamped to ±0.30.
- Output is slewed to avoid abrupt force changes and uses the full signed DFGT range (-127..127).
- Automatic centering starts when valid game telemetry connects; manual `AUTO_FFB ON|OFF` remains available to control it.

This model has been physically tested with the Driving Force GT in ETS2. The steering-centering response increases with speed, remains neutral at standstill, and the final test log reported 5,567 successful force reports out of 5,567. The result is a tested baseline, not a claim that every possible game situation or ATS configuration has been validated.

### Validated suspension transient

The suspension effect estimates per-wheel deflection rate from consecutive protocol-v3 samples and also detects a wheel regaining ground contact after an airborne sample. It uses the strongest indexed wheel signal; wheel order and axle identity are not assumed.

- Deflection-rate threshold rises with road speed: 0.16 m/s at low speed, increasing by 0.010 m/s per m/s of vehicle speed, capped at 0.42 m/s.
- A strong single-wheel transient can trigger alone; a smaller transient must be corroborated by at least two wheel slots (each at 60% of the current threshold).
- Minimum vehicle speed: 1.0 m/s.
- Trigger cooldown: 120 ms; pulse decay time constant: 160 ms.
- Rate-derived pulse: 0.06–0.18 normalized force, scaled from the amount above the adaptive threshold. A detected landing produces a bounded pulse of at least 0.10.
- The steering spring retains its original slew limiter and coefficients. The suspension pulse is mixed after the spring filter so a short transient is not smoothed away; the combined output remains clamped to the existing ±0.70 automatic-force budget.
- It is enabled by default. Use `SUSPENSION_FFB OFF` to isolate the original centering feel, or `SUSPENSION_FFB ON` to re-enable it. `STATUS` reports its state.
- Diagnostics separate spring target, wheel count, peak suspension rate, ground-contact transition, suspension pulse, combined target and final force command.

The effect was physically tested in ETS2: large bumps remained noticeable, while the speed-adaptive threshold and multi-wheel corroboration eliminated the spurious oscillations previously observed on smooth motorway driving. The effect remains a bounded low-rate transient, not high-frequency road texture; its landing cue depends on the game delivering a sampled airborne-to-ground transition. The observed SCS sample cadence of roughly 12–18 Hz cannot reproduce fine, high-frequency surface vibration.

### Validated collision-impact feedback

The collision channel is independent of the steering spring and suspension transient. It uses SCS linear-acceleration magnitude as its primary signal and requires independent corroboration from a sampled wheel-ground transition or simultaneous suspension movement on at least two wheel slots. Local velocity derivatives are deliberately not accepted as corroboration because ordinary acceleration and braking produce the same signal. Jerk is diagnostic only; it is not used as a trigger because finite differences amplify telemetry noise.

- Trigger threshold: 4.5 m/s²; re-arm below 3.0 m/s².
- Corroboration: a wheel-ground transition, or at least two wheel slots with suspension rate of at least 0.22 m/s.
- No minimum speed gate, so impacts that bring the vehicle almost to a stop can still be detected.
- Consecutive high-acceleration samples are latched as one event; a 450 ms cooldown limits repeated pulses from the same impact.
- Pulse amplitude is bounded to 0.22–0.42 normalized force and scales with acceleration above the trigger threshold. The independent 100 Hz output worker applies a 200 ms exponential decay.
- The pulse is added after the steering spring filter and mixed with suspension and surface effects under the shared ±0.70 global force limit.
- It is enabled by default and can be controlled independently with `COLLISION_FFB OFF` or `COLLISION_FFB ON`; `STATUS` reports `collision_ffb=enabled|disabled`. Each accepted trigger emits an `FFB COLLISION EVENT` record with acceleration, velocity-rate, suspension/contact corroboration and pulse strength.

Physical ETS2 testing confirmed a perceptible impact through the DFGT when colliding with both stationary objects and moving vehicles. This validates the effect for those tested scenarios; it does not establish that every high-acceleration event (for example emergency braking or every curb/jump condition) is classified perfectly, nor does it validate ATS. The `--telemetry-diagnostic` mode continues to suppress every HID force write.

### Longitudinal tyre-slip feedback (initial ETS2 validation)

The longitudinal detector now runs during normal gameplay, not only in passive diagnostic mode. It retains the reviewed straight-line classifier: at least two grounded wheel channels, wheel-speed deviation of at least 12% (or a 22% extreme outlier), steering input within ±0.06, vehicle speed above 4 m/s, and corroborating longitudinal acceleration/deceleration above ±0.40 m/s². The wheel-speed reference remains the empirical straight-asphalt calibration of 0.3147 rotations/s per m/s.

A force event requires two consecutive candidate telemetry samples. Wheelspin produces a 28 Hz tactile pulse with a 0.16 normalized envelope; braking lock produces a 21 Hz pulse with a 0.18 envelope. Each pulse decays with a 220 ms time constant, and a 320 ms cooldown limits retriggering. The 100 Hz output worker synthesizes the carrier independently of the slower SCS telemetry cadence. The effect is mixed after the steering spring with suspension, collision and surface effects under the shared ±0.70 global force cap.

The effect is enabled by default and can be isolated with `TYRE_SLIP_FFB OFF` / `TYRE_SLIP_FFB ON`; `STATUS` reports `tyre_slip_ffb`. `FFB TYRE EVENT` logs each generated pulse with its classifier evidence. The understeer estimate remains diagnostic-only and does not generate force.

The extended diagnostic capture showed no longitudinal-slip candidates on the user's deliberately aggressive asphalt driving, while the candidates in that capture occurred on snow. This supports an initial functional implementation but does not prove a direct physical slip measurement: SCS does not expose tire slip ratio or tire force here, wheel-slot roles remain unmapped, and snow may alter effective rolling radius. The first physical test confirmed event generation and output delivery, but the user could not perceive the low-amplitude pulses. The envelopes have now been raised for the next physical validation; this adjustment is not yet confirmed by a follow-up drive. Validate wheelspin under controlled acceleration and braking lock on a low-grip surface in ETS2 before considering the effect fully validated; ATS remains outside this test.
### Dynamic road-surface catalog

The telemetry plugin does not contain a hard-coded list of surface types. On every game session, it receives the SCS `substances` configuration and sends the indexed identifiers to FreeTheWheel over the existing telemetry IPC connection. ETS2 and ATS provide their own catalog; a later game update can add, remove, or reorder entries without requiring a source-code table update.

The catalog is transferred as a bounded transaction (begin, indexed entries, end/count). FreeTheWheel validates indices, identifiers, duplicate indices and the declared entry count, then replaces the active catalog only after the complete update is valid. An incomplete or malformed update is discarded; unknown or unmapped wheel substance indices remain `unknown`. The current catalog is cleared when a new game telemetry session takes ownership, so an ETS2 catalog cannot leak into an ATS session.

The catalog also drives an initial, deliberately low-amplitude surface-texture layer. The telemetry callback selects the strongest known grounded-wheel surface by its resolved identifier; it does not assume fixed numeric indices or wheel ordering. Continuous texture is synthesized by a separate 100 Hz output worker rather than by the 12–18 Hz telemetry callback, and is mixed with the existing spring and suspension pulse under the same global ±0.70 force cap.

Initial surface mapping (normalized force amplitude before the global mix cap):

- `road_smooth` / `ice`: 0.002; `road`: 0.003; `concrete`: 0.005.
- `snow` / `road_snow`: 0.006; `grass`: 0.010.
- `dirt`: 0.012; `road_dirt`: 0.014; `road_coarse`: 0.018; `gravel`: 0.025.
- `rumble_stripe`: 0.035 with a low-frequency amplitude modulation.
- Unknown, `static`, `invis`, `metal`, `rubber`, `plastic`, `glass`, `wood`, and `soft`: no texture until their behavior is characterized.

Texture starts above 2 m/s, uses a speed-dependent 24–38 Hz carrier, and fades in/out to avoid abrupt transitions. It is **enabled by default** whenever FreeTheWheel starts. Send `SURFACE_FFB OFF` over the FFB socket to disable it immediately, or `SURFACE_FFB ON` to re-enable it; `STATUS` reports `surface_ffb=enabled|disabled`. The output worker neutralizes the effect when telemetry becomes stale, the session pauses/stops, or automatic FFB is disabled. The initial mapping has been physically validated in ETS2: distinct surface textures were perceptible, remained separate from steering centering, and rumble strips were clearly felt. The validation capture recorded 55,804 successful output reports out of 55,804. Gravel and dirt were not encountered in that drive, so those mappings remain unvalidated.

The `FFB WHEEL DIAG` line continues to display both the numeric substance index and its dynamically resolved identifier when available.

### Installing the ETS2 / ATS telemetry plugin

The game-side telemetry integration is a separate plugin. Build it from the repository root with:

```sh
make telemetry-probe
```

This produces exactly one file that must be copied into each game's plugin directory:

- `telemetry/libFTWTelemetry.dylib` → `Euro Truck Simulator 2.app/Contents/MacOS/plugins/`
- `telemetry/libFTWTelemetry.dylib` → `American Truck Simulator.app/Contents/MacOS/plugins/`

The destination is the `plugins` directory inside each game's app bundle (create that directory if it does not exist). The same compiled `.dylib` is used by both games; the plugin identifies ETS2 versus ATS from the SCS SDK game ID. **No other FreeTheWheel source, header, executable, or SDK file is copied into either game directory.** The `FreeTheWheel` executable is built separately with `make` and launched by the user; it must remain running while playing so the plugin can connect to its IPC socket.

Example for a Steam library mounted at `/Volumes/Reciberga/SteamLibrary`:

```sh
ETS2="/Volumes/Reciberga/SteamLibrary/steamapps/common/Euro Truck Simulator 2/Euro Truck Simulator 2.app/Contents/MacOS/plugins"
ATS="/Volumes/Reciberga/SteamLibrary/steamapps/common/American Truck Simulator/American Truck Simulator.app/Contents/MacOS/plugins"
mkdir -p "$ETS2" "$ATS"
cp telemetry/libFTWTelemetry.dylib "$ETS2/"
cp telemetry/libFTWTelemetry.dylib "$ATS/"
```

Rebuild and recopy the `.dylib` to both destinations whenever the telemetry plugin changes. Build the `FreeTheWheel` executable from the same branch/revision as the plugin: the dynamic catalog records are an additive protocol-v3 extension, so an older IPC server does not understand them. ETS2 and ATS each load their own copy from their respective app bundle.

### Passive telemetry diagnostic mode

To inspect ETS2/ATS protocol-v3 telemetry without producing any wheel force, launch:

```sh
./FreeTheWheel --telemetry-diagnostic
```

The mode preserves native wheel setup and telemetry reception, but suppresses all force-feedback HID writes. `FORCE` and `AUTO_FFB ON` are rejected. The process output includes `FFB AUTO DIAG: output_mode=diagnostic-only`, `FFB WHEEL DIAG`, `FFB COLLISION SAMPLE`, `FFB TYRE SAMPLE`, and `FFB TYRE DETECTOR` records for accepted driving samples. The tyre detector is passive: it reports a sustained low yaw-response candidate relative to the empirical asphalt reference and independent longitudinal wheel-speed anomalies (`traction_spin` / `braking_lock`). Its current reference uses the measured yaw-response proxy by speed and the straight-asphalt wheel calibration of 0.3147 rotations/s per m/s (effective radius about 0.506 m). Slip classification is restricted to near-straight samples and requires multiple wheel slots or a large outlier plus longitudinal acceleration/deceleration evidence. These are provisional indicators, not direct tire-slip or tire-force measurements; SCS exposes no direct slip ratio or tire force here, and the 16 wheel slots are not assumed to have a fixed axle order. The detector does not generate force. Collision records include linear/angular acceleration, acceleration jerk, velocity, sample interval, and suspension corroboration. Angular acceleration and its derived jerk are logged in the SCS native units (rotations/s² and rotations/s³), not radians. See [the telemetry protocol guide](docs/FFB_TELEMETRY_PROTOCOL.md#passive-telemetry-validation-mode) for interpretation and test conditions.

### Development roadmap: additional force-feedback effects

Keep the verified centering, suspension, surface-texture and collision effects unchanged while adding each new effect independently on its own development branch. All four current effects have been physically validated in ETS2 within the scenarios documented above. ATS and untested edge cases remain outside that validation. Proposed next work:

1. **Tyre slip and scrub** — estimate slip-related effects only where the available telemetry supports a reliable signal; avoid presenting steering angle alone as measured tyre force.
2. **Mixing and regression** — continue checking interactions between effects, global force budget, per-effect limits, filtering, and deterministic decay. Re-test standstill neutrality, speed dependence, false triggers during braking, pause/disconnect fail-safe, 900° range, buttons, and pedals.

For every effect: add it behind an independent enable/disable control, log its input and output, test it alone at low intensity, then test interactions with the existing centering model. Do not change HID discovery, wheel configuration, buttons, pedals, or the proven centering coefficients as part of these effect-specific changes.
