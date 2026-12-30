#include "telemetry/telemetry.h"

#include <cstring>

#include <windows.h>

#include "scssdk_telemetry.h"
#include "common/scssdk_telemetry_common_channels.h"
#include "common/scssdk_telemetry_common_configs.h"
#include "common/scssdk_telemetry_truck_common_channels.h"
#include "eurotrucks2/scssdk_eut2.h"
#include "eurotrucks2/scssdk_telemetry_eut2.h"
#include "amtrucks/scssdk_ats.h"
#include "amtrucks/scssdk_telemetry_ats.h"
#include "game/game_info.h"
#include "utils/log.h"

namespace rr {
namespace {

Telemetry* g_self = nullptr;

Vec3 ToVec(const scs_value_fvector_t& v) { return {v.x, v.y, v.z}; }
Vec3 ToVec(const scs_value_dvector_t& v) { return {v.x, v.y, v.z}; }
Euler ToEuler(const scs_value_euler_t& e) { return {e.heading, e.pitch, e.roll}; }

// ---- typed channel stores: `context` points at the destination field of the working snapshot.
SCSAPI_VOID StoreFloatAsDouble(const scs_string_t, const scs_u32_t, const scs_value_t* value, const scs_context_t ctx) {
    *static_cast<double*>(ctx) = (value && value->type == SCS_VALUE_TYPE_float) ? value->value_float.value : 0.0;
}
SCSAPI_VOID StoreFloat(const scs_string_t, const scs_u32_t, const scs_value_t* value, const scs_context_t ctx) {
    *static_cast<float*>(ctx) = (value && value->type == SCS_VALUE_TYPE_float) ? value->value_float.value : 0.0f;
}
SCSAPI_VOID StoreBool(const scs_string_t, const scs_u32_t, const scs_value_t* value, const scs_context_t ctx) {
    *static_cast<bool*>(ctx) = value && value->type == SCS_VALUE_TYPE_bool && value->value_bool.value != 0;
}
SCSAPI_VOID StoreU32(const scs_string_t, const scs_u32_t, const scs_value_t* value, const scs_context_t ctx) {
    *static_cast<std::uint32_t*>(ctx) = (value && value->type == SCS_VALUE_TYPE_u32) ? value->value_u32.value : 0u;
}
SCSAPI_VOID StoreS32(const scs_string_t, const scs_u32_t, const scs_value_t* value, const scs_context_t ctx) {
    *static_cast<std::int32_t*>(ctx) = (value && value->type == SCS_VALUE_TYPE_s32) ? value->value_s32.value : 0;
}
SCSAPI_VOID StoreFVector(const scs_string_t, const scs_u32_t, const scs_value_t* value, const scs_context_t ctx) {
    *static_cast<Vec3*>(ctx) = (value && value->type == SCS_VALUE_TYPE_fvector) ? ToVec(value->value_fvector) : Vec3{};
}

struct PlacementTarget {
    Vec3* position;
    Euler* orientation;
};
PlacementTarget g_world{}, g_cabin{}, g_head{};

SCSAPI_VOID StoreDPlacement(const scs_string_t, const scs_u32_t, const scs_value_t* value, const scs_context_t ctx) {
    auto* t = static_cast<PlacementTarget*>(ctx);
    if (value && value->type == SCS_VALUE_TYPE_dplacement) {
        *t->position = ToVec(value->value_dplacement.position);
        *t->orientation = ToEuler(value->value_dplacement.orientation);
    }
}
SCSAPI_VOID StoreFPlacement(const scs_string_t, const scs_u32_t, const scs_value_t* value, const scs_context_t ctx) {
    auto* t = static_cast<PlacementTarget*>(ctx);
    if (value && value->type == SCS_VALUE_TYPE_fplacement) {
        *t->position = ToVec(value->value_fplacement.position);
        *t->orientation = ToEuler(value->value_fplacement.orientation);
    } else {
        *t->position = {};
        *t->orientation = {};
    }
}

// ---- events
SCSAPI_VOID OnEventFrameStart(const scs_event_t, const void* info, const scs_context_t) {
    const auto* fs = static_cast<const scs_telemetry_frame_start_t*>(info);
    if (g_self && fs) g_self->OnFrameStart(fs->simulation_time, fs->render_time);
}
SCSAPI_VOID OnEventFrameEnd(const scs_event_t, const void*, const scs_context_t) {
    if (g_self) g_self->OnFrameEnd();
}
SCSAPI_VOID OnEventPause(const scs_event_t event, const void*, const scs_context_t) {
    if (g_self) g_self->OnPause(event == SCS_TELEMETRY_EVENT_paused);
}
SCSAPI_VOID OnEventConfiguration(const scs_event_t, const void* info, const scs_context_t) {
    if (g_self) g_self->OnConfiguration(info);
}

// The game's substances that are loose ground (the "substances" configuration), by index.
bool g_looseSubstance[256] = {};

const scs_named_value_t* FindAttribute(const scs_telemetry_configuration_t& cfg, const char* name) {
    for (const scs_named_value_t* a = cfg.attributes; a && a->name; ++a)
        if (std::strcmp(a->name, name) == 0) return a;
    return nullptr;
}

void CopyString(char* dst, size_t cap, const scs_named_value_t* a) {
    dst[0] = '\0';
    if (a && a->value.type == SCS_VALUE_TYPE_string && a->value.value_string.value)
        strncpy_s(dst, cap, a->value.value_string.value, _TRUNCATE);
}

} // namespace

bool Telemetry::Init(std::uint32_t apiVersion, const scs_telemetry_init_params_v100_t* params) {
    g_self = this;
    working_ = {};
    strncpy_s(gameName_, params->common.game_name ? params->common.game_name : "?", _TRUNCATE);
    gameVersion_ = params->common.game_version;
    LogInfo("SCS telemetry API {}.{}, game '{}' (id '{}'), telemetry game version {}.{}", SCS_GET_MAJOR_VERSION(apiVersion),
            SCS_GET_MINOR_VERSION(apiVersion), gameName_, params->common.game_id ? params->common.game_id : "?",
            SCS_GET_MAJOR_VERSION(gameVersion_), SCS_GET_MINOR_VERSION(gameVersion_));
    // The game by its SDK id, checked against that game's own SDK constants (Euro Truck Simulator 2 and American Truck Simulator
    // have separate telemetry version histories); an id of neither is checked as ETS2 and reported.
    const char* gameId = params->common.game_id ? params->common.game_id : "";
    const game::GameId which = game::GameFromSdkId(gameId);
    if (which == game::GameId::Unknown)
        LogWarn("Game id is '{}', not '{}' or '{}' - the plugin is designed for Euro Truck Simulator 2 and American Truck Simulator", gameId,
                SCS_GAME_ID_EUT2, SCS_GAME_ID_ATS);
    switch (game::CheckTelemetryVersion(which, gameVersion_)) {
    case game::TelemetryVersion::TooOld: LogWarn("Unexpected telemetry game version {:#x}", gameVersion_); break;
    case game::TelemetryVersion::Newer:
        LogWarn("Telemetry game version is newer than this SDK knows; channel semantics may have changed");
        break;
    case game::TelemetryVersion::Ok: break;
    }

    bool ok = true;
    auto ev = [&](scs_event_t e, scs_telemetry_event_callback_t cb) {
        if (params->register_for_event(e, cb, nullptr) != SCS_RESULT_ok) {
            LogError("register_for_event({}) failed", static_cast<int>(e));
            ok = false;
        }
    };
    ev(SCS_TELEMETRY_EVENT_frame_start, OnEventFrameStart);
    ev(SCS_TELEMETRY_EVENT_frame_end, OnEventFrameEnd);
    ev(SCS_TELEMETRY_EVENT_paused, OnEventPause);
    ev(SCS_TELEMETRY_EVENT_started, OnEventPause);
    ev(SCS_TELEMETRY_EVENT_configuration, OnEventConfiguration);
    if (!ok) return false;

    auto ch = [&](const char* name, scs_value_type_t type, scs_telemetry_channel_callback_t cb, void* ctx) {
        const scs_result_t r = params->register_for_channel(name, SCS_U32_NIL, type, SCS_TELEMETRY_CHANNEL_FLAG_no_value, cb, ctx);
        if (r != SCS_RESULT_ok) LogWarn("Channel '{}' unavailable (result {}) - the feature using it will degrade", name, static_cast<int>(r));
    };
    auto& w = working_;
    g_world = {&w.worldPosition, &w.worldOrientation};
    g_cabin = {&w.cabinOffsetPosition, &w.cabinOffsetOrientation};
    g_head = {&w.headOffsetPosition, &w.headOffsetOrientation};
    ch(SCS_TELEMETRY_TRUCK_CHANNEL_speed, SCS_VALUE_TYPE_float, StoreFloatAsDouble, &w.speed);
    ch(SCS_TELEMETRY_TRUCK_CHANNEL_local_linear_velocity, SCS_VALUE_TYPE_fvector, StoreFVector, &w.linearVelocity);
    ch(SCS_TELEMETRY_TRUCK_CHANNEL_local_linear_acceleration, SCS_VALUE_TYPE_fvector, StoreFVector, &w.linearAcceleration);
    ch(SCS_TELEMETRY_TRUCK_CHANNEL_local_angular_velocity, SCS_VALUE_TYPE_fvector, StoreFVector, &w.angularVelocity);
    ch(SCS_TELEMETRY_TRUCK_CHANNEL_local_angular_acceleration, SCS_VALUE_TYPE_fvector, StoreFVector, &w.angularAcceleration);
    ch(SCS_TELEMETRY_TRUCK_CHANNEL_world_placement, SCS_VALUE_TYPE_dplacement, StoreDPlacement, &g_world);
    ch(SCS_TELEMETRY_TRUCK_CHANNEL_cabin_offset, SCS_VALUE_TYPE_fplacement, StoreFPlacement, &g_cabin);
    ch(SCS_TELEMETRY_TRUCK_CHANNEL_cabin_angular_velocity, SCS_VALUE_TYPE_fvector, StoreFVector, &w.cabinAngularVelocity);
    ch(SCS_TELEMETRY_TRUCK_CHANNEL_head_offset, SCS_VALUE_TYPE_fplacement, StoreFPlacement, &g_head);
    ch(SCS_TELEMETRY_TRUCK_CHANNEL_effective_steering, SCS_VALUE_TYPE_float, StoreFloat, &w.steering);
    ch(SCS_TELEMETRY_TRUCK_CHANNEL_wipers, SCS_VALUE_TYPE_bool, StoreBool, &w.wipers);
    ch(SCS_TELEMETRY_TRUCK_CHANNEL_light_parking, SCS_VALUE_TYPE_bool, StoreBool, &w.lightParking);
    ch(SCS_TELEMETRY_TRUCK_CHANNEL_light_low_beam, SCS_VALUE_TYPE_bool, StoreBool, &w.lightLowBeam);
    ch(SCS_TELEMETRY_TRUCK_CHANNEL_light_high_beam, SCS_VALUE_TYPE_bool, StoreBool, &w.lightHighBeam);
    ch(SCS_TELEMETRY_TRUCK_CHANNEL_light_beacon, SCS_VALUE_TYPE_bool, StoreBool, &w.lightBeacon);
    ch(SCS_TELEMETRY_TRUCK_CHANNEL_electric_enabled, SCS_VALUE_TYPE_bool, StoreBool, &w.electricEnabled);
    ch(SCS_TELEMETRY_TRUCK_CHANNEL_engine_enabled, SCS_VALUE_TYPE_bool, StoreBool, &w.engineEnabled);
    ch(SCS_TELEMETRY_TRUCK_CHANNEL_dashboard_backlight, SCS_VALUE_TYPE_float, StoreFloat, &w.dashboardBacklight);
    ch(SCS_TELEMETRY_TRUCK_CHANNEL_wear_cabin, SCS_VALUE_TYPE_float, StoreFloat, &w.wearCabin);
    ch(SCS_TELEMETRY_TRUCK_CHANNEL_fuel, SCS_VALUE_TYPE_float, StoreFloat, &w.fuel);
    for (scs_u32_t wheel = 0; wheel < 4; ++wheel) // (a truck has at least four; a missing one reads as road)
        params->register_for_channel(SCS_TELEMETRY_TRUCK_CHANNEL_wheel_substance, wheel, SCS_VALUE_TYPE_u32, SCS_TELEMETRY_CHANNEL_FLAG_no_value,
                                     StoreU32, &w.wheelSubstance[wheel]);
    ch(SCS_TELEMETRY_CHANNEL_game_time, SCS_VALUE_TYPE_u32, StoreU32, &w.gameTimeMinutes);
    ch(SCS_TELEMETRY_CHANNEL_local_scale, SCS_VALUE_TYPE_float, StoreFloat, &w.localScale);
    ch(SCS_TELEMETRY_CHANNEL_multiplayer_time_offset, SCS_VALUE_TYPE_s32, StoreS32, &w.multiplayerTimeOffset);

    w.sdkActive = true;
    w.paused = true; // telemetry starts paused per SDK documentation
    {
        std::lock_guard lock(mutex_);
        published_ = w;
    }
    return true;
}

void Telemetry::Shutdown() {
    std::lock_guard lock(mutex_);
    published_.sdkActive = false;
    g_self = nullptr;
}

game::TelemetrySnapshot Telemetry::Latest() const {
    std::lock_guard lock(mutex_);
    return published_;
}

void Telemetry::OnFrameStart(std::uint64_t simulationUs, std::uint64_t renderUs) {
    working_.simulationTimeUs = simulationUs;
    working_.renderTimeUs = renderUs;
    LARGE_INTEGER now{}, freq{};
    QueryPerformanceCounter(&now);
    QueryPerformanceFrequency(&freq);
    // (a window starts again across a pause: the simulation clock stands while paused)
    if (working_.paused || clockPaused_ || clockWall0_ == 0 || simulationUs < clockSim0_) {
        clockPaused_ = working_.paused;
        clockSim0_ = simulationUs;
        clockRender0_ = renderUs;
        clockFrames0_ = working_.telemetryFrames;
        clockWall0_ = now.QuadPart;
        return;
    }
    const double wall = static_cast<double>(now.QuadPart - clockWall0_) / static_cast<double>(freq.QuadPart);
    if (wall < 10.0) return;
    const double sim = static_cast<double>(simulationUs - clockSim0_) * 1e-6, render = static_cast<double>(renderUs - clockRender0_) * 1e-6;
    const double frames = static_cast<double>(working_.telemetryFrames - clockFrames0_);
    LogInfo("Game clock: the simulation ran {:.2f} s and the render clock {:.2f} s in {:.2f} s of wall clock (rate {:.2f} / {:.2f}), {:.0f} game frames a "
            "second", sim, render, wall, sim / wall, render / wall, frames / wall);
    clockSim0_ = simulationUs;
    clockRender0_ = renderUs;
    clockFrames0_ = working_.telemetryFrames;
    clockWall0_ = now.QuadPart;
}

void Telemetry::OnFrameEnd() {
    ++working_.telemetryFrames;
    int loose = 0;
    for (const std::uint32_t substance : working_.wheelSubstance)
        if (substance < 256u && g_looseSubstance[substance]) ++loose;
    working_.onLooseGround = loose >= 2;
    {
        std::lock_guard lock(mutex_);
        published_ = working_;
    }
    if (frameEnd_) frameEnd_(working_);
}

void Telemetry::OnPause(bool paused) {
    working_.paused = paused;
    LogDebug("Telemetry {}", paused ? "paused" : "started");
}

void Telemetry::OnConfiguration(const void* info) {
    const auto* cfg = static_cast<const scs_telemetry_configuration_t*>(info);
    if (cfg && cfg->id && std::strcmp(cfg->id, SCS_TELEMETRY_CONFIG_substances) == 0) {
        std::memset(g_looseSubstance, 0, sizeof(g_looseSubstance));
        for (const scs_named_value_t* a = cfg->attributes; a && a->name; ++a) {
            if (std::strcmp(a->name, SCS_TELEMETRY_CONFIG_ATTRIBUTE_id) != 0 || a->index >= 256u || a->value.type != SCS_VALUE_TYPE_string ||
                !a->value.value_string.value)
                continue;
            const char* name = a->value.value_string.value;
            for (const char* word : {"dirt", "gravel", "sand", "grass", "mud", "soil", "earth"})
                if (std::strstr(name, word)) g_looseSubstance[a->index] = true;
            LogInfo("Ground substance {}: '{}'{}", a->index, name, g_looseSubstance[a->index] ? " (loose)" : "");
        }
        return;
    }
    if (!cfg || !cfg->id || std::strcmp(cfg->id, SCS_TELEMETRY_CONFIG_truck) != 0) return;
    auto& w = working_;
    const auto* cabin = FindAttribute(*cfg, SCS_TELEMETRY_CONFIG_ATTRIBUTE_cabin_position);
    const auto* head = FindAttribute(*cfg, SCS_TELEMETRY_CONFIG_ATTRIBUTE_head_position);
    w.hasCabin = cabin && cabin->value.type == SCS_VALUE_TYPE_fvector;
    w.cabinPosition = w.hasCabin ? ToVec(cabin->value.value_fvector) : Vec3{};
    w.headPosition = (head && head->value.type == SCS_VALUE_TYPE_fvector) ? ToVec(head->value.value_fvector) : Vec3{};
    CopyString(w.truckBrandId, sizeof(w.truckBrandId), FindAttribute(*cfg, SCS_TELEMETRY_CONFIG_ATTRIBUTE_brand_id));
    CopyString(w.truckBrand, sizeof(w.truckBrand), FindAttribute(*cfg, SCS_TELEMETRY_CONFIG_ATTRIBUTE_brand));
    CopyString(w.truckId, sizeof(w.truckId), FindAttribute(*cfg, SCS_TELEMETRY_CONFIG_ATTRIBUTE_id));
    CopyString(w.truckName, sizeof(w.truckName), FindAttribute(*cfg, SCS_TELEMETRY_CONFIG_ATTRIBUTE_name));
    w.hasTruckConfig = w.truckId[0] != '\0';
    ++w.configRevision;
    LogInfo("Truck configuration: id='{}' brand='{}' name='{}' cabin=({:.3f},{:.3f},{:.3f}) head=({:.3f},{:.3f},{:.3f})", w.truckId,
            w.truckBrand, w.truckName, w.cabinPosition.x, w.cabinPosition.y, w.cabinPosition.z, w.headPosition.x, w.headPosition.y,
            w.headPosition.z);
}

} // namespace rr
