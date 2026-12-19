#include "FFBIPC.h"
#include "WheelSupports.h"

#include <sys/socket.h>
#include <sys/un.h>
#include <sys/stat.h>
#include <unistd.h>
#include <pthread.h>
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <cstdint>
#include <ctime>
#include <cmath>
#include <algorithm>
#include <chrono>
#include <thread>
#include <vector>
#include <utility>
#include <new>
#include <sys/time.h>

static std::string socketPath;
static pthread_mutex_t ffbMutex = PTHREAD_MUTEX_INITIALIZER;
static pthread_mutex_t telemetryMutex = PTHREAD_MUTEX_INITIALIZER;

static bool ffbSessionOpen = false;
static bool ffbActive = false;
static bool telemetryOutputActive = false;
static bool telemetryFFBEnabled = false;
static bool telemetryDiagnosticOnly = false;
static double filteredForce = 0.0;
static bool telemetryFilterInitialized = false;
static std::chrono::steady_clock::time_point previousTelemetryTime{};
static time_t lastForceTime = 0;
static constexpr int kMaxForce = 127;
static constexpr int kMaxAutoForce = 127;
static constexpr time_t kWatchdogSeconds = 2;

static constexpr size_t kMaxLineLength = 2047;
static constexpr int kTelemetryTimeoutMs = 300;
static constexpr int kTelemetryMaxRateHz = 100;

struct TelemetrySample {
    uint32_t sequence = 0;
    uint64_t senderMonotonicMs = 0;
    double speedMps = 0.0;
    double steering = 0.0;
    double rpm = 0.0;
    double linearVelocity[3] = {};
    double angularVelocity[3] = {};
    double linearAcceleration[3] = {};
    double angularAcceleration[3] = {};
    double heading = 0.0;
    double pitch = 0.0;
    double roll = 0.0;
    struct Wheel {
        double suspension = 0.0;
        bool onGround = false;
        uint32_t substance = UINT32_MAX;
        double angularVelocity = 0.0;
        double steering = 0.0;
    } wheels[16];
    bool driving = false;
    std::chrono::steady_clock::time_point receivedAt{};
};

static int telemetryClientFD = -1;
static bool telemetrySampleValid = false;
static TelemetrySample latestTelemetrySample;
static std::chrono::steady_clock::time_point lastTelemetryAccepted{};
static bool telemetrySequenceValid = false;
static uint32_t lastTelemetrySequence = 0;
static std::vector<std::string> substanceCatalog;

// Resolved against the active game-session substances catalog.
static std::string substanceName(uint32_t index);

// Previous accepted SCS motion sample, used only for diagnostic derivatives.
static bool diagnosticMotionPreviousValid = false;
static uint64_t diagnosticMotionPreviousTimeMs = 0;
static double diagnosticMotionPreviousVelocity[3] = {};
static bool diagnosticAccelerationPreviousValid = false;
static uint64_t diagnosticAccelerationPreviousTimeMs = 0;
static double diagnosticAccelerationPreviousLinear[3] = {};
static double diagnosticAccelerationPreviousAngular[3] = {};
static bool diagnosticHeadingPreviousValid = false;
static uint64_t diagnosticHeadingPreviousTimeMs = 0;
static double diagnosticHeadingPrevious = 0.0;

// Previous effective steering sample for virtual aligning-torque damping.
static bool steeringPreviousValid = false;
static double steeringPrevious = 0.0;

// Suspension transients are independent of the verified steering spring.
// Wheel order is not assumed; the strongest indexed deflection change
// triggers a short, alternating tactile pulse.
static bool suspensionFFBEnabled = true;
static bool surfaceFFBEnabled = true;
static bool collisionFFBEnabled = true;
static double collisionPulse = 0.0;
static double collisionPulsePolarity = 1.0;
static bool collisionAboveThreshold = false;
static bool collisionLastTriggerValid = false;
static std::chrono::steady_clock::time_point collisionLastTrigger{};
static bool tyreSlipFFBEnabled = true;
static double tyreSlipEnvelope = 0.0;
static double tyreSlipPhase = 0.0;
static double tyreSlipFrequency = 26.0;
static unsigned tractionSlipStreak = 0;
static unsigned brakingLockStreak = 0;
static bool tyreSlipLastTriggerValid = false;
static std::chrono::steady_clock::time_point tyreSlipLastTrigger{};
static bool tyreSpeedPreviousValid = false;
static double tyrePreviousSpeed = 0.0;
static uint64_t tyrePreviousTimeMs = 0;
static bool tyrePreviousStraight = false;
static double surfaceTextureTarget = 0.0;
static double surfaceTextureFrequency = 28.0;
static bool surfaceRumbleStripe = false;
static double surfaceTextureEnvelope = 0.0;
static double surfaceTexturePhase = 0.0;
static double surfaceTextureOutput = 0.0;
static uint64_t telemetryOutputReports = 0;
static uint64_t telemetryOutputSuccesses = 0;
static uint64_t telemetryNeutralReports = 0;
static double previousWheelSuspension[16] = {};
static bool previousWheelSuspensionValid[16] = {};
static bool previousWheelGround[16] = {};
static bool previousWheelGroundValid[16] = {};
static double suspensionPulse = 0.0;
static double suspensionPulsePolarity = 1.0;
static bool suspensionLastTriggerValid = false;
static std::chrono::steady_clock::time_point suspensionLastTrigger{};

static void resetSuspensionEffectLocked()
{
    for (size_t i = 0; i < 16; ++i) {
        previousWheelSuspension[i] = 0.0;
        previousWheelSuspensionValid[i] = false;
        previousWheelGround[i] = false;
        previousWheelGroundValid[i] = false;
    }
    suspensionPulse = 0.0;
    suspensionPulsePolarity = 1.0;
    suspensionLastTriggerValid = false;
    suspensionLastTrigger = std::chrono::steady_clock::time_point{};
}

static void resetCollisionEffectLocked()
{
    collisionPulse = 0.0;
    collisionPulsePolarity = 1.0;
    collisionAboveThreshold = false;
    collisionLastTriggerValid = false;
    collisionLastTrigger = std::chrono::steady_clock::time_point{};
}

static void resetMotionDiagnostic()
{
    steeringPreviousValid = false;
    steeringPrevious = 0.0;
    diagnosticMotionPreviousValid = false;
    diagnosticMotionPreviousTimeMs = 0;
    for (double &v : diagnosticMotionPreviousVelocity) v = 0.0;
    diagnosticAccelerationPreviousValid = false;
    diagnosticAccelerationPreviousTimeMs = 0;
    for (double &v : diagnosticAccelerationPreviousLinear) v = 0.0;
    for (double &v : diagnosticAccelerationPreviousAngular) v = 0.0;
    diagnosticHeadingPreviousValid = false;
    diagnosticHeadingPreviousTimeMs = 0;
    diagnosticHeadingPrevious = 0.0;
}

static void replyLine(int fd, const char *line);

static IOReturn sendStopLocked()
{
    if (!ffbSessionOpen) {
        ffbActive = false;
        telemetryOutputActive = false;
        return kIOReturnSuccess;
    }

    const UInt8 report[7] = {0x13, 0, 0, 0, 0, 0, 0};
    IOReturn result = SendNativeDFGTOutputReport(report, 7);
    ffbActive = false;
    telemetryOutputActive = false;
    IOReturn closeResult = CloseNativeDFGTDevice();
    ffbSessionOpen = false;
    return result != kIOReturnSuccess ? result : closeResult;
}

static void resetTyreSlipEffectLocked()
{
    tyreSlipEnvelope = 0.0;
    tyreSlipPhase = 0.0;
    tyreSlipFrequency = 26.0;
    tractionSlipStreak = 0;
    brakingLockStreak = 0;
    tyreSlipLastTriggerValid = false;
    tyreSlipLastTrigger = std::chrono::steady_clock::time_point{};
    tyreSpeedPreviousValid = false;
    tyrePreviousSpeed = 0.0;
    tyrePreviousTimeMs = 0;
    tyrePreviousStraight = false;
}

static void resetTelemetryFilterLocked()
{
    filteredForce = 0.0;
    telemetryFilterInitialized = false;
    previousTelemetryTime = std::chrono::steady_clock::time_point{};
    surfaceTextureTarget = 0.0;
    surfaceTextureEnvelope = 0.0;
    surfaceTextureOutput = 0.0;
    surfaceTexturePhase = 0.0;
    surfaceRumbleStripe = false;
    resetTyreSlipEffectLocked();
    resetMotionDiagnostic();
    resetSuspensionEffectLocked();
    resetCollisionEffectLocked();
}

static double surfaceTextureAmplitude(const std::string &surface)
{
    if (surface == "road") return 0.003;
    if (surface == "road_smooth") return 0.002;
    if (surface == "concrete") return 0.005;
    if (surface == "road_coarse") return 0.018;
    if (surface == "dirt") return 0.012;
    if (surface == "road_dirt") return 0.014;
    if (surface == "gravel") return 0.025;
    if (surface == "grass") return 0.010;
    if (surface == "snow" || surface == "road_snow") return 0.006;
    if (surface == "ice") return 0.002;
    if (surface == "rumble_stripe") return 0.035;
    return 0.0;
}

static IOReturn neutralizeTelemetryEffectLocked()
{
    if (!ffbSessionOpen) {
        ffbActive = telemetryOutputActive = false;
        return kIOReturnSuccess;
    }
    const UInt8 report[7] = {0x13, 0, 0, 0, 0, 0, 0};
    const IOReturn result = SendNativeDFGTOutputReport(report, 7);
    ffbActive = telemetryOutputActive = false;
    return result;
}

static void applyTelemetryForce(const TelemetrySample &sample)
{
    static auto diagnosticWindowStart = std::chrono::steady_clock::time_point{};
    static uint64_t diagnosticSamples = 0;
    static uint64_t diagnosticZeroSamples = 0;
    static uint64_t diagnosticSuspensionEvents = 0;
    static IOReturn diagnosticLastResult = kIOReturnSuccess;
    static unsigned understeerCandidateSamples = 0;
    static bool understeerDetected = false;
    pthread_mutex_lock(&ffbMutex);
    if ((!telemetryFFBEnabled && !telemetryDiagnosticOnly) || !sample.driving) {
        if (telemetryOutputActive &&
            neutralizeTelemetryEffectLocked() != kIOReturnSuccess)
            (void)sendStopLocked();
        resetTelemetryFilterLocked();
        pthread_mutex_unlock(&ffbMutex);
        return;
    }

    const auto now = sample.receivedAt;
    double dt = 1.0 / 60.0;
    if (telemetryFilterInitialized) {
        dt = std::chrono::duration<double>(now - previousTelemetryTime).count();
        dt = std::clamp(dt, 0.001, 0.100);
    }

    // Compare SCS local acceleration with d(v_local)/dt +/- (omega x v).
    // SCS angular velocity is rotations/s; convert it to radians/s here.
    // Keep both signs in the log until the SDK frame convention is validated.
    double diagnosticDeltaMs = 0.0;
    double diagnosticVelocityRate[3] = {};
    double diagnosticRotationTerm[3] = {};
    double diagnosticAccelerationPlus[3] = {};
    double diagnosticAccelerationMinus[3] = {};
    bool diagnosticMotionValid = false;
    double diagnosticHeadingDeltaMs = 0.0;
    double diagnosticHeadingRateRadS = 0.0;
    double diagnosticLocalYawRateRadS = sample.angularVelocity[1] *
        6.28318530717958647692;
    double diagnosticHeadingYawErrorRadS = 0.0;
    bool diagnosticHeadingValid = false;
    if (diagnosticMotionPreviousValid &&
        sample.senderMonotonicMs > diagnosticMotionPreviousTimeMs) {
        const uint64_t deltaMs =
            sample.senderMonotonicMs - diagnosticMotionPreviousTimeMs;
        if (deltaMs <= 250) {
            const double motionDt = static_cast<double>(deltaMs) / 1000.0;
            diagnosticDeltaMs = static_cast<double>(deltaMs);
            for (size_t i = 0; i < 3; ++i) {
                diagnosticVelocityRate[i] =
                    (sample.linearVelocity[i] - diagnosticMotionPreviousVelocity[i]) /
                    motionDt;
            }
            constexpr double kTwoPi = 6.28318530717958647692;
            const double omegaX = sample.angularVelocity[0] * kTwoPi;
            const double omegaY = sample.angularVelocity[1] * kTwoPi;
            const double omegaZ = sample.angularVelocity[2] * kTwoPi;
            const double vx = sample.linearVelocity[0];
            const double vy = sample.linearVelocity[1];
            const double vz = sample.linearVelocity[2];
            diagnosticRotationTerm[0] = omegaY * vz - omegaZ * vy;
            diagnosticRotationTerm[1] = omegaZ * vx - omegaX * vz;
            diagnosticRotationTerm[2] = omegaX * vy - omegaY * vx;
            for (size_t i = 0; i < 3; ++i) {
                diagnosticAccelerationPlus[i] =
                    diagnosticVelocityRate[i] + diagnosticRotationTerm[i];
                diagnosticAccelerationMinus[i] =
                    diagnosticVelocityRate[i] - diagnosticRotationTerm[i];
            }
            diagnosticMotionValid = true;
        }
    }
    diagnosticMotionPreviousTimeMs = sample.senderMonotonicMs;
    for (size_t i = 0; i < 3; ++i)
        diagnosticMotionPreviousVelocity[i] = sample.linearVelocity[i];
    diagnosticMotionPreviousValid = true;

    // Preserve every diagnostic-only sample for impact analysis. The game
    // telemetry cadence is low enough that transient peaks can be missed by
    // the one-second summary alone, so calculate acceleration jerk between
    // consecutive accepted samples and emit a compact per-sample record.
    double diagnosticLinearJerk[3] = {};
    double diagnosticAngularJerk[3] = {};
    double diagnosticAccelerationDtMs = 0.0;
    bool diagnosticJerkValid = false;
    if (diagnosticAccelerationPreviousValid &&
        sample.senderMonotonicMs > diagnosticAccelerationPreviousTimeMs) {
        const uint64_t deltaMs =
            sample.senderMonotonicMs - diagnosticAccelerationPreviousTimeMs;
        if (deltaMs <= 250) {
            const double accelerationDt = static_cast<double>(deltaMs) / 1000.0;
            diagnosticAccelerationDtMs = static_cast<double>(deltaMs);
            for (size_t i = 0; i < 3; ++i) {
                diagnosticLinearJerk[i] =
                    (sample.linearAcceleration[i] -
                     diagnosticAccelerationPreviousLinear[i]) / accelerationDt;
                diagnosticAngularJerk[i] =
                    (sample.angularAcceleration[i] -
                     diagnosticAccelerationPreviousAngular[i]) / accelerationDt;
            }
            diagnosticJerkValid = true;
        }
    }
    diagnosticAccelerationPreviousTimeMs = sample.senderMonotonicMs;
    for (size_t i = 0; i < 3; ++i) {
        diagnosticAccelerationPreviousLinear[i] = sample.linearAcceleration[i];
        diagnosticAccelerationPreviousAngular[i] = sample.angularAcceleration[i];
    }
    diagnosticAccelerationPreviousValid = true;

    if (diagnosticHeadingPreviousValid &&
        sample.senderMonotonicMs > diagnosticHeadingPreviousTimeMs) {
        const uint64_t deltaMs =
            sample.senderMonotonicMs - diagnosticHeadingPreviousTimeMs;
        if (deltaMs <= 250) {
            double headingDelta = sample.heading - diagnosticHeadingPrevious;
            if (headingDelta > 0.5) headingDelta -= 1.0;
            else if (headingDelta < -0.5) headingDelta += 1.0;
            diagnosticHeadingDeltaMs = static_cast<double>(deltaMs);
            diagnosticHeadingRateRadS = headingDelta *
                6.28318530717958647692 * 1000.0 /
                static_cast<double>(deltaMs);
            diagnosticHeadingYawErrorRadS =
                diagnosticHeadingRateRadS - diagnosticLocalYawRateRadS;
            diagnosticHeadingValid = true;
        }
    }
    diagnosticHeadingPreviousValid = true;
    diagnosticHeadingPreviousTimeMs = sample.senderMonotonicMs;
    diagnosticHeadingPrevious = sample.heading;

    previousTelemetryTime = now;
    if (!telemetryFilterInitialized) {
        filteredForce = 0.0;
        telemetryFilterInitialized = true;
    }

    // Use the known-good return direction from the earlier steering-based
    // model. A fixed-magnitude aligning force avoids making the wheel pull
    // harder simply because the steering angle is larger. The SCS SDK does
    // not expose tire aligning torque, so this remains a virtual steering aid.
    const double steering = std::clamp(sample.steering, -1.0, 1.0);
    double steeringRate = 0.0;
    if (steeringPreviousValid) {
        steeringRate = std::clamp(
            (steering - steeringPrevious) / dt, -3.0, 3.0);
    }
    steeringPrevious = steering;
    steeringPreviousValid = true;

    // A proportional virtual steering spring: force grows with steering
    // angle instead of switching to full magnitude after a small movement.
    // The deadband suppresses input noise; full spring travel is reached at
    // 0.22 normalized steering input.
    constexpr double kSteeringDeadband = 0.008;
    constexpr double kSteeringFullScale = 0.22;
    const double springMagnitude = std::clamp(
        (std::fabs(steering) - kSteeringDeadband) /
            (kSteeringFullScale - kSteeringDeadband),
        0.0, 1.0);
    const double springComponent =
        std::copysign(springMagnitude, steering);

    // No aligning force while stationary. Once moving, the gain rises more
    // strongly at low road speeds than the previous curve, then approaches
    // its maximum progressively.
    constexpr double kForceStartSpeed = 0.5;  // m/s
    constexpr double kFullForceSpeed = 27.0;  // m/s
    constexpr double kMaxAutoGain = 0.70;
    const double speed = std::fabs(sample.speedMps);
    const double speedFraction = std::clamp(
        (speed - kForceStartSpeed) /
            (kFullForceSpeed - kForceStartSpeed),
        0.0, 1.0);
    const double speedGain =
        kMaxAutoGain * std::pow(speedFraction, 0.55);

    // Velocity damping opposes steering motion and reduces overshoot.
    // It uses the same speed gain, so it cannot pull the wheel at rest.
    constexpr double kDampingGain = 0.22;
    constexpr double kMaxDamping = 0.30;
    const double dampingComponent = std::clamp(
        kDampingGain * steeringRate, -kMaxDamping, kMaxDamping);
    const double springTarget = std::clamp(
        -speedGain * (springComponent + dampingComponent),
        -kMaxAutoGain, kMaxAutoGain);

    // Longitudinal wheel-slip classifier runs in normal mode as well as in
    // diagnostic-only mode. Keep the reviewed straight-line gates and
    // require two consecutive candidates before generating a tactile cue.
    constexpr double kWheelSpeedPerMps = 0.3147;
    constexpr double kSlipThreshold = 0.12;
    constexpr double kExtremeSlipThreshold = 0.22;
    double maxWheelSlip = 0.0;
    size_t overspeedWheels = 0;
    size_t underspeedWheels = 0;
    size_t validSlipWheels = 0;
    double maxOverspeedSlip = 0.0;
    double maxUnderspeedSlip = 0.0;
    const double absSpeed = speed;
    for (const auto &wheel : sample.wheels) {
        if (!wheel.onGround || std::fabs(wheel.angularVelocity) < 0.05 ||
            absSpeed < 4.0 || std::fabs(sample.steering) > 0.06) continue;
        const double expectedWheelRps = kWheelSpeedPerMps * absSpeed;
        const double slip = std::fabs(wheel.angularVelocity) /
            expectedWheelRps - 1.0;
        ++validSlipWheels;
        maxWheelSlip = std::max(maxWheelSlip, std::fabs(slip));
        if (slip >= kSlipThreshold) ++overspeedWheels;
        if (slip <= -kSlipThreshold) ++underspeedWheels;
        maxOverspeedSlip = std::max(maxOverspeedSlip, slip);
        maxUnderspeedSlip = std::max(maxUnderspeedSlip, -slip);
    }
    double longitudinalSpeedRate = 0.0;
    bool longitudinalRateValid = false;
    const bool currentStraight = std::fabs(sample.steering) <= 0.06;
    if (tyreSpeedPreviousValid && tyrePreviousStraight && currentStraight &&
        sample.senderMonotonicMs > tyrePreviousTimeMs) {
        const uint64_t deltaMs = sample.senderMonotonicMs - tyrePreviousTimeMs;
        if (deltaMs >= 30 && deltaMs <= 250) {
            longitudinalSpeedRate =
                (absSpeed - tyrePreviousSpeed) * 1000.0 /
                static_cast<double>(deltaMs);
            longitudinalRateValid = true;
        }
    }
    tyreSpeedPreviousValid = true;
    tyrePreviousSpeed = absSpeed;
    tyrePreviousTimeMs = sample.senderMonotonicMs;
    tyrePreviousStraight = currentStraight;

    const bool tractionSlipCandidate = validSlipWheels >= 2 &&
        (overspeedWheels >= 2 || maxOverspeedSlip >= kExtremeSlipThreshold) &&
        longitudinalRateValid && longitudinalSpeedRate > 0.40;
    const bool brakingLockCandidate = validSlipWheels >= 2 &&
        (underspeedWheels >= 2 || maxUnderspeedSlip >= kExtremeSlipThreshold) &&
        longitudinalRateValid && longitudinalSpeedRate < -0.40;
    const char *slipClass = tractionSlipCandidate ? "traction_spin" :
        (brakingLockCandidate ? "braking_lock" : "none");

    if (tractionSlipCandidate) {
        ++tractionSlipStreak;
        brakingLockStreak = 0;
    } else if (brakingLockCandidate) {
        ++brakingLockStreak;
        tractionSlipStreak = 0;
    } else {
        tractionSlipStreak = 0;
        brakingLockStreak = 0;
    }

    constexpr double kTyreSlipCooldownSeconds = 0.32;
    const bool tyreSlipCooldownElapsed = !tyreSlipLastTriggerValid ||
        std::chrono::duration<double>(now - tyreSlipLastTrigger).count() >=
            kTyreSlipCooldownSeconds;
    if (tyreSlipFFBEnabled && !telemetryDiagnosticOnly &&
        tyreSlipCooldownElapsed &&
        (tractionSlipStreak >= 2 || brakingLockStreak >= 2)) {
        const bool traction = tractionSlipStreak >= 2;
        tyreSlipEnvelope = traction ? 0.075 : 0.090;
        tyreSlipFrequency = traction ? 28.0 : 21.0;
        tyreSlipPhase = 0.0;
        tyreSlipLastTrigger = now;
        tyreSlipLastTriggerValid = true;
        tractionSlipStreak = 0;
        brakingLockStreak = 0;
        std::fprintf(stderr,
            "FFB TYRE EVENT: class=%s speed_mps=%.3f wheel_slip_max=%.3f "
            "overspeed_wheels=%zu underspeed_wheels=%zu speed_rate_mps2=%.3f "
            "pulse=%.3f frequency_hz=%.1f\n",
            slipClass, absSpeed, maxWheelSlip, overspeedWheels,
            underspeedWheels, longitudinalSpeedRate, tyreSlipEnvelope,
            tyreSlipFrequency);
    }
    if (!tyreSlipFFBEnabled) {
        tyreSlipEnvelope = 0.0;
        tractionSlipStreak = 0;
        brakingLockStreak = 0;
    }

    // Select the strongest grounded, known surface across active wheel slots.
    // Classification uses the current session's resolved IDs, never numeric indices.
    double nextSurfaceTextureTarget = 0.0;
    bool nextSurfaceRumbleStripe = false;
    for (const auto &wheel : sample.wheels) {
        if (!wheel.onGround || wheel.substance == UINT32_MAX) continue;
        const std::string surface = substanceName(wheel.substance);
        const double amplitude = surfaceTextureAmplitude(surface);
        if (amplitude > nextSurfaceTextureTarget) {
            nextSurfaceTextureTarget = amplitude;
            nextSurfaceRumbleStripe = surface == "rumble_stripe";
        }
    }
    surfaceTextureTarget = surfaceFFBEnabled && speed >= 2.0
        ? nextSurfaceTextureTarget : 0.0;
    surfaceRumbleStripe = surfaceFFBEnabled && speed >= 2.0 && nextSurfaceRumbleStripe;
    surfaceTextureFrequency = std::clamp(24.0 + speed * 0.45, 24.0, 38.0);

    // Estimate per-wheel suspension velocity from successive protocol-v3
    // samples. Keep wheel-ground state across airborne samples so a landing
    // can produce a separate, bounded impact pulse.
    // Raise the rate threshold with road speed: small suspension motion at
    // motorway speed is common and must not be mistaken for a discrete bump.
    // A single wheel needs a strong transient; a smaller event is accepted
    // only when at least two wheel slots corroborate it in the same sample.
    const double suspensionRateThreshold =
        std::clamp(0.16 + speed * 0.010, 0.16, 0.42); // m/s
    const double suspensionCorroborationThreshold =
        suspensionRateThreshold * 0.60;
    // Classify collisions primarily from linear acceleration. Require
    // independent wheel-contact or multi-wheel suspension evidence: local
    // velocity derivatives also rise during ordinary acceleration/braking.
    // Jerk is diagnostic only because its sample-to-sample noise is high.
    constexpr double kCollisionAccelerationThreshold = 4.5; // m/s^2
    constexpr double kCollisionAccelerationRelease = 3.0;   // m/s^2
    constexpr double kCollisionCooldownSeconds = 0.45;
    constexpr double kMaxCollisionPulse = 0.42;
    const double linearAccelerationNorm = std::sqrt(
        sample.linearAcceleration[0] * sample.linearAcceleration[0] +
        sample.linearAcceleration[1] * sample.linearAcceleration[1] +
        sample.linearAcceleration[2] * sample.linearAcceleration[2]);
    double localVelocityRateNorm = 0.0;
    if (diagnosticMotionValid) {
        localVelocityRateNorm = std::sqrt(
            diagnosticVelocityRate[0] * diagnosticVelocityRate[0] +
            diagnosticVelocityRate[1] * diagnosticVelocityRate[1] +
            diagnosticVelocityRate[2] * diagnosticVelocityRate[2]);
    }

    constexpr double kSuspensionPulseDecaySeconds = 0.16;
    constexpr double kSuspensionCooldownSeconds = 0.12;
    constexpr double kMaxSuspensionPulse = 0.18;
    double suspensionPeakRate = 0.0;
    size_t suspensionWheelCount = 0;
    size_t suspensionCorroboratingWheels = 0;
    bool suspensionContactImpact = false;
    suspensionPulse *= std::exp(-dt / kSuspensionPulseDecaySeconds);

    for (size_t i = 0; i < 16; ++i) {
        const auto &wheel = sample.wheels[i];
        const bool wheelPresent =
            wheel.substance != UINT32_MAX || wheel.onGround ||
            std::fabs(wheel.suspension) > 0.00001 ||
            std::fabs(wheel.angularVelocity) > 0.0001 ||
            std::fabs(wheel.steering) > 0.0001;
        if (!wheelPresent) {
            previousWheelSuspensionValid[i] = false;
            previousWheelGroundValid[i] = false;
            continue;
        }

        if (previousWheelGroundValid[i] &&
            !previousWheelGround[i] && wheel.onGround) {
            suspensionContactImpact = true;
        }
        previousWheelGround[i] = wheel.onGround;
        previousWheelGroundValid[i] = true;

        if (!wheel.onGround) {
            previousWheelSuspensionValid[i] = false;
            continue;
        }

        ++suspensionWheelCount;
        if (previousWheelSuspensionValid[i]) {
            const double suspensionRate = std::fabs(
                (wheel.suspension - previousWheelSuspension[i]) / dt);
            suspensionPeakRate = std::max(suspensionPeakRate, suspensionRate);
            if (suspensionRate >= suspensionCorroborationThreshold)
                ++suspensionCorroboratingWheels;
        }
        previousWheelSuspension[i] = wheel.suspension;
        previousWheelSuspensionValid[i] = true;
    }

    if (!suspensionFFBEnabled) {
        suspensionPulse = 0.0;
    } else if (speed >= 1.0 &&
               (suspensionPeakRate > suspensionRateThreshold ||
                (suspensionCorroboratingWheels >= 2 &&
                 suspensionPeakRate > suspensionCorroborationThreshold) ||
                suspensionContactImpact)) {
        const bool cooldownElapsed = !suspensionLastTriggerValid ||
            std::chrono::duration<double>(now - suspensionLastTrigger).count() >=
                kSuspensionCooldownSeconds;
        if (cooldownElapsed) {
            const double rateExcess = std::max(
                0.0, suspensionPeakRate - suspensionRateThreshold);
            const double ratePulse = std::clamp(
                0.06 + rateExcess * 0.45,
                0.06, kMaxSuspensionPulse);
            // A wheel regaining ground contact is a discrete landing cue.
            // Keep it bounded and at least as strong as a small rate transient.
            const double pulseMagnitude = suspensionContactImpact
                ? std::max(ratePulse, 0.10)
                : ratePulse;
            if (pulseMagnitude > 0.0) {
                suspensionPulse =
                    suspensionPulsePolarity * pulseMagnitude;
                suspensionPulsePolarity = -suspensionPulsePolarity;
                suspensionLastTrigger = now;
                suspensionLastTriggerValid = true;
                ++diagnosticSuspensionEvents;
            }
        }
    }

    // Latch consecutive high-acceleration samples as one event, release only
    // after the signal falls, and enforce a cooldown before another impact.
    if (!collisionFFBEnabled) {
        collisionPulse = 0.0;
        collisionAboveThreshold = false;
    } else {
        if (linearAccelerationNorm < kCollisionAccelerationRelease)
            collisionAboveThreshold = false;
        const bool corroborated =
            suspensionContactImpact ||
            (suspensionCorroboratingWheels >= 2 &&
             suspensionPeakRate >= 0.22);
        const bool cooldownElapsed = !collisionLastTriggerValid ||
            std::chrono::duration<double>(now - collisionLastTrigger).count() >=
                kCollisionCooldownSeconds;
        if (!collisionAboveThreshold && cooldownElapsed &&
            linearAccelerationNorm >= kCollisionAccelerationThreshold &&
            corroborated) {
            const double severity = std::clamp(
                (linearAccelerationNorm - kCollisionAccelerationThreshold) / 20.0,
                0.0, 1.0);
            // Give confirmed impacts a clearly perceptible transient on the
            // DFGT. This envelope is added after the steering slew limiter.
            collisionPulse = collisionPulsePolarity * std::clamp(
                0.22 + severity * 0.20, 0.22, kMaxCollisionPulse);
            collisionPulsePolarity = -collisionPulsePolarity;
            collisionAboveThreshold = true;
            collisionLastTrigger = now;
            collisionLastTriggerValid = true;
            std::fprintf(stderr,
                "FFB COLLISION EVENT: accel=%.3f m/s^2 velocity_rate=%.3f m/s^2 "
                "suspension_peak=%.3f m/s corroborating_wheels=%zu contact=%d "
                "pulse=%.3f severity=%.3f\\n",
                linearAccelerationNorm, localVelocityRateNorm,
                suspensionPeakRate, suspensionCorroboratingWheels,
                suspensionContactImpact ? 1 : 0, collisionPulse, severity);
        }
    }

    // Filter the proven steering spring exactly as before. Add the separate
    // suspension and collision envelopes after that slew limiter so short
    // impacts are not smoothed away by the centering channel. All effects
    // still share one global cap.
    double springTargetLimited = springTarget;
    if (std::fabs(springTargetLimited) < 0.006)
        springTargetLimited = 0.0;
    const double maxStep = 3.2 * dt; // 3.2 normalized units per second.
    filteredForce += std::clamp(
        springTargetLimited - filteredForce, -maxStep, maxStep);

    const double suspensionOutput =
        suspensionFFBEnabled ? suspensionPulse : 0.0;
    double target = std::clamp(
        filteredForce + suspensionOutput +
            (collisionFFBEnabled ? collisionPulse : 0.0),
        -kMaxAutoGain, kMaxAutoGain);
    if (std::fabs(target) < 0.006) target = 0.0;

    // Use the full signed DFGT force range for automatic output.
    const int force = std::clamp(
        static_cast<int>(std::lround(target * kMaxAutoForce)),
        -kMaxAutoForce, kMaxAutoForce);

    ++diagnosticSamples;
    if (force == 0) ++diagnosticZeroSamples;

    // HID reports are emitted by the independent 100 Hz output worker.
    // Telemetry callbacks update only the spring, suspension and surface targets.
    IOReturn result = kIOReturnSuccess;
    diagnosticLastResult = result;

    if (telemetryDiagnosticOnly) {
        const double linearAccelerationNorm = std::sqrt(
            sample.linearAcceleration[0] * sample.linearAcceleration[0] +
            sample.linearAcceleration[1] * sample.linearAcceleration[1] +
            sample.linearAcceleration[2] * sample.linearAcceleration[2]);
        const double angularAccelerationNorm = std::sqrt(
            sample.angularAcceleration[0] * sample.angularAcceleration[0] +
            sample.angularAcceleration[1] * sample.angularAcceleration[1] +
            sample.angularAcceleration[2] * sample.angularAcceleration[2]);
        const double linearJerkNorm = std::sqrt(
            diagnosticLinearJerk[0] * diagnosticLinearJerk[0] +
            diagnosticLinearJerk[1] * diagnosticLinearJerk[1] +
            diagnosticLinearJerk[2] * diagnosticLinearJerk[2]);
        const double angularJerkNorm = std::sqrt(
            diagnosticAngularJerk[0] * diagnosticAngularJerk[0] +
            diagnosticAngularJerk[1] * diagnosticAngularJerk[1] +
            diagnosticAngularJerk[2] * diagnosticAngularJerk[2]);
        fprintf(stderr,
                "FFB COLLISION SAMPLE: seq=%u speed_mps=%.3f "
                "sample_dt_ms=%.1f jerk_valid=%d "
                "velocity_mps=(%.3f,%.3f,%.3f) "
                "angular_velocity_rps=(%.4f,%.4f,%.4f) "
                "accel_mps2=(%.3f,%.3f,%.3f) accel_norm_mps2=%.3f "
                "angular_accel_rps2=(%.4f,%.4f,%.4f) angular_accel_norm_rps2=%.4f "
                "linear_jerk_mps3=(%.3f,%.3f,%.3f) linear_jerk_norm_mps3=%.3f "
                "angular_jerk_rps3=(%.4f,%.4f,%.4f) angular_jerk_norm_rps3=%.4f "
                "dv_local_dt_mps2=(%.3f,%.3f,%.3f) motion_dt_ms=%.1f "
                "suspension_peak_rate_mps=%.3f suspension_wheels=%zu "
                "suspension_corroborating_wheels=%zu suspension_contact=%d\n",
                sample.sequence, sample.speedMps, diagnosticAccelerationDtMs,
                diagnosticJerkValid ? 1 : 0,
                sample.linearVelocity[0], sample.linearVelocity[1],
                sample.linearVelocity[2],
                sample.angularVelocity[0], sample.angularVelocity[1],
                sample.angularVelocity[2],
                sample.linearAcceleration[0], sample.linearAcceleration[1],
                sample.linearAcceleration[2], linearAccelerationNorm,
                sample.angularAcceleration[0], sample.angularAcceleration[1],
                sample.angularAcceleration[2], angularAccelerationNorm,
                diagnosticLinearJerk[0], diagnosticLinearJerk[1],
                diagnosticLinearJerk[2], linearJerkNorm,
                diagnosticAngularJerk[0], diagnosticAngularJerk[1],
                diagnosticAngularJerk[2], angularJerkNorm,
                diagnosticVelocityRate[0], diagnosticVelocityRate[1],
                diagnosticVelocityRate[2], diagnosticDeltaMs,
                suspensionPeakRate, suspensionWheelCount,
                suspensionCorroboratingWheels,
                suspensionContactImpact ? 1 : 0);

        // Estimate cornering response against the empirical asphalt baseline.
        // Wheel steering is a validity check; axle order is not assumed.
        constexpr double kTwoPi = 6.28318530717958647692;
        double frontSteerMagnitudes[2] = {};
        size_t groundedSteeringWheels = 0;
        for (const auto &wheel : sample.wheels) {
            if (!wheel.onGround) continue;
            const double value = std::fabs(wheel.steering);
            if (value > 0.0005) {
                ++groundedSteeringWheels;
                if (value > frontSteerMagnitudes[0]) {
                    frontSteerMagnitudes[1] = frontSteerMagnitudes[0];
                    frontSteerMagnitudes[0] = value;
                } else if (value > frontSteerMagnitudes[1]) {
                    frontSteerMagnitudes[1] = value;
                }
            }
        }
        const double measuredWheelSteerRad =
            0.5 * (frontSteerMagnitudes[0] + frontSteerMagnitudes[1]) * kTwoPi;

        // Median asphalt response proxy measured in the two calibration drives.
        // This is a relative response indicator, not measured tyre force.
        const double referenceSpeed[] = {3.0, 7.5, 12.5, 17.5, 22.5};
        const double referenceResponse[] = {0.1810, 0.1654, 0.1577, 0.1470, 0.1368};
        double expectedResponse = referenceResponse[0];
        if (absSpeed >= referenceSpeed[4]) {
            expectedResponse = referenceResponse[4];
        } else if (absSpeed > referenceSpeed[0]) {
            for (size_t i = 1; i < 5; ++i) {
                if (absSpeed <= referenceSpeed[i]) {
                    const double fraction =
                        (absSpeed - referenceSpeed[i - 1]) /
                        (referenceSpeed[i] - referenceSpeed[i - 1]);
                    expectedResponse = referenceResponse[i - 1] +
                        fraction * (referenceResponse[i] - referenceResponse[i - 1]);
                    break;
                }
            }
        }
        const double measuredResponse =
            absSpeed > 3.0 && std::fabs(sample.steering) > 0.04
                ? std::fabs(diagnosticLocalYawRateRadS) /
                    (absSpeed * std::fabs(sample.steering))
                : 0.0;
        const bool corneringSignalValid =
            absSpeed > 3.0 && std::fabs(sample.steering) > 0.06 &&
            measuredWheelSteerRad > 0.002 && groundedSteeringWheels >= 2 &&
            diagnosticDeltaMs >= 30.0 && diagnosticDeltaMs <= 150.0;
        const double understeerRatio = corneringSignalValid
            ? measuredResponse / std::max(expectedResponse, 0.001) : 0.0;
        if (corneringSignalValid && understeerRatio < 0.65) {
            ++understeerCandidateSamples;
            if (understeerCandidateSamples >= 3) understeerDetected = true;
        } else if (!corneringSignalValid || understeerRatio > 0.78) {
            understeerCandidateSamples = 0;
            understeerDetected = false;
        }

        fprintf(stderr,
                "FFB TYRE DETECTOR: seq=%u speed_mps=%.3f "
                "corner_valid=%d wheel_steer_rad=%.5f yaw_response=%.5f "
                "yaw_reference=%.5f understeer_ratio=%.3f "
                "understeer=%d understeer_streak=%u "
                "slip_class=%s wheel_slip_max=%.3f "
                "overspeed_wheels=%zu underspeed_wheels=%zu "
                "slip_wheels=%zu speed_rate_mps2=%.3f speed_rate_valid=%d\n",
                sample.sequence, absSpeed, corneringSignalValid ? 1 : 0,
                measuredWheelSteerRad, measuredResponse, expectedResponse,
                understeerRatio, understeerDetected ? 1 : 0,
                understeerCandidateSamples, slipClass, maxWheelSlip,
                overspeedWheels, underspeedWheels, validSlipWheels,
                longitudinalSpeedRate, longitudinalRateValid ? 1 : 0);

        // Keep the raw sample beside each estimate so the classifier can be audited.
        fprintf(stderr,
                "FFB TYRE SAMPLE: seq=%u dt_ms=%.1f speed_mps=%.3f "
                "steer_in=%.5f yaw_rate_rad_s=%.5f "
                "yaw_rate_rps=%.5f wheels=",
                sample.sequence, diagnosticDeltaMs, sample.speedMps,
                sample.steering, diagnosticLocalYawRateRadS,
                sample.angularVelocity[1]);
        for (size_t i = 0; i < 16; ++i) {
            const auto &wheel = sample.wheels[i];
            fprintf(stderr,
                    "%sw%02zu{ground=%u,steer_rot=%.5f,omega_rps=%.5f}",
                    i == 0 ? "" : ";", i, wheel.onGround ? 1U : 0U,
                    wheel.steering, wheel.angularVelocity);
        }
        fprintf(stderr, "\n");
    }

    const auto diagnosticNow = std::chrono::steady_clock::now();
    if (diagnosticWindowStart == std::chrono::steady_clock::time_point{})
        diagnosticWindowStart = diagnosticNow;
    if (std::chrono::duration<double>(diagnosticNow - diagnosticWindowStart).count() >= 1.0) {
        fprintf(stderr,
                "FFB AUTO DIAG: output_mode=%s speedometer_mps=%.2f "
                "linear_velocity_local_mps=(%.3f,%.3f,%.3f) "
                "angular_velocity_local_rps=(%.4f,%.4f,%.4f) "
                "linear_acceleration_local_mps2=(%.3f,%.3f,%.3f) "
                "angular_acceleration_local_rps2=(%.4f,%.4f,%.4f) "
                "yaw_rate_y_rad_s=%.4f "
                "world_heading=%.7f world_pitch=%.7f world_roll=%.7f "
                "heading_dt_ms=%.1f heading_valid=%d "
                "heading_rate_rad_s=%.5f local_yaw_rate_rad_s=%.5f "
                "heading_yaw_error_rad_s=%.5f "
                "motion_dt_ms=%.1f motion_valid=%d "
                "dv_local_dt_mps2=(%.3f,%.3f,%.3f) "
                "omega_cross_v_mps2=(%.3f,%.3f,%.3f) "
                "accel_recon_plus_mps2=(%.3f,%.3f,%.3f) "
                "accel_recon_minus_mps2=(%.3f,%.3f,%.3f) "
                "accel_scs_mps2=(%.3f,%.3f,%.3f) "
                "steer_in=%.4f steer_rate_per_s=%.4f speed_gain=%.4f "
                "spring_component=%.4f damping_component=%.4f "
                "spring_target_norm=%.4f suspension_enabled=%d suspension_wheels=%zu "
                "collision_enabled=%d collision_pulse_norm=%.4f collision_accel_norm_mps2=%.3f "
                "tyre_slip_enabled=%d tyre_slip_pulse_norm=%.4f tyre_slip_hz=%.1f "
                "surface_enabled=%d surface_target_norm=%.4f surface_hz=%.1f surface_rumble=%d "
                "suspension_peak_rate_mps=%.3f suspension_rate_threshold_mps=%.3f "
                "suspension_corroborating_wheels=%zu suspension_contact=%d "
                "suspension_pulse_norm=%.4f suspension_events=%llu "
                "target_norm=%.4f force_filt_norm=%.4f force_cmd_127=%d "
                "samples=%llu zero=%llu reports=%llu reports_ok=%llu neutral=%llu "
                "last_result=%08x\n",
                telemetryDiagnosticOnly ? "diagnostic-only" : "force-feedback",
                sample.speedMps,
                sample.linearVelocity[0], sample.linearVelocity[1],
                sample.linearVelocity[2],
                sample.angularVelocity[0], sample.angularVelocity[1],
                sample.angularVelocity[2],
                sample.linearAcceleration[0], sample.linearAcceleration[1],
                sample.linearAcceleration[2],
                sample.angularAcceleration[0], sample.angularAcceleration[1],
                sample.angularAcceleration[2],
                sample.angularVelocity[1] * (2.0 * 3.14159265358979323846),
                sample.heading, sample.pitch, sample.roll,
                diagnosticHeadingDeltaMs, diagnosticHeadingValid ? 1 : 0,
                diagnosticHeadingRateRadS, diagnosticLocalYawRateRadS,
                diagnosticHeadingYawErrorRadS,
                diagnosticDeltaMs, diagnosticMotionValid ? 1 : 0,
                diagnosticVelocityRate[0], diagnosticVelocityRate[1],
                diagnosticVelocityRate[2],
                diagnosticRotationTerm[0], diagnosticRotationTerm[1],
                diagnosticRotationTerm[2],
                diagnosticAccelerationPlus[0], diagnosticAccelerationPlus[1],
                diagnosticAccelerationPlus[2],
                diagnosticAccelerationMinus[0], diagnosticAccelerationMinus[1],
                diagnosticAccelerationMinus[2],
                sample.linearAcceleration[0], sample.linearAcceleration[1],
                sample.linearAcceleration[2],
                sample.steering, steeringRate, speedGain,
                springComponent, dampingComponent,
                springTarget, suspensionFFBEnabled ? 1 : 0,
                suspensionWheelCount,
                collisionFFBEnabled ? 1 : 0, collisionPulse,
                linearAccelerationNorm,
                tyreSlipFFBEnabled ? 1 : 0, tyreSlipEnvelope,
                tyreSlipFrequency,
                surfaceFFBEnabled ? 1 : 0, surfaceTextureTarget,
                surfaceTextureFrequency, surfaceRumbleStripe ? 1 : 0,
                suspensionPeakRate,
                suspensionRateThreshold, suspensionCorroboratingWheels,
                suspensionContactImpact ? 1 : 0, suspensionPulse,
                static_cast<unsigned long long>(diagnosticSuspensionEvents),
                target, filteredForce, force,
                static_cast<unsigned long long>(diagnosticSamples),
                static_cast<unsigned long long>(diagnosticZeroSamples),
                static_cast<unsigned long long>(telemetryOutputReports),
                static_cast<unsigned long long>(telemetryOutputSuccesses),
                static_cast<unsigned long long>(telemetryNeutralReports),
                static_cast<unsigned int>(diagnosticLastResult));
        diagnosticSamples = diagnosticZeroSamples = 0;
        telemetryOutputReports = telemetryOutputSuccesses = 0;
        telemetryNeutralReports = 0;
        diagnosticSuspensionEvents = 0;
        diagnosticLastResult = kIOReturnSuccess;
        diagnosticWindowStart = diagnosticNow;

        // Log all indexed wheel channels without assuming their physical axle order.
        // SCS reports wheel steering in rotations and wheel angular velocity in rotations/s.
        fprintf(stderr, "FFB WHEEL DIAG:");
        for (size_t i = 0; i < 16; ++i) {
            const auto &wheel = sample.wheels[i];
            const std::string surface = substanceName(wheel.substance);
            fprintf(stderr,
                    " w%02zu{steer=%.5frot/%.1fdeg,omega=%.5frps/%.1frpm,"
                    "ground=%u,susp=%.4fm,substance=%u:%s}",
                    i, wheel.steering, wheel.steering * 360.0,
                    wheel.angularVelocity, wheel.angularVelocity * 60.0,
                    wheel.onGround ? 1U : 0U, wheel.suspension,
                    static_cast<unsigned int>(wheel.substance),
                    surface.empty() ? "unknown" : surface.c_str());
        }
        fprintf(stderr, "\n");
    }
    pthread_mutex_unlock(&ffbMutex);
}

static void *telemetryOutputMain(void *)
{
    using clock = std::chrono::steady_clock;
    auto previousTick = clock::now();

    for (;;) {
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
        const auto now = clock::now();
        double dt = std::chrono::duration<double>(now - previousTick).count();
        previousTick = now;
        dt = std::clamp(dt, 0.001, 0.050);

        pthread_mutex_lock(&telemetryMutex);
        const bool fresh = telemetrySampleValid &&
            std::chrono::duration_cast<std::chrono::milliseconds>(
                now - lastTelemetryAccepted).count() <= kTelemetryTimeoutMs;
        pthread_mutex_unlock(&telemetryMutex);

        pthread_mutex_lock(&ffbMutex);
        if (!telemetryFFBEnabled || telemetryDiagnosticOnly || !fresh) {
            if (telemetryOutputActive) {
                const IOReturn stopResult = neutralizeTelemetryEffectLocked();
                if (stopResult != kIOReturnSuccess) (void)sendStopLocked();
            }
            surfaceTextureEnvelope = 0.0;
            surfaceTextureOutput = 0.0;
            tyreSlipEnvelope = 0.0;
            tyreSlipPhase = 0.0;
            pthread_mutex_unlock(&ffbMutex);
            continue;
        }

        const double tau = surfaceTextureTarget > surfaceTextureEnvelope
            ? 0.035 : 0.120;
        const double alpha = 1.0 - std::exp(-dt / tau);
        surfaceTextureEnvelope +=
            (surfaceTextureTarget - surfaceTextureEnvelope) * alpha;

        double texture = 0.0;
        if (surfaceFFBEnabled && surfaceTextureEnvelope > 0.0001) {
            constexpr double kTwoPi = 6.28318530717958647692;
            surfaceTexturePhase += kTwoPi * surfaceTextureFrequency * dt;
            if (surfaceTexturePhase >= kTwoPi)
                surfaceTexturePhase = std::fmod(surfaceTexturePhase, kTwoPi);
            double modulation = 1.0;
            if (surfaceRumbleStripe) {
                modulation = 0.55 + 0.45 * std::sin(
                    surfaceTexturePhase * (6.0 / surfaceTextureFrequency));
            }
            texture = surfaceTextureEnvelope * modulation *
                std::sin(surfaceTexturePhase);
        } else {
            surfaceTexturePhase = 0.0;
        }
        surfaceTextureOutput = texture;

        // Synthesize the tactile carrier at 100 Hz, independently of the
        // slower game telemetry cadence. The envelope is retriggered only
        // after two consecutive classifier candidates and decays between them.
        double tyreSlipOutput = 0.0;
        if (tyreSlipFFBEnabled && tyreSlipEnvelope > 0.001) {
            constexpr double kTwoPi = 6.28318530717958647692;
            tyreSlipEnvelope *= std::exp(-dt / 0.22);
            tyreSlipPhase += kTwoPi * tyreSlipFrequency * dt;
            if (tyreSlipPhase >= kTwoPi)
                tyreSlipPhase = std::fmod(tyreSlipPhase, kTwoPi);
            tyreSlipOutput = tyreSlipEnvelope * std::sin(tyreSlipPhase);
            if (tyreSlipEnvelope < 0.001) {
                tyreSlipEnvelope = 0.0;
                tyreSlipPhase = 0.0;
            }
        } else {
            tyreSlipEnvelope = 0.0;
            tyreSlipPhase = 0.0;
        }

        constexpr double kMaxAutoGain = 0.70;
        collisionPulse *= std::exp(-dt / 0.20);
        if (std::fabs(collisionPulse) < 0.001) collisionPulse = 0.0;
        const double target = std::clamp(
            filteredForce + (suspensionFFBEnabled ? suspensionPulse : 0.0) +
                (collisionFFBEnabled ? collisionPulse : 0.0) +
                surfaceTextureOutput + tyreSlipOutput,
            -kMaxAutoGain, kMaxAutoGain);
        const int force = std::clamp(
            static_cast<int>(std::lround(target * kMaxAutoForce)),
            -kMaxAutoForce, kMaxAutoForce);

        IOReturn result = kIOReturnSuccess;
        if (force == 0) {
            if (telemetryOutputActive) {
                ++telemetryNeutralReports;
                result = neutralizeTelemetryEffectLocked();
            }
        } else {
            if (!IsNativeDFGTAvailable()) {
                result = kIOReturnNoDevice;
            } else if (!ffbSessionOpen) {
                result = OpenNativeDFGTDeviceShared();
                if (result == kIOReturnSuccess) ffbSessionOpen = true;
            }
            if (result == kIOReturnSuccess) {
                const UInt8 report[7] = {
                    0x11, 0x08, static_cast<UInt8>(0x80 + force), 0x80, 0, 0, 0
                };
                ++telemetryOutputReports;
                result = SendNativeDFGTOutputReport(report, 7);
                if (result == kIOReturnSuccess) {
                    ++telemetryOutputSuccesses;
                    ffbActive = telemetryOutputActive = true;
                }
            }
        }

        if (result != kIOReturnSuccess) {
            fprintf(stderr,
                    "FFB IPC: automatic output worker failed (%08x); disabling.\n",
                    static_cast<unsigned int>(result));
            (void)sendStopLocked();
            telemetryFFBEnabled = false;
            resetTelemetryFilterLocked();
        }
        pthread_mutex_unlock(&ffbMutex);
    }
    return nullptr;
}

static void *watchdogMain(void *)
{
    for (;;) {
        sleep(1);
        pthread_mutex_lock(&ffbMutex);
        if (ffbSessionOpen && ffbActive && !telemetryOutputActive &&
            time(nullptr) - lastForceTime >= kWatchdogSeconds) {
            (void)sendStopLocked();
        }
        pthread_mutex_unlock(&ffbMutex);
    }
    return nullptr;
}

static bool parseForce(const char *request, int *force)
{
    if (strncmp(request, "FORCE ", 6) != 0) return false;

    char *end = nullptr;
    errno = 0;
    long value = strtol(request + 6, &end, 10);
    if (errno != 0 || end == request + 6 || *end != '\0' ||
        value < -kMaxForce || value > kMaxForce) {
        return false;
    }

    *force = static_cast<int>(value);
    return true;
}

static void handleForce(int fd, int force)
{
    pthread_mutex_lock(&ffbMutex);
    telemetryFFBEnabled = false;
    resetTelemetryFilterLocked();

    if (telemetryDiagnosticOnly) {
        pthread_mutex_unlock(&ffbMutex);
        replyLine(fd, "ERROR diagnostic_only_mode\n");
    } else if (!IsNativeDFGTAvailable()) {
        replyLine(fd, "ERROR no_device\n");
    } else if (force == 0) {
        IOReturn stopResult = sendStopLocked();
        char response[96];
        snprintf(response, sizeof(response),
                 "FORCE neutral stop_result=%08x\n",
                 static_cast<unsigned int>(stopResult));
        replyLine(fd, response);
    } else {
        IOReturn result = kIOReturnSuccess;

        if (!ffbSessionOpen) {
            result = OpenNativeDFGTDeviceShared();
            if (result == kIOReturnSuccess) ffbSessionOpen = true;
        }

        if (result == kIOReturnSuccess) {
            const UInt8 report[7] = {
                0x11, 0x08, static_cast<UInt8>(0x80 + force), 0x80, 0, 0, 0
            };
            result = SendNativeDFGTOutputReport(report, 7);
        }

        if (result == kIOReturnSuccess) {
            ffbActive = true;
            lastForceTime = time(nullptr);
            char response[96];
            snprintf(response, sizeof(response),
                     "FORCE accepted value=%d limit=%d\n", force, kMaxForce);
            replyLine(fd, response);
        } else {
            (void)sendStopLocked();
            char response[96];
            snprintf(response, sizeof(response),
                     "ERROR force_io_result=%08x\n",
                     static_cast<unsigned int>(result));
            replyLine(fd, response);
        }
    }

    pthread_mutex_unlock(&ffbMutex);
}

static void handleStop(int fd)
{
    if (telemetryDiagnosticOnly) {
        replyLine(fd, "STOP result=diagnostic_only\n");
        return;
    }
    pthread_mutex_lock(&ffbMutex);
    telemetryFFBEnabled = false;
    resetTelemetryFilterLocked();
    IOReturn result = sendStopLocked();
    pthread_mutex_unlock(&ffbMutex);

    char response[96];
    snprintf(response, sizeof(response), "STOP result=%08x\n",
             static_cast<unsigned int>(result));
    replyLine(fd, response);
}

static void stopAtExit()
{
    if (telemetryDiagnosticOnly) return;
    pthread_mutex_lock(&ffbMutex);
    (void)sendStopLocked();
    pthread_mutex_unlock(&ffbMutex);
}

static bool prepareSocketPath()
{
    const char *home = getenv("HOME");
    if (!home || !*home) return false;

    std::string dir = std::string(home) +
        "/Library/Application Support/FreeTheWheel";

    if (mkdir(dir.c_str(), 0700) != 0 && errno != EEXIST) return false;

    struct stat st;
    if (stat(dir.c_str(), &st) != 0 || !S_ISDIR(st.st_mode) ||
        st.st_uid != getuid()) {
        return false;
    }

    if (chmod(dir.c_str(), 0700) != 0) return false;

    socketPath = dir + "/ffb.sock";
    return socketPath.size() < sizeof(((sockaddr_un *)0)->sun_path);
}

static void replyLine(int fd, const char *line)
{
    if (fd < 0 || !line) return;

    const size_t length = strlen(line);
    size_t sent = 0;

    while (sent < length) {
        ssize_t n = send(fd, line + sent, length - sent, 0);
        if (n > 0) {
            sent += static_cast<size_t>(n);
        } else if (n < 0 && errno == EINTR) {
            continue;
        } else {
            break;
        }
    }
}

static bool parseUnsigned(const char *text, uint64_t maxValue, uint64_t *value)
{
    if (!text || !*text || *text < '0' || *text > '9') return false;

    errno = 0;
    char *end = nullptr;
    unsigned long long parsed = strtoull(text, &end, 10);

    if (errno != 0 || end == text || *end != '\0' ||
        parsed > maxValue) {
        return false;
    }

    *value = static_cast<uint64_t>(parsed);
    return true;
}

static bool parseFiniteDouble(const char *text, double minValue,
                              double maxValue, double *value)
{
    if (!text || !*text) return false;

    errno = 0;
    char *end = nullptr;
    double parsed = strtod(text, &end);

    if (errno != 0 || end == text || *end != '\0' ||
        !std::isfinite(parsed) || parsed < minValue || parsed > maxValue) {
        return false;
    }

    *value = parsed;
    return true;
}

static std::vector<std::string> splitFields(const char *line)
{
    std::vector<std::string> fields;
    const char *p = line;

    while (*p) {
        while (*p == ' ' || *p == '\t') ++p;
        if (!*p) break;

        const char *start = p;
        while (*p && *p != ' ' && *p != '\t') ++p;
        fields.emplace_back(start, static_cast<size_t>(p - start));
    }

    return fields;
}


struct PendingSubstanceCatalog {
    bool active = false;
    size_t entries = 0;
    std::vector<std::pair<uint32_t, std::string>> values;
};

// 0 = unrelated record, 1 = accepted catalog record, -1 = malformed record.
static int processSubstanceCatalogRecord(
    const char *line, PendingSubstanceCatalog *pending)
{
    if (!line || !pending) return -1;
    const auto fields = splitFields(line);
    if (fields.empty() ||
        (fields[0] != "SUBSTANCES" && fields[0] != "SUBSTANCE")) return 0;

    if (fields.size() == 3 && fields[0] == "SUBSTANCES" &&
        fields[1] == "3" && fields[2] == "BEGIN") {
        pending->active = true;
        pending->entries = 0;
        pending->values.clear();
        return 1;
    }

    if (fields.size() == 4 && fields[0] == "SUBSTANCE" &&
        fields[1] == "3" && pending->active) {
        uint64_t index = 0;
        if (pending->values.size() >= 4096 ||
            !parseUnsigned(fields[2].c_str(), 4095, &index) ||
            fields[3].empty() || fields[3].size() > 256 ||
            (fields[3].size() % 2) != 0) return -1;

        std::string decoded;
        decoded.reserve(fields[3].size() / 2);
        auto hexValue = [](char ch) -> int {
            if (ch >= '0' && ch <= '9') return ch - '0';
            if (ch >= 'A' && ch <= 'F') return ch - 'A' + 10;
            if (ch >= 'a' && ch <= 'f') return ch - 'a' + 10;
            return -1;
        };
        for (size_t i = 0; i < fields[3].size(); i += 2) {
            const int high = hexValue(fields[3][i]);
            const int low = hexValue(fields[3][i + 1]);
            if (high < 0 || low < 0) return -1;
            const unsigned char value =
                static_cast<unsigned char>((high << 4) | low);
            if (value < 0x21 || value == 0x7f) return -1;
            decoded.push_back(static_cast<char>(value));
        }
        for (const auto &entry : pending->values) {
            if (entry.first == static_cast<uint32_t>(index)) return -1;
        }
        pending->values.emplace_back(static_cast<uint32_t>(index),
                                     std::move(decoded));
        ++pending->entries;
        return 1;
    }

    if (fields.size() == 4 && fields[0] == "SUBSTANCES" &&
        fields[1] == "3" && fields[2] == "END" && pending->active) {
        uint64_t declared = 0;
        if (!parseUnsigned(fields[3].c_str(), 4096, &declared) ||
            declared != pending->entries) return -1;

        uint32_t maxIndex = 0;
        for (const auto &entry : pending->values)
            maxIndex = std::max(maxIndex, entry.first);
        std::vector<std::string> committed = pending->values.empty()
            ? std::vector<std::string>{}
            : std::vector<std::string>(static_cast<size_t>(maxIndex) + 1);
        for (const auto &entry : pending->values)
            committed[entry.first] = entry.second;

        pthread_mutex_lock(&telemetryMutex);
        substanceCatalog = std::move(committed);
        pthread_mutex_unlock(&telemetryMutex);

        fprintf(stderr,
                "FFB IPC: committed dynamic substances catalog (%zu entries, max index %u).\n",
                pending->entries, maxIndex);
        pending->active = false;
        pending->entries = 0;
        pending->values.clear();
        return 1;
    }

    return -1;
}

static std::string substanceName(uint32_t index)
{
    pthread_mutex_lock(&telemetryMutex);
    std::string name = index < substanceCatalog.size()
        ? substanceCatalog[index] : std::string{};
    pthread_mutex_unlock(&telemetryMutex);
    return name;
}

static bool parseHello(const char *line, const char **game)
{
    const auto fields = splitFields(line);
    if (fields.size() != 4 || fields[0] != "HELLO" ||
        fields[1] != "FTW_TELEMETRY" || fields[2] != "3") {
        return false;
    }

    if (fields[3] == "ETS2") {
        *game = "ETS2";
        return true;
    }
    if (fields[3] == "ATS") {
        *game = "ATS";
        return true;
    }
    return false;
}

static bool parseTelemetry(const char *line, TelemetrySample *sample)
{
    constexpr size_t kWheelCount = 16;
    constexpr size_t kExpectedFields = 22 + kWheelCount * 5 + 1;
    const auto fields = splitFields(line);
    if (fields.size() != kExpectedFields || fields[0] != "T" ||
        fields[1] != "3") return false;

    uint64_t sequence = 0, senderTime = 0;
    if (!parseUnsigned(fields[2].c_str(), UINT32_MAX, &sequence) ||
        !parseUnsigned(fields[3].c_str(), UINT64_MAX, &senderTime) ||
        !parseFiniteDouble(fields[4].c_str(), -100.0, 100.0, &sample->speedMps) ||
        !parseFiniteDouble(fields[5].c_str(), -1.0, 1.0, &sample->steering) ||
        !parseFiniteDouble(fields[6].c_str(), 0.0, 20000.0, &sample->rpm))
        return false;

    size_t cursor = 7;
    for (double &v : sample->linearVelocity) {
        if (!parseFiniteDouble(fields[cursor++].c_str(), -1000.0, 1000.0, &v))
            return false;
    }
    for (double &v : sample->angularVelocity) {
        if (!parseFiniteDouble(fields[cursor++].c_str(), -1000.0, 1000.0, &v))
            return false;
    }
    for (double &v : sample->linearAcceleration) {
        if (!parseFiniteDouble(fields[cursor++].c_str(), -1000.0, 1000.0, &v))
            return false;
    }
    for (double &v : sample->angularAcceleration) {
        if (!parseFiniteDouble(fields[cursor++].c_str(), -1000.0, 1000.0, &v))
            return false;
    }
    if (!parseFiniteDouble(fields[cursor++].c_str(), 0.0, 1.0, &sample->heading) ||
        !parseFiniteDouble(fields[cursor++].c_str(), -0.25, 0.25, &sample->pitch) ||
        !parseFiniteDouble(fields[cursor++].c_str(), -0.5, 0.5, &sample->roll))
        return false;

    for (auto &wheel : sample->wheels) {
        uint64_t onGround = 0, substance = 0;
        if (!parseFiniteDouble(fields[cursor++].c_str(), -10.0, 10.0,
                               &wheel.suspension) ||
            !parseUnsigned(fields[cursor++].c_str(), 1, &onGround) ||
            !parseUnsigned(fields[cursor++].c_str(), UINT32_MAX, &substance) ||
            !parseFiniteDouble(fields[cursor++].c_str(), -1000.0, 1000.0,
                               &wheel.angularVelocity) ||
            !parseFiniteDouble(fields[cursor++].c_str(), -1.0, 1.0,
                               &wheel.steering))
            return false;
        wheel.onGround = onGround != 0;
        wheel.substance = static_cast<uint32_t>(substance);
    }

    const std::string &state = fields[cursor];
    if (state != "DRIVING" && state != "PAUSED" && state != "STOPPED")
        return false;

    sample->sequence = static_cast<uint32_t>(sequence);
    sample->senderMonotonicMs = senderTime;
    sample->driving = state == "DRIVING";
    sample->receivedAt = std::chrono::steady_clock::now();
    return true;
}

static bool isCurrentTelemetryClient(int fd)
{
    pthread_mutex_lock(&telemetryMutex);
    const bool current = telemetryClientFD == fd;
    pthread_mutex_unlock(&telemetryMutex);
    return current;
}

static IOReturn stopTelemetryOutput()
{
    if (telemetryDiagnosticOnly) return kIOReturnSuccess;
    pthread_mutex_lock(&ffbMutex);
    IOReturn result = sendStopLocked();
    pthread_mutex_unlock(&ffbMutex);
    return result;
}

static void endTelemetrySession(int fd)
{
    bool wasCurrent = false;

    pthread_mutex_lock(&telemetryMutex);
    if (telemetryClientFD == fd) {
        telemetryClientFD = -1;
        telemetrySampleValid = false;
        telemetrySequenceValid = false;
        wasCurrent = true;
    }
    pthread_mutex_unlock(&telemetryMutex);

    if (wasCurrent) {
        fprintf(stderr, "FFB IPC: telemetry session ended; output neutralized.\n");
        stopTelemetryOutput();
    }
}

static bool acceptTelemetrySample(int fd, const char *line)
{
    TelemetrySample sample;
    if (!parseTelemetry(line, &sample)) return false;

    pthread_mutex_lock(&telemetryMutex);

    if (telemetryClientFD != fd) {
        pthread_mutex_unlock(&telemetryMutex);
        return false;
    }

    if (telemetrySequenceValid) {
        const uint32_t delta = sample.sequence - lastTelemetrySequence;
        if (delta == 0 || delta >= 0x80000000U) {
            pthread_mutex_unlock(&telemetryMutex);
            return false;
        }
    }

    const auto now = std::chrono::steady_clock::now();
    if (sample.driving && telemetrySampleValid) {
        const auto elapsed =
            std::chrono::duration_cast<std::chrono::microseconds>(
                now - lastTelemetryAccepted).count();
        if (elapsed < 1000000 / kTelemetryMaxRateHz) {
            pthread_mutex_unlock(&telemetryMutex);
            return true; // Rate-limited driving sample: ignore, do not queue.
        }
    }

    lastTelemetrySequence = sample.sequence;
    telemetrySequenceValid = true;
    lastTelemetryAccepted = now;
    latestTelemetrySample = sample;
    telemetrySampleValid = sample.driving;

    const bool shouldStop = !sample.driving;
    pthread_mutex_unlock(&telemetryMutex);

    if (shouldStop) {
        stopTelemetryOutput();
        pthread_mutex_lock(&ffbMutex);
        resetTelemetryFilterLocked();
        pthread_mutex_unlock(&ffbMutex);
    } else {
        applyTelemetryForce(sample);
    }
    return true;
}

static bool registerTelemetryClient(int fd)
{
    int previous = -1;

    pthread_mutex_lock(&telemetryMutex);
    previous = telemetryClientFD;
    telemetryClientFD = fd;
    telemetrySampleValid = false;
    telemetrySequenceValid = false;
    substanceCatalog.clear();
    lastTelemetryAccepted = std::chrono::steady_clock::now();
    pthread_mutex_unlock(&telemetryMutex);

    if (previous >= 0 && previous != fd) {
        shutdown(previous, SHUT_RDWR);
    }

    // A valid game telemetry connection starts sampling. In diagnostic-only
    // mode the force calculation is logged but HID output remains disabled.
    stopTelemetryOutput();
    pthread_mutex_lock(&ffbMutex);
    telemetryFFBEnabled = !telemetryDiagnosticOnly;
    resetTelemetryFilterLocked();
    pthread_mutex_unlock(&ffbMutex);
    fprintf(stderr, telemetryDiagnosticOnly
        ? "FFB IPC: telemetry diagnostic-only mode; HID force output suppressed.\n"
        : "FFB IPC: automatic force feedback enabled by telemetry connection.\n");
    return true;
}

static bool handleLegacyCommand(int fd, const char *request)
{
    if (strcmp(request, "PING") == 0) {
        replyLine(fd, "PONG protocol=1\n");
    } else if (strcmp(request, "STATUS") == 0) {
        char status[512];
        pthread_mutex_lock(&ffbMutex);
        const bool deviceAvailable = IsNativeDFGTAvailable();
        const bool deviceOpen = IsNativeDFGTDeviceOpen();
        const bool active = ffbActive;
        snprintf(status, sizeof(status),
                 "STATUS device=DFGT pid=C29A manager_open=%s manager_result=%08x device_ref=%s device_open=%s ffb=%s limit=%d auto_ffb=%s suspension_ffb=%s surface_ffb=%s collision_ffb=%s tyre_slip_ffb=%s\n",
                 IsHIDManagerOpen() ? "yes" : "no",
                 static_cast<unsigned int>(HIDManagerOpenResult()),
                 deviceAvailable ? "retained" : "unavailable",
                 deviceOpen ? "yes" : "no",
                 active ? "active" : "stopped", kMaxForce,
                 telemetryDiagnosticOnly ? "diagnostic" : (telemetryFFBEnabled ? "enabled" : "disabled"),
                 suspensionFFBEnabled ? "enabled" : "disabled",
                 surfaceFFBEnabled ? "enabled" : "disabled",
                 collisionFFBEnabled ? "enabled" : "disabled",
                 tyreSlipFFBEnabled ? "enabled" : "disabled");
        pthread_mutex_unlock(&ffbMutex);

        pthread_mutex_lock(&telemetryMutex);
        const bool connected = telemetryClientFD >= 0;
        const bool sampleValid = telemetrySampleValid;
        pthread_mutex_unlock(&telemetryMutex);

        char *marker = strstr(status, "\n");
        if (marker) {
            *marker = '\0';
            char extended[576];
            snprintf(extended, sizeof(extended),
                     "%s telemetry=%s sample=%s\n",
                     status, connected ? "connected" : "disconnected",
                     sampleValid ? "fresh" : "none");
            replyLine(fd, extended);
        } else {
            replyLine(fd, status);
        }
    } else if (strcmp(request, "SHARED_PROBE") == 0) {
        pthread_mutex_lock(&ffbMutex);
        IOReturn openResult = OpenNativeDFGTDeviceShared();
        IOReturn closeResult = kIOReturnNotReady;

        if (openResult == kIOReturnSuccess)
            closeResult = CloseNativeDFGTDevice();

        char response[160];
        snprintf(response, sizeof(response),
                 "SHARED_PROBE open=%s open_result=%08x close=%s close_result=%08x device_open=%s\n",
                 openResult == kIOReturnSuccess ? "success" : "failed",
                 static_cast<unsigned int>(openResult),
                 closeResult == kIOReturnSuccess ? "success" : "failed",
                 static_cast<unsigned int>(closeResult),
                 IsNativeDFGTDeviceOpen() ? "yes" : "no");
        pthread_mutex_unlock(&ffbMutex);
        replyLine(fd, response);
    } else if (strcmp(request, "PROBE") == 0) {
        pthread_mutex_lock(&ffbMutex);
        if (!IsNativeDFGTAvailable()) {
            pthread_mutex_unlock(&ffbMutex);
            replyLine(fd, "PROBE open=not-attempted result=no_device device_open=no\n");
        } else {
            IOReturn openResult = OpenNativeDFGTDevice();
            if (openResult != kIOReturnSuccess) {
                char response[128];
                snprintf(response, sizeof(response),
                         "PROBE open=failed result=%08x device_open=%s\n",
                         static_cast<unsigned int>(openResult),
                         IsNativeDFGTDeviceOpen() ? "yes" : "no");
                pthread_mutex_unlock(&ffbMutex);
                replyLine(fd, response);
            } else {
                IOReturn closeResult = CloseNativeDFGTDevice();
                char response[160];
                snprintf(response, sizeof(response),
                         "PROBE open=success close=%s close_result=%08x device_open=%s\n",
                         closeResult == kIOReturnSuccess ? "success" : "failed",
                         static_cast<unsigned int>(closeResult),
                         IsNativeDFGTDeviceOpen() ? "yes" : "no");
                pthread_mutex_unlock(&ffbMutex);
                replyLine(fd, response);
            }
        }
    } else if (strncmp(request, "FORCE ", 6) == 0) {
        int force = 0;
        if (!parseForce(request, &force)) {
            replyLine(fd, "ERROR force_out_of_range_or_invalid (allowed -127..127)\n");
        } else {
            handleForce(fd, force);
        }
    } else if (strcmp(request, "SURFACE_FFB ON") == 0 ||
               strcmp(request, "SURFACE_FFB OFF") == 0) {
        const bool enable = strcmp(request, "SURFACE_FFB ON") == 0;
        pthread_mutex_lock(&ffbMutex);
        surfaceFFBEnabled = enable;
        surfaceTextureTarget = 0.0;
        surfaceTextureEnvelope = 0.0;
        surfaceTextureOutput = 0.0;
        surfaceTexturePhase = 0.0;
        surfaceRumbleStripe = false;
        pthread_mutex_unlock(&ffbMutex);
        replyLine(fd, enable
            ? "SURFACE_FFB enabled=yes\n"
            : "SURFACE_FFB enabled=no\n");
    } else if (strcmp(request, "SUSPENSION_FFB ON") == 0 ||
               strcmp(request, "SUSPENSION_FFB OFF") == 0) {
        const bool enable = strcmp(request, "SUSPENSION_FFB ON") == 0;
        pthread_mutex_lock(&ffbMutex);
        suspensionFFBEnabled = enable;
        resetSuspensionEffectLocked();
        pthread_mutex_unlock(&ffbMutex);
        replyLine(fd, enable
            ? "SUSPENSION_FFB enabled=yes\n"
            : "SUSPENSION_FFB enabled=no\n");
    } else if (strcmp(request, "COLLISION_FFB ON") == 0 ||
               strcmp(request, "COLLISION_FFB OFF") == 0) {
        const bool enable = strcmp(request, "COLLISION_FFB ON") == 0;
        pthread_mutex_lock(&ffbMutex);
        collisionFFBEnabled = enable;
        resetCollisionEffectLocked();
        pthread_mutex_unlock(&ffbMutex);
        replyLine(fd, enable
            ? "COLLISION_FFB enabled=yes\n"
            : "COLLISION_FFB enabled=no\n");
    } else if (strcmp(request, "TYRE_SLIP_FFB ON") == 0 ||
               strcmp(request, "TYRE_SLIP_FFB OFF") == 0) {
        const bool enable = strcmp(request, "TYRE_SLIP_FFB ON") == 0;
        pthread_mutex_lock(&ffbMutex);
        tyreSlipFFBEnabled = enable;
        resetTyreSlipEffectLocked();
        pthread_mutex_unlock(&ffbMutex);
        replyLine(fd, enable
            ? "TYRE_SLIP_FFB enabled=yes\n"
            : "TYRE_SLIP_FFB enabled=no\n");
    } else if (strcmp(request, "AUTO_FFB ON") == 0 ||
               strcmp(request, "AUTO_FFB OFF") == 0) {
        const bool enable = strcmp(request, "AUTO_FFB ON") == 0;
        pthread_mutex_lock(&ffbMutex);
        if (telemetryDiagnosticOnly && enable) {
            pthread_mutex_unlock(&ffbMutex);
            replyLine(fd, "ERROR diagnostic_only_mode\n");
            return true;
        }
        telemetryFFBEnabled = enable;
        resetTelemetryFilterLocked();
        IOReturn result = (enable || telemetryDiagnosticOnly)
            ? kIOReturnSuccess : sendStopLocked();
        pthread_mutex_unlock(&ffbMutex);
        char response[128];
        snprintf(response, sizeof(response), "AUTO_FFB enabled=%s result=%08x\n",
                 enable ? "yes" : "no", static_cast<unsigned int>(result));
        replyLine(fd, response);
    } else if (strcmp(request, "STOP") == 0) {
        handleStop(fd);
    } else {
        replyLine(fd, "ERROR unknown_command\n");
    }

    return true;
}

struct ClientContext {
    int fd;
};

static void *clientMain(void *argument)
{
    ClientContext *context = static_cast<ClientContext *>(argument);
    const int fd = context->fd;
    delete context;

    int noSignal = 1;
    (void)setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &noSignal, sizeof(noSignal));

    timeval timeout{};
    timeout.tv_sec = 0;
    timeout.tv_usec = 50000;
    (void)setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout));

    char line[kMaxLineLength + 1]{};
    size_t used = 0;
    bool telemetryMode = false;
    bool firstLine = true;
    bool done = false;
    PendingSubstanceCatalog pendingSubstances;

    while (!done) {
        char input[512];
        ssize_t count = recv(fd, input, sizeof(input), 0);

        if (count == 0) {
            if (telemetryMode) {
                fprintf(stderr,
                        "FFB IPC: telemetry peer closed connection (fd=%d).\n", fd);
            }
            // Legacy one-shot commands historically did not require a newline.
            // Telemetry sessions always use newline-delimited records.
            if (firstLine && !telemetryMode && used > 0) {
                line[used] = '\0';
                handleLegacyCommand(fd, line);
            }
            break;
        }

        if (count < 0) {
            if (errno == EINTR) continue;
            if (errno == EAGAIN || errno == EWOULDBLOCK) {
                if (telemetryMode) {
                    if (!isCurrentTelemetryClient(fd)) break;

                    pthread_mutex_lock(&telemetryMutex);
                    // The handshake may happen while the game is still loading or
                    // sitting in its menus. Enforce the watchdog only after a
                    // DRIVING sample has made telemetrySampleValid true. PAUSED
                    // and STOPPED samples clear it and neutralize force output.
                    const bool stale = telemetryClientFD == fd &&
                        telemetrySampleValid &&
                        std::chrono::duration_cast<std::chrono::milliseconds>(
                            std::chrono::steady_clock::now() -
                            lastTelemetryAccepted).count() > kTelemetryTimeoutMs;
                    pthread_mutex_unlock(&telemetryMutex);

                    if (stale) {
                        fprintf(stderr, "FFB IPC: telemetry timeout (> %d ms).\n",
                                kTelemetryTimeoutMs);
                        break;
                    }
                }
                continue;
            }
            break;
        }

        for (ssize_t i = 0; i < count && !done; ++i) {
            const char ch = input[i];

            if (ch == '\n') {
                if (used > 0 && line[used - 1] == '\r') --used;
                line[used] = '\0';

                if (firstLine) {
                    firstLine = false;
                    const char *game = nullptr;

                    if (parseHello(line, &game)) {
                        telemetryMode = true;
                        registerTelemetryClient(fd);
                        char ready[64];
                        snprintf(ready, sizeof(ready),
                                 "READY 3 %d\n", kTelemetryMaxRateHz);
                        replyLine(fd, ready);
                        fprintf(stderr, "FFB IPC: persistent telemetry session (%s).\n",
                                game);
                    } else {
                        handleLegacyCommand(fd, line);
                        done = true;
                    }
                } else if (telemetryMode) {
                    const int catalogResult =
                        processSubstanceCatalogRecord(line, &pendingSubstances);
                    if (catalogResult < 0) {
                        pendingSubstances.active = false;
                        pendingSubstances.entries = 0;
                        pendingSubstances.values.clear();
                        fprintf(stderr, "FFB IPC: rejected malformed substances catalog update.\n");
                    } else if (catalogResult > 0) {
                        // Catalog records are control-plane updates, not samples.
                    } else if (strcmp(line, "STOP") == 0) {
                        IOReturn stopResult = stopTelemetryOutput();
                        char response[96];
                        snprintf(response, sizeof(response), "STOP result=%08x\n",
                                 static_cast<unsigned int>(stopResult));
                        replyLine(fd, response);
                        done = true;
                    } else if (!acceptTelemetrySample(fd, line)) {
                        fprintf(stderr,
                                "FFB IPC: rejected telemetry sample (fd=%d): %s\n",
                                fd, line);
                        replyLine(fd, "ERR invalid_or_stale_sample\n");
                        done = true;
                    }
                } else {
                    done = true;
                }

                used = 0;
            } else {
                if (used >= kMaxLineLength) {
                    replyLine(fd, "ERR line_too_long\n");
                    done = true;
                } else if (ch == '\0' || (static_cast<unsigned char>(ch) < 0x20 &&
                                         ch != '\t')) {
                    replyLine(fd, "ERR invalid_character\n");
                    done = true;
                } else {
                    line[used++] = ch;
                }
            }
        }

        // Preserve the original one-shot client behavior: legacy commands may
        // be sent without a newline or a write-side shutdown.
        if (!done && firstLine && !telemetryMode && used > 0) {
            line[used] = '\0';
            int parsedForce = 0;
            const bool completeLegacy =
                strcmp(line, "PING") == 0 ||
                strcmp(line, "STATUS") == 0 ||
                strcmp(line, "AUTO_FFB ON") == 0 ||
                strcmp(line, "AUTO_FFB OFF") == 0 ||
                strcmp(line, "SUSPENSION_FFB ON") == 0 ||
                strcmp(line, "SUSPENSION_FFB OFF") == 0 ||
                strcmp(line, "SURFACE_FFB ON") == 0 ||
                strcmp(line, "SURFACE_FFB OFF") == 0 ||
                strcmp(line, "COLLISION_FFB ON") == 0 ||
                strcmp(line, "COLLISION_FFB OFF") == 0 ||
                strcmp(line, "TYRE_SLIP_FFB ON") == 0 ||
                strcmp(line, "TYRE_SLIP_FFB OFF") == 0 ||
                strcmp(line, "SHARED_PROBE") == 0 ||
                strcmp(line, "PROBE") == 0 ||
                strcmp(line, "STOP") == 0 ||
                parseForce(line, &parsedForce);
            if (completeLegacy) {
                handleLegacyCommand(fd, line);
                done = true;
            }
        }
    }

    if (telemetryMode) endTelemetrySession(fd);
    close(fd);
    return nullptr;
}

static void *serverMain(void *)
{
    if (!prepareSocketPath()) {
        fprintf(stderr, "FFB IPC: cannot prepare private socket directory.\n");
        return nullptr;
    }

    int server = socket(AF_UNIX, SOCK_STREAM, 0);
    if (server < 0) {
        perror("FFB IPC socket");
        return nullptr;
    }

    sockaddr_un address{};
    address.sun_family = AF_UNIX;
    strlcpy(address.sun_path, socketPath.c_str(), sizeof(address.sun_path));
    unlink(address.sun_path);

    if (bind(server, reinterpret_cast<sockaddr *>(&address), sizeof(address)) != 0 ||
        chmod(address.sun_path, 0600) != 0 || listen(server, 8) != 0) {
        perror("FFB IPC bind/listen");
        close(server);
        unlink(address.sun_path);
        return nullptr;
    }

    printf("FFB IPC listening at %s\n", socketPath.c_str());

    for (;;) {
        int client = accept(server, nullptr, nullptr);
        if (client < 0) {
            if (errno == EINTR) continue;
            perror("FFB IPC accept");
            break;
        }

        int noSignal = 1;
        (void)setsockopt(client, SOL_SOCKET, SO_NOSIGPIPE,
                         &noSignal, sizeof(noSignal));

        uid_t peerUID = static_cast<uid_t>(-1);
        gid_t peerGID = static_cast<gid_t>(-1);
        if (getpeereid(client, &peerUID, &peerGID) != 0 ||
            peerUID != getuid()) {
            replyLine(client, "ERROR unauthorized\n");
            close(client);
            continue;
        }

        ClientContext *context = new (std::nothrow) ClientContext{client};
        if (!context) {
            replyLine(client, "ERROR server_busy\n");
            close(client);
            continue;
        }

        pthread_t worker;
        const int result = pthread_create(&worker, nullptr, clientMain, context);
        if (result != 0) {
            delete context;
            replyLine(client, "ERROR server_busy\n");
            close(client);
            continue;
        }
        pthread_detach(worker);
    }

    close(server);
    unlink(socketPath.c_str());
    return nullptr;
}

bool StartFFBIPCServer(bool diagnosticOnly)
{
    telemetryDiagnosticOnly = diagnosticOnly;
    pthread_t thread;
    int result = pthread_create(&thread, nullptr, serverMain, nullptr);
    if (result != 0) {
        fprintf(stderr, "FFB IPC: pthread_create failed (%d).\n", result);
        return false;
    }
    pthread_detach(thread);

    pthread_t watchdog;
    pthread_t outputWorker;
    result = pthread_create(&outputWorker, nullptr, telemetryOutputMain, nullptr);
    if (result != 0) {
        fprintf(stderr, "FFB IPC: output worker thread failed (%d).\n", result);
        return false;
    }
    pthread_detach(outputWorker);

    result = pthread_create(&watchdog, nullptr, watchdogMain, nullptr);
    if (result != 0) {
        fprintf(stderr, "FFB IPC: watchdog thread failed (%d).\n", result);
        return false;
    }
    pthread_detach(watchdog);

    atexit(stopAtExit);
    return true;
}

const char *FFBIPCSocketPath()
{
    if (socketPath.empty() && !prepareSocketPath()) return nullptr;
    return socketPath.c_str();
}
