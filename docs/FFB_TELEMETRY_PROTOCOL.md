# FreeTheWheel telemetry IPC and force model (design)

Status: runtime implementation on `surface-texture`. Automatic centering starts when a valid telemetry session connects; the independent surface-texture layer is enabled by default and can be disabled with `SURFACE_FFB OFF`.

## Goals and invariants

- One process owns the Logitech Driving Force GT (DFGT) HID device: FreeTheWheel.
- The SCS telemetry plugin for ETS2/ATS never opens, claims, or writes to HID.
- Preserve the existing native-mode setup, 900-degree range, buttons, pedals, and discovery-manager ownership path.
- Keep the existing manual IPC commands (`PING`, `STATUS`, `FORCE -32..32`, `STOP`) compatible; add `AUTO_FFB ON|OFF` as an explicit master switch.
- A pause, game shutdown, disconnect, malformed stream, stale sample, or I/O error must lead to neutral output.
- Do not claim physical road-force telemetry from the currently registered channels. `truck.effective.steering` is a normalized game steering signal, not a measured steering-wheel angle or tire aligning torque.

## Transport

Use the existing same-user Unix-domain stream socket:

`~/Library/Application Support/FreeTheWheel/ffb.sock`

Retain directory mode 0700, socket mode 0600, and `getpeereid()` same-UID validation.

The plugin opens one persistent connection per game session. The server handles multiple newline-delimited records on that connection until EOF. A connection is a telemetry session; only one active telemetry session is allowed. A newly authenticated session replaces the previous session only after the old session is stopped and closed.

Use bounded line buffering (maximum 2048 bytes per record). Reject overlong, incomplete, non-ASCII/control-character, non-finite, or out-of-range fields. Do not let untrusted values reach HID report construction.

## Protocol version 1

All records are ASCII, newline terminated, space separated. Decimal floating-point fields use a dot.

### Client to server

Handshake, once after connect:

`HELLO FTW_TELEMETRY 1 ETS2\n`

or

`HELLO FTW_TELEMETRY 1 ATS\n`

Telemetry sample, at a target 60 Hz (maximum 100 Hz):

`T 1 <seq> <monotonic_ms> <speed_mps> <steering> <rpm> <state>\n`

- `seq`: unsigned monotonically increasing 32-bit sequence number; wrap is permitted.
- `monotonic_ms`: sender monotonic milliseconds; used for diagnostics only (do not compare clock domains).
- `speed_mps`: finite signed speed in m/s, accepted range -100..100.
- `steering`: finite normalized effective steering, accepted range -1..1.
- `rpm`: finite engine RPM, accepted range 0..20000.
- `state`: `DRIVING`, `PAUSED`, or `STOPPED`.

Explicit stop:

`STOP\n`

The plugin sends `STOP` before orderly disconnect and whenever the SCS paused event fires. It also closes the socket on shutdown. If send fails, it closes the socket; server-side session timeout is authoritative.

### Server to client

Handshake response:

`READY 1 <max_rate_hz>\n`

Optional diagnostic response:

`ERR <reason>\n`

Telemetry is one-way after handshake; do not require an ACK for every frame. This avoids blocking the SCS callback. The server may log counters and the last accepted sequence locally.

## Protocol version 3 — expanded vehicle, wheel and orientation telemetry

The current plugin and server use protocol version 3. The handshake is:

`HELLO FTW_TELEMETRY 3 ETS2\n` or `HELLO FTW_TELEMETRY 3 ATS\n`

The server replies `READY 3 <max_rate_hz>\n`. Versions 1 and 2 clients are not accepted by this branch; legacy manual commands remain unchanged.

A version 3 sample has this fixed field order:

`T 3 <seq> <monotonic_ms> <speed_mps> <effective_steering> <rpm> <linear_vx> <linear_vy> <linear_vz> <angular_vx> <angular_vy> <angular_vz> <linear_ax> <linear_ay> <linear_az> <angular_ax> <angular_ay> <angular_az> <world_heading> <world_pitch> <world_roll> [wheel fields × 16] <state>\n`

Each of the 16 wheel slots contains five values in index order (0 through 15):

`<suspension_deflection_m> <on_ground_0_or_1> <substance_id> <wheel_angular_velocity_rps> <wheel_steering_rotations> `

Vehicle-space vectors use the SCS SDK axes: X right, Y up, Z backwards. Linear velocity is in m/s; angular velocity is in rotations/s; linear acceleration is in m/s²; angular acceleration is in rotations/s². `world_heading` is the world Euler heading in turns ([0,1) maps to 0–360 degrees); `world_pitch` and `world_roll` use the normalized SCS Euler units. Wheel channels are indexed per the SCS SDK. A slot without a current value retains its initialized neutral/default value. The passive `FFB COLLISION SAMPLE` diagnostic preserves angular acceleration in the SDK's native rotations/s² units; its finite-difference angular jerk is therefore rotations/s³. These are not radians-based values.

The plugin registers these SCS channels:
- Existing: `truck.speed`, `truck.effective.steering`, `truck.engine.rpm`.
- Vehicle motion: `truck.local.velocity.linear`, `truck.local.velocity.angular`, `truck.local.acceleration.linear`, `truck.local.acceleration.angular`.
- World orientation: `truck.world.placement` (`SCS_VALUE_TYPE_dplacement`); the plugin transmits its Euler heading, pitch and roll.
- For wheel indices 0–15: `truck.wheel.suspension.deflection`, `truck.wheel.on_ground`, `truck.wheel.substance`, `truck.wheel.angular_velocity`, `truck.wheel.steering`.

The diagnostic compares the wrapped frame-to-frame world-heading rate (converted from turns/s to rad/s) with local angular velocity Y (converted from rotations/s to rad/s). The comparison is logged only; it does not affect the force calculation.

These additions feed the suspension-transient, surface-texture and collision-impact effects. They do not provide measured tire forces or tire aligning torque. The initial surface layer and collision pulse are synthesized by the independent HID output worker described below.


## Initial surface-texture output

The server resolves each grounded wheel's substance index through the active session catalog. It selects the strongest mapped texture amplitude among grounded wheels; numeric indices and wheel-slot axle ordering are never assumed. The initial mapping is intentionally conservative:

| Substance ID | Normalized amplitude |
| --- | ---: |
| `road_smooth`, `ice` | 0.002 |
| `road` | 0.003 |
| `concrete` | 0.005 |
| `snow`, `road_snow` | 0.006 |
| `grass` | 0.010 |
| `dirt` | 0.012 |
| `road_dirt` | 0.014 |
| `road_coarse` | 0.018 |
| `gravel` | 0.025 |
| `rumble_stripe` | 0.035, with 6 Hz amplitude modulation |

Unmapped and uncharacterized IDs produce no texture. Texture is active only above 2 m/s, uses a 24–38 Hz speed-dependent carrier, and fades in/out. It is enabled by default and controlled independently with `SURFACE_FFB ON|OFF`; `STATUS` reports `surface_ffb`. The output worker runs at 100 Hz and mixes texture with the steering spring and suspension pulse under the existing ±0.70 global force cap. It neutralizes output when automatic FFB is disabled or telemetry is stale/paused/stopped. Physical ETS2 validation confirmed perceptibly different surface textures, independence from the centering spring, and a distinct rumble-strip response. The validation capture recorded 55,804 successful HID output reports out of 55,804. The capture included road, concrete, grass, coarse road, snow and rumble strips; dirt and gravel were not encountered and remain unvalidated. These are validated initial amplitudes, not a claim that every catalog substance has been tested.

## Validated collision-impact channel

The collision effect is an independent transient mixed with the steering spring, suspension and surface layers. Linear-acceleration magnitude from SCS is the primary trigger. To reject isolated telemetry spikes and avoid confusing normal acceleration/braking with impacts, a candidate must also have independent wheel evidence: a sampled wheel-ground transition or simultaneous suspension movement on at least two wheel slots. A finite-difference local velocity rate is not accepted as corroboration because it rises during ordinary acceleration and braking. Jerk is logged for analysis but is not used as a trigger because finite differences amplify sample noise.

Current trigger and output parameters:

- Trigger at linear-acceleration magnitude >= 4.5 m/s²; re-arm after it falls below 3.0 m/s².
- No minimum speed gate: a genuine collision can reduce speed almost to zero before the peak acceleration sample is delivered.
- Corroboration is a wheel-ground transition or at least two wheel slots with suspension rate >= 0.22 m/s.
- A latch groups consecutive qualifying samples into one event. A 450 ms cooldown prevents repeated pulses from the same impact.
- Pulse magnitude is clamped to 0.22–0.42 normalized force, based on acceleration above the trigger threshold. The independent 100 Hz output worker applies a 200 ms exponential decay.
- The pulse is added after the steering spring filter and mixed with suspension and surface effects under the shared ±0.70 global force limit.
- `COLLISION_FFB ON|OFF` controls this channel independently; `STATUS` reports `collision_ffb`. The periodic `FFB AUTO DIAG` line reports its enable state, pulse amplitude and current linear-acceleration magnitude. Each accepted impact emits one `FFB COLLISION EVENT` record containing acceleration, local velocity-rate, suspension/contact corroboration, and pulse strength.

Physical ETS2 testing with the Logitech Driving Force GT confirmed a perceptible impact when colliding with both stationary objects and moving vehicles. This validates those tested scenarios. It does not prove perfect classification for emergency braking, every curb strike, jumps, or all other high-acceleration events, and it does not validate ATS. The `--telemetry-diagnostic` mode continues to calculate diagnostics only and suppresses all HID force output.

## Longitudinal tyre-slip feedback

The longitudinal detector runs in both normal gameplay and passive diagnostic mode. It compares grounded wheel angular speed with vehicle speed using the empirical straight-asphalt calibration of 0.3147 wheel rotations/s per m/s. It only evaluates samples above 4 m/s with steering input within ±0.06, at least two valid grounded wheel channels, and a 30–250 ms interval between consecutive near-straight samples. A wheel-speed deviation of at least 12% is required on two or more channels, or one channel must exceed the 22% extreme threshold. The vehicle speed derivative must independently exceed +0.40 m/s² for wheelspin or fall below -0.40 m/s² for braking lock.

The force effect requires two consecutive candidate telemetry samples and is disabled in diagnostic-only mode. It is intentionally a short tactile cue rather than a continuous force:
- Wheelspin: 20 Hz carrier, 0.20 normalized envelope.
- Braking lock: 21 Hz carrier, 0.18 normalized envelope.
- Exponential envelope decay: 220 ms; minimum retrigger interval: 320 ms.
- The independent 100 Hz output worker synthesizes the carrier; the telemetry callback only triggers and bounds its envelope.
- The effect is mixed with centering, suspension, collision and surface effects under the shared ±0.70 normalized output cap.
- `TYRE_SLIP_FFB ON|OFF` controls it independently; `STATUS` reports `tyre_slip_ffb`. Each generated pulse emits an `FFB TYRE EVENT` diagnostic with the classifier evidence.

The extended ETS2 diagnostic capture used to justify this first implementation produced no longitudinal-slip candidates during deliberately aggressive asphalt driving; all observed candidates occurred on snow. This is encouraging evidence against false triggers during ordinary hard acceleration/braking on asphalt, but it is not a direct measurement of tire slip ratio or tire force. The asphalt rolling-speed calibration may not transfer exactly to snow, and wheel-slot axle/drivetrain roles remain unidentified. The first normal-gameplay test confirmed event generation and output delivery, but the user could not perceive the low-amplitude pulses. The envelopes have now been raised for the next physical validation; this adjustment is not yet confirmed by a follow-up drive. Validate controlled wheelspin and braking lock physically in ETS2 before calling the effect fully validated. ATS has not been tested.
## Server timing and fail-safe behavior

- Accept no more than 100 samples/second; ignore excess samples rather than queueing them.
- Use the server's own monotonic clock for freshness.
- If no valid DRIVING sample arrives for 300 ms, ramp torque to zero and close/neutralize the FFB effect.
- PAUSED, STOPPED, STOP, EOF, peer replacement, parse failure, or HID write failure immediately requests neutral output; ramp down over at most 50 ms where the device remains writable.
- Preserve the existing 2-second watchdog for the legacy manual `FORCE` command. Telemetry mode has its own tighter 300 ms freshness deadline.
- Never block the SCS callback waiting for an IPC reply. Use nonblocking connect/send with a bounded output buffer; drop stale telemetry samples rather than allowing a backlog.

## Initial force calculation: synthetic centering and damping only

The currently verified SCS channels are speed, effective steering, and engine RPM. They are sufficient for a conservative *synthetic centering feel*, not authentic tire/road force feedback. Do not describe the first implementation as road texture, collision, curb, or tire self-aligning torque.

Let:
- (s) be effective steering clamped to [-1, 1].
- (v = |speed_mps|).
- (s_f) be a low-pass filtered steering value.
- (dot{s_f}) be its derivative in 1/s, calculated from server monotonic sample times and clamped to a safe range.

Speed gain:

`g(v) = clamp(v / 8.0, 0.15, 1.0)`

At standstill or near standstill (v < 0.5 m/s), force is disabled. Between 0.5 and 8 m/s, centering strength increases smoothly with speed; above 8 m/s it is capped.

Normalized synthetic torque:

`u = g(v) * (-0.22 * s_f - 0.035 * clamp(dot_s, -4, 4))`

Then:
1. Apply a small steering deadband (|s_f| < 0.015 => centering term zero).
2. Clamp (u) to [-0.25, 0.25] initially.
3. Apply a slew-rate limit so output cannot jump; initial limit 1.0 normalized unit/second.
4. Apply a short low-pass filter (time constant about 40 ms).
5. Convert the bounded normalized value to a force integer in [-8, 8] and use the same seven-byte output report already exercised by the manual `FORCE 8` test. This reuses a known-working output path, but the automatic effect's steering polarity and subjective feel still require physical validation. Automatic output remains disabled by default until explicitly enabled with `AUTO_FFB ON`.

The coefficients above are deliberately conservative starting values, not calibrated DFGT constants. Keep them in a config structure so they can be tuned without changing protocol parsing. Provide a master enable and immediate STOP.

## Later improvements (separate validation required)

For richer effects, register and validate additional SCS channels or events for wheel position, chassis/cabin angular motion, individual wheel slip, suspension deflection, and road surface data where the SDK/game exposes them. Only then consider speed-sensitive damping, vibration, bumps, and surface effects. Each effect needs its own bounded amplitude, filtering, and fail-safe tests.

## Implementation sequence

1. Implement persistent IPC session and strict parser in FreeTheWheel; keep legacy commands working.
2. Unit-test parser boundaries, rate limiting, sequence wrap, disconnect, stale timeout, pause, and unauthorized peer rejection.
3. Add plugin nonblocking connection/reconnection and telemetry sender; no HID references in the plugin.
4. Add telemetry-to-torque calculation behind a disabled-by-default feature flag.
5. Validate DFGT output report semantics and polarity at minimal force, with a physical emergency stop available.
6. Test in ETS2, then ATS; verify pause/exit/disconnect all neutralize the wheel.
7. Re-run the regression checks for 900-degree range, every button, pedals, and manual `FORCE 8`/ `STOP`.

No input/HID discovery, button, pedal, native-mode, or 900-degree configuration code should be changed as part of the telemetry IPC implementation.


## Passive surface-substance table capture

The telemetry plugin registers for `SCS_TELEMETRY_EVENT_configuration` during initialization and filters the `substances` configuration. For every `id` attribute it logs the zero-based configuration index and the string substance ID to the game log:

```text
FreeTheWheel ETS2 telemetry: substances table begin
FreeTheWheel ETS2 telemetry: substance index=0 id=...
FreeTheWheel ETS2 telemetry: substances table end entries=...
```

The index is the same index reported by `truck.wheel.substance`. The table is emitted again whenever SCS sends an updated substances configuration. This is diagnostic capture only: it does not change protocol v3, wheel-force output, or surface classification. Repeat independently in ETS2 and ATS; their substance tables may differ. The SDK's initial configuration event is delivered after successful plugin initialization, so the callback must be registered during `scs_telemetry_init`.

## Dynamic substances catalog IPC

The plugin registers for `SCS_TELEMETRY_EVENT_configuration` during `scs_telemetry_init` and filters the `substances` configuration. The SCS SDK specifies that the initial configuration is delivered after successful initialization and before other callbacks; subsequent configuration changes are delivered through the same event. Each `id` attribute carries a zero-based array index in `scs_named_value_t::index`.

For every substances configuration, the plugin sends a transaction over the already-established telemetry stream:

```text
SUBSTANCES 3 BEGIN
SUBSTANCE 3 <index> <hex-encoded-UTF8-id>
...
SUBSTANCES 3 END <entry-count>
```

IDs are hex-encoded byte-for-byte so the stream remains whitespace-delimited ASCII. The server bounds the index and identifier length, rejects invalid encodings and duplicate indices, and verifies the final entry count. It builds a candidate catalog separately and atomically replaces the active catalog only after a valid END record. A malformed update is discarded without interrupting telemetry samples; an incomplete transaction is never committed. An empty complete catalog clears the active catalog. A new telemetry session clears the previous session's catalog before accepting the new game's configuration.

Wheel samples continue to carry the numeric `truck.wheel.substance` index in protocol v3; no fixed surface names are embedded in sample records. FreeTheWheel resolves indices against the current session catalog for diagnostics. Missing or out-of-range entries are reported as `unknown`, never guessed. ETS2 and ATS catalogs are independent and may change with game updates. Catalog metadata does not itself generate force feedback.

## Passive telemetry validation mode

Launch FreeTheWheel with `--telemetry-diagnostic` to validate ETS2/ATS protocol-v3 telemetry without generating wheel force:

```sh
./FreeTheWheel --telemetry-diagnostic
```

This flag leaves native wheel setup and the telemetry IPC server available, but suppresses all FFB HID output. In this mode:
- A telemetry connection is accepted and samples are parsed/rate-limited as usual.
- The existing centering calculation runs only to expose candidate values in diagnostics; it does not open the wheel for force output or send force/neutral reports.
- `FORCE` and `AUTO_FFB ON` requests are rejected; `STOP` does not write to the wheel.
- The status response reports `auto_ffb=diagnostic`.
- Closing the game/plugin session does not issue an FFB HID stop report.

With the game running, inspect the FreeTheWheel process output:
- `FFB AUTO DIAG: output_mode=diagnostic-only` reports sample timing, speed, local velocity/acceleration, angular motion, orientation, derived heading/motion rates, steering and the calculated candidate force.
- `FFB WHEEL DIAG` reports all 16 indexed wheel slots: steering, angular velocity, ground contact, suspension deflection and substance ID.
- `FFB COLLISION SAMPLE` emits one record for each accepted driving sample, including speed, local linear/angular velocity, SCS linear/angular acceleration and vector magnitudes, finite-difference linear/angular jerk (when available), sample interval, reconstructed local velocity derivative, and suspension/contact corroboration.
- `FFB TYRE SAMPLE` emits one raw kinematics record per accepted driving sample: vehicle speed, steering input, local yaw rate, and each indexed wheel slot's ground-contact flag, steering rotation and angular velocity. It is intended for tyre-slip and cornering-response analysis only; it does not classify slip or generate an effect.

- `FFB TYRE DETECTOR` emits passive estimates beside the raw sample. The cornering channel computes `yaw_response = |yaw_rate| / (|speed| * |steer_in|)` and compares it with an empirical asphalt reference interpolated at 3, 7.5, 12.5, 17.5 and 22.5 m/s (0.1810, 0.1654, 0.1577, 0.1470 and 0.1368 respectively). A candidate is valid only above 3 m/s, with steering input above 0.06, at least two grounded wheel-steering channels, nonzero wheel-steering telemetry, and a 30–150 ms sample interval. The understeer flag requires three consecutive valid samples below 65% of the reference and clears above 78%. This is a relative yaw-response anomaly, not a physical tire-force or slip-angle measurement; the wheel-steering values currently serve as a validity check rather than a calibrated steering-angle input.
- The longitudinal channel uses the straight-asphalt empirical calibration of 0.3147 wheel rotations/s per m/s (effective rolling radius about 0.506 m). It compares grounded wheel angular speed with vehicle speed and uses a 12% deviation threshold (22% for a single-wheel extreme). To avoid turn-induced inner/outer wheel-speed differences, it is evaluated only with steering input within ±0.06 and speed above 4 m/s. A `traction_spin` or `braking_lock` candidate additionally requires at least two wheel slots (or one extreme outlier) and a vehicle speed derivative above +0.40 m/s² or below -0.40 m/s² respectively. At least two valid grounded wheel channels are required in all cases; one extreme outlier means one wheel exceeds the 22% threshold while at least two channels are valid. The previous and current samples must both be near-straight. It is intentionally conservative and may miss wheelspin at steady speed or lockup without a clear speed change.
- These thresholds are initial empirical diagnostics, not calibrated tire models. Surface, tire, load, drivetrain, wheel-slot availability, gear changes and game physics may change the relationship. No tyre effect is mixed into force output; the detector only writes diagnostic text and is safe to run with `--telemetry-diagnostic`.

`FFB COLLISION SAMPLE` and `FFB TYRE SAMPLE` are raw diagnostic measurements. `FFB TYRE DETECTOR` is a provisional heuristic classifier, not a direct measurement of tire force or slip. Compare straight-line acceleration, steady cruising, gentle and tight left/right turns, braking in a straight line, and (where safe) controlled loss-of-grip scenarios before treating its candidates as validated effects. Wheel slot ordering and effective tyre radii must be established empirically; do not infer axle identity from slot number. Wheel angular velocity is in rotations/s and wheel steering is in rotations. Jerk is derived from consecutive samples and can amplify telemetry noise; use it together with acceleration, velocity change, suspension evidence, and repeatability.
- The plugin's game log reports initialization, missing indexed wheel channel registrations, connection state and periodic frame/speed updates.

Important interpretation:
- A successful SCS channel registration does not prove that the game is delivering changing values. Compare callback-driven values while parked, steering, moving and crossing different surfaces.
- Wheel slots can be unused or retain their initialized defaults. Do not treat all 16 slots as physical wheels until their values and indices are identified empirically.
- If the plugin logs that some indexed wheel channels are unavailable, record that warning. Base vehicle channels remain independently registered.
- A quiet wheel diagnostic line or constant value is not proof of a working channel; compare several driving conditions and repeat the capture in ATS separately.

The diagnostic mode is temporary tooling. Normal launch without the flag retains the existing automatic-centering behaviour.


## Validated suspension transient

The implementation derives a per-wheel suspension-deflection rate from consecutive accepted protocol-v3 samples. It considers a wheel slot present when it has a substance ID, ground contact, or a non-neutral wheel value; it does not assume that all 16 slots are physical wheels or that their order identifies an axle. It also tracks ground-contact state across airborne samples and detects a sampled airborne-to-ground transition as a landing cue.

The strongest absolute per-wheel rate is retained, but the trigger threshold adapts to road speed: 0.16 m/s at 0 m/s, rising by 0.010 m/s for each 1 m/s of vehicle speed, capped at 0.42 m/s. A strong single-wheel transient may trigger alone. A smaller transient is accepted only when at least two wheel slots each exceed 60% of the current threshold in the same sample, reducing isolated suspension noise on smooth high-speed roads. A sampled landing transition remains an independent trigger. Vehicle speed must be at least 1.0 m/s. The pulse has a 120 ms minimum trigger interval, a 160 ms exponential decay time constant, and a rate-derived normalized amplitude of 0.06–0.18 based on the excess above threshold. A landing pulse is at least 0.10. The existing steering spring coefficients and spring slew limiter are unchanged; the suspension pulse is mixed after the spring filter and the combined output remains within the existing ±0.70 automatic-force budget.

The effect is enabled by default and can be controlled independently through the legacy IPC socket:

- `SUSPENSION_FFB ON`
- `SUSPENSION_FFB OFF`

`STATUS` reports `suspension_ffb=enabled|disabled`. The periodic `FFB AUTO DIAG` line reports valid wheel-slot count, peak suspension-deflection rate, whether a landing transition was detected, pulse level, spring target, combined target and final force command. Diagnostic-only mode calculates and logs the candidate pulse but still performs no HID force writes.

This is an experimental low-rate transient, not high-frequency road texture. The currently observed ETS2 telemetry cadence (about 12–18 Hz in the validation capture) limits the detail that can be represented. The landing cue requires the game to deliver an airborne sample followed by a ground-contact sample. Physical ETS2 testing confirmed that large bumps remain noticeable and that speed-adaptive filtering removes the spurious oscillations previously heard/felt on smooth motorway driving. This physical result does not establish continuous high-frequency road texture or validate every ATS surface.
