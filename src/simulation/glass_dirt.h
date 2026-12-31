#pragma once
// Road dust on the windshield and the washer that takes it off (shaders/composite.hlsl PSDirt).
// The dust is one level that grows with the distance driven. Cleaning is gradual (GlassDirt::Scrub): where a blade has passed,
// what the wiping has taken off so far is gone, a little more with every pass and much faster with water on the glass.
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
// Bird droppings: metres driven, or seconds parked in the dry, from a clean glass to the most of them.
inline constexpr double kBirdFullMetres = 150000.0;
inline constexpr double kBirdFullParkedS = 3600.0;
// Presses of the washer a full reservoir holds.
inline constexpr int kWasherTank = 40;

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
    double Birds() const { return birds_; }                 // 0..1
    unsigned BirdSeed() const { return birdSeed_; }
    // Cleaning is gradual: every second of wiping takes a little more off where the blades pass, far more with water on the
    // glass, and it never goes back (pressing the washer again only adds water). wet: rain or washer water on the glass.
    void Scrub(double dt, bool wiping, bool wet, double rain);
    double RemovedDust() const { return removedDust_; } // of Level(), where a blade has passed
    double BugsOff() const { return bugsOff_; }         // 0..1, where a blade has passed
    double BugSmear() const { return bugSmear_; }       // 0..1: insects dragged along the blades' arcs
    double BirdsOff() const { return birdsOff_; }
    double BirdSmear() const { return birdSmear_; }
    double RainWash() const { return rainWash_; }       // 0..1: rain's tracks through the dust, the whole glass
    double CleanSince() const { return cleanSince_; }   // passes before this moment do not count
    int Water() const { return water_; } // presses left in the washer's reservoir
    void Refill() { water_ = kWasherTank; }
    bool UseWater() {
        if (water_ <= 0) return false;
        --water_;
        return true;
    }
    // The washer's key: the water's moment (what cleans is Scrub).
    void Wash(double now) { washTime_ = now; }
    void Clear();
    // The whole glass washed (the panel, its key, or a stop at the pump): all of the dirt off, sides included.
    void CleanAll();
    // The panel's test button: the fullest dust at once, no wash on record.
    void Soil(double now = 0.0) {
        const unsigned seed = seed_ + 1u; // (other places every time)
        Clear();
        seed_ = seed;
        level_ = 1.0;
        bugs_ = 1.0;
        birds_ = 1.0;
        cleanSince_ = now;
    }

    double Level() const { return level_; }                 // 0..1
    double WashTime() const { return washTime_; }           // s; < 0: never
    double Bugs() const { return bugs_; }                   // 0..1
    unsigned BugSeed() const { return seed_; } // where the insects land: another after each full cleaning
    bool Spraying(double now) const { return washTime_ >= 0.0 && now >= washTime_ && now - washTime_ < kWasherSprayS; }

private:
    double level_ = 0.0, bugs_ = 0.0, birds_ = 0.0;
    double washTime_ = -1.0;
    unsigned seed_ = 0u, birdSeed_ = 0u;
    int water_ = kWasherTank;
    double removedDust_ = 0.0, bugsOff_ = 0.0, bugSmear_ = 0.0, birdsOff_ = 0.0, birdSmear_ = 0.0, rainWash_ = 0.0;
    double cleanSince_ = 0.0;
};

// The cracked windshield: none, always, or from a knock that raises the cabin's damage while the truck moves, until it is
// repaired. Not taken off by the washer. A new truck: a new object.
class GlassCrack {
public:
    // mode: 0 off, 1 always, 2 automatic. wear: the game's cabin wear (0..1); speed m/s.
    // BINO QAP: every crack is another one - shape, size and place are drawn from the seed.
    void Reroll(unsigned salt) { fixed_ = 1u + (fixed_ * 37u + salt * 101u + 13u) % 4093u; }
    void Step(int mode, double wear, double speed) {
        const double before = lastWear_;
        lastWear_ = wear;
        if (hit_ > 0u && wear < hitWear_ - 0.004) hit_ = 0u; // repaired
        const double s = speed < 0.0 ? -speed : speed;
        if (mode == 2 && before >= 0.0 && wear - before > 0.006 && s > 1.5 && hit_ == 0u) {
            hit_ = 1u + (++knocks_ * 131u + fixed_) % 4093u;
            hitWear_ = wear;
        }
        seed_ = mode == 1 ? fixed_ : (mode == 2 ? hit_ : 0u);
    }
    unsigned Seed() const { return seed_; } // 0: no crack; else which shape and where

private:
    double lastWear_ = -1.0, hitWear_ = 0.0;
    unsigned seed_ = 0u, hit_ = 0u, knocks_ = 0u, fixed_ = 7u;
};

} // namespace rr::sim
