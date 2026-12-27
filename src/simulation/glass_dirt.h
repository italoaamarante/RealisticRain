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
// Metres driven above kBugSpeed, by day, from a clean glass to the most insects.
inline constexpr double kBugFullMetres = 60000.0;
inline constexpr double kBugSpeed = 11.0; // m/s

// How many times faster the dust settles with the wheels on loose ground, at speed (m/s).
inline double LooseGroundBoost(bool loose, double speed) {
    const double s = speed < 0.0 ? -speed : speed;
    return loose ? 1.0 + 14.0 * (s < 14.0 ? s / 14.0 : 1.0) : 1.0;
}

class GlassDirt {
public:
    // dt s, speed m/s (either sign), rain 0..1, amount: the setting's multiplier (0: no more dust settles).
    // boost: LooseGroundBoost; night: more insects about.
    void Step(double dt, double speed, double rain, double amount, double boost = 1.0, bool night = false);
    // The washer's key. `now`: the simulation's clock (the wipe record's). `wiped`: a blade has wiped since the press before.
    void Wash(double now, bool wiped);
    void Clear();
    // The panel's test button: the fullest dust at once, no wash on record.
    void Soil() {
        Clear();
        level_ = 1.0;
        bugs_ = 1.0;
    }

    double Level() const { return level_; }                 // 0..1
    double WashedLevel() const { return washedLevel_; }     // at the last press
    double WashTime() const { return washTime_; }           // s; < 0: never
    double EarlierLevel() const { return earlierLevel_; }   // at the last press before it whose water was wiped
    double EarlierTime() const { return earlierTime_; }     // s; < 0: none
    double Bugs() const { return bugs_; }                   // 0..1
    double WashedBugs() const { return washedBugs_; }
    double EarlierBugs() const { return earlierBugs_; }
    bool Spraying(double now) const { return washTime_ >= 0.0 && now >= washTime_ && now - washTime_ < kWasherSprayS; }

private:
    double level_ = 0.0;
    double washedLevel_ = 0.0, washTime_ = -1.0;
    double earlierLevel_ = 0.0, earlierTime_ = -1.0;
    double bugs_ = 0.0, washedBugs_ = 0.0, earlierBugs_ = 0.0;
};

// The cracked windshield: none, always, or from a knock that raises the cabin's damage while the truck moves, until it is
// repaired. Not taken off by the washer. A new truck: a new object.
class GlassCrack {
public:
    // mode: 0 off, 1 always, 2 automatic. wear: the game's cabin wear (0..1); speed m/s.
    void Step(int mode, double wear, double speed) {
        const double before = lastWear_;
        lastWear_ = wear;
        if (hit_ > 0u && wear < hitWear_ - 0.004) hit_ = 0u; // repaired
        const double s = speed < 0.0 ? -speed : speed;
        if (mode == 2 && before >= 0.0 && wear - before > 0.006 && s > 1.5 && hit_ == 0u) {
            hit_ = 1u + (++knocks_) % 97u;
            hitWear_ = wear;
        }
        seed_ = mode == 1 ? 7u : (mode == 2 ? hit_ : 0u);
    }
    unsigned Seed() const { return seed_; } // 0: no crack; else which shape and where

private:
    double lastWear_ = -1.0, hitWear_ = 0.0;
    unsigned seed_ = 0u, hit_ = 0u, knocks_ = 0u;
};

} // namespace rr::sim
