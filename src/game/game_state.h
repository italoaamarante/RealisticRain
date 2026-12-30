#pragma once
// Snapshot of everything the plugin reads from the SCS Telemetry SDK.
// Filled on the game's main thread by telemetry callbacks and published once per telemetry frame;
// consumers (render thread) copy the latest published snapshot.

#include <cstdint>

#include "utils/vec.h"

namespace rr::game {

struct TelemetrySnapshot {
    // State of the SDK feed.
    bool sdkActive = false;       // scs_telemetry_init succeeded
    bool paused = true;           // SCS_TELEMETRY_EVENT_paused / started
    bool hasTruckConfig = false;  // configuration "truck" received
    std::uint64_t telemetryFrames = 0;
    std::uint64_t simulationTimeUs = 0;
    std::uint64_t renderTimeUs = 0;

    // Truck motion (vehicle space unless stated otherwise).
    double speed = 0.0;              // m/s, negative in reverse
    Vec3 linearVelocity;             // m/s
    Vec3 linearAcceleration;         // m/s^2
    Vec3 angularVelocity;            // rotations/s
    Vec3 angularAcceleration;        // rotations/s^2
    Vec3 worldPosition;              // m, world space (X east, Y up, Z south)
    Euler worldOrientation;
    Vec3 cabinOffsetPosition;        // vehicle space delta
    Euler cabinOffsetOrientation;
    Vec3 cabinAngularVelocity;       // rotations/s, cabin space
    Vec3 headOffsetPosition;         // cabin space delta
    Euler headOffsetOrientation;
    float steering = 0.0f;           // the effective steering, -1..1 (SDK truck.effective.steering)

    // Switches.
    bool wipers = false;
    bool lightParking = false;
    bool lightLowBeam = false;
    bool lightHighBeam = false;
    bool lightBeacon = false;
    bool electricEnabled = false;
    bool engineEnabled = false;
    float dashboardBacklight = 0.0f;
    // Wear of the cabin as the game keeps it, 0 (new or repaired) .. 1: its wipers and glass are the cabin's (rain_system).
    float wearCabin = 0.0f;
    float fuel = 0.0f; // litres in the tank
    // What the wheels stand on (the game's substance index per wheel) and whether most of them are on dirt, gravel, sand or grass.
    std::uint32_t wheelSubstance[4] = {};
    bool onLooseGround = false;

    // Time.
    std::uint32_t gameTimeMinutes = 0; // minutes since 00:00 of day 1
    float localScale = 1.0f;
    // The game's own multiplayer (Convoy): the SDK's offset from the local economy's time to the server's; 0 outside multiplayer
    // (the rain schedule and the weather control send nothing while it is not).
    std::int32_t multiplayerTimeOffset = 0;

    // Truck configuration.
    Vec3 cabinPosition;  // vehicle space joint of the cabin
    Vec3 headPosition;   // cabin space default head position
    bool hasCabin = false;
    std::uint64_t configRevision = 0; // increments whenever the truck configuration changes
    char truckBrandId[48] = {};
    char truckBrand[64] = {};
    char truckId[96] = {};
    char truckName[96] = {};

    double TimeOfDayHours() const { return static_cast<double>(gameTimeMinutes % 1440u) / 60.0; }
};

} // namespace rr::game
