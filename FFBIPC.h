#ifndef FREETHEWHEEL_FFBIPC_H
#define FREETHEWHEEL_FFBIPC_H

// Same-user Unix-domain socket for the ETS2/ATS telemetry bridge.
//
// Legacy one-shot commands (newline optional):
//   PING, STATUS, SHARED_PROBE, PROBE, FORCE <signed-intensity -127..127>,
//   AUTO_FFB ON|OFF, SUSPENSION_FFB ON|OFF, SURFACE_FFB ON|OFF,
//   COLLISION_FFB ON|OFF, TYRE_SLIP_FFB ON|OFF, STOP
//
// Persistent telemetry session (newline-delimited):
//   HELLO FTW_TELEMETRY 3 <ETS2|ATS>
//   T 3 <sequence> <sender_monotonic_ms> <speed_mps> <steering> <rpm>
//     <linear_velocity[3]> <angular_velocity[3]>
//     <linear_acceleration[3]> <angular_acceleration[3]>
//     <world_heading> <world_pitch> <world_roll>
//     repeated 16 times: <suspension> <on_ground> <substance>
//                        <wheel_angular_velocity> <wheel_steering>
//     <DRIVING|PAUSED|STOPPED>
//   STOP
//   SUBSTANCES 3 BEGIN
//   SUBSTANCE 3 <index> <hex-encoded-UTF8-id>
//   SUBSTANCES 3 END <entry-count>
//
// The substances catalog is sent dynamically by the game plugin and is
// replaced only after a complete, validated transaction. The
// numeric wheel substance indices in telemetry samples are resolved against
// the active session catalog; unknown indices remain unknown.
//
// A valid telemetry connection enables automatic centering output. The
// speed-dependent spring uses the full signed DFGT force range (-127..127).
// Legacy FORCE remains short-lived and is protected by a 2-second watchdog.
// Telemetry sessions are neutralized on pause/stop, disconnect, or >300 ms
// without a valid sample. The DFGT HID remains owned by FreeTheWheel only.
bool StartFFBIPCServer(bool diagnosticOnly = false);
const char *FFBIPCSocketPath();

#endif
