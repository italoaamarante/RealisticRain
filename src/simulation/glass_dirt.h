#pragma once
// Road dust on the windshield and the washer that takes it off (shaders/composite.hlsl PSDirt).
// The dust is one level that grows with the distance driven. A washer press remembers the level and the moment: wherever a blade
// wipes after that moment, only what settled since shows; elsewhere the old dust stays.
// The blades' passes come from the windshield's wipe record, so the clean arc is the blades' own.

namespace rr::sim {

// Metres driven in the dry from a clean glass to the fullest dust, at DirtAmount 1.
inline constexpr double kDirtFullMetres = 80000.0;
// Seconds the washer squirts after a press.
inline constexpr double kWasherSprayS = 1.6;
// Seconds after a press before a blade's pass counts as washing: the liquid has to reach the glass first.
inline constexpr double kWasherReachS = 0.35;

class GlassDirt {
public:
    // dt s, speed m/s (either sign), rain 0..1, amount: the setting's multiplier (0: no more dust settles).
    void Step(double dt, double speed, double rain, double amount);
    // The washer's key. `now`: the simulation's clock (the wipe record's). `wiped`: a blade has wiped since the press before.
    void Wash(double now, bool wiped);
    void Clear();
    // The panel's test button: the fullest dust at once, no wash on record.
    void Soil() {
        Clear();
        level_ = 1.0;
    }

    double Level() const { return level_; }                 // 0..1
    double WashedLevel() const { return washedLevel_; }     // at the last press
    double WashTime() const { return washTime_; }           // s; < 0: never
    double EarlierLevel() const { return earlierLevel_; }   // at the last press before it whose water was wiped
    double EarlierTime() const { return earlierTime_; }     // s; < 0: none
    bool Spraying(double now) const { return washTime_ >= 0.0 && now >= washTime_ && now - washTime_ < kWasherSprayS; }

private:
    double level_ = 0.0;
    double washedLevel_ = 0.0, washTime_ = -1.0;
    double earlierLevel_ = 0.0, earlierTime_ = -1.0;
};

} // namespace rr::sim
