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
// Insects come off a little with each washing: from 3 washings (a few) to 7 (a glass full of them).
inline int WashesNeeded(double bugs) {
    const double t = (bugs - 0.15) / 0.6;
    return 3 + static_cast<int>((t < 0.0 ? 0.0 : t > 1.0 ? 1.0 : t) * 4.0 + 0.5);
}

// Bird droppings: metres driven, or seconds parked in the dry, from a clean glass to the most of them.
inline constexpr double kBirdFullMetres = 150000.0;
inline constexpr double kBirdFullParkedS = 3600.0;
inline constexpr int kBirdWashes = 3;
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
    double WashedBirds() const { return washedBirds_; }
    double EarlierBirds() const { return earlierBirds_; }
    double BirdsCleaned() const { return BirdShare(birdWashes_); }
    double BirdsCleanedEarlier() const { return BirdShare(birdWashes_ - 1); }
    unsigned BirdSeed() const { return birdSeed_; }
    int Water() const { return water_; } // presses left in the washer's reservoir
    void Refill() { water_ = kWasherTank; }
    bool UseWater() {
        if (water_ <= 0) return false;
        --water_;
        return true;
    }
    // The washer's key. `now`: the simulation's clock (the wipe record's). `wiped`: a blade has wiped since the press before.
    void Wash(double now, bool wiped);
    void Clear();
    // The panel's test button: the fullest dust at once, no wash on record.
    void Soil() {
        const unsigned seed = seed_ + 1u; // (other places every time)
        Clear();
        seed_ = seed;
        level_ = 1.0;
        bugs_ = 1.0;
        birds_ = 1.0;
    }

    double Level() const { return level_; }                 // 0..1
    double WashedLevel() const { return washedLevel_; }     // at the last press
    double WashTime() const { return washTime_; }           // s; < 0: never
    double EarlierLevel() const { return earlierLevel_; }   // at the last press before it whose water was wiped
    double EarlierTime() const { return earlierTime_; }     // s; < 0: none
    double Bugs() const { return bugs_; }                   // 0..1
    double WashedBugs() const { return washedBugs_; }
    double EarlierBugs() const { return earlierBugs_; }
    void NoteWiper(bool on) { wiped_ = wiped_ || on; }
    // How far the insects are off (0..1) where a blade passed after the last washing, and after the one before it.
    double BugsCleaned() const { return Share(washes_); }
    double BugsCleanedEarlier() const { return Share(washes_ - 1); }
    unsigned BugSeed() const { return seed_; } // where the insects land: another after each full cleaning
    bool Spraying(double now) const { return washTime_ >= 0.0 && now >= washTime_ && now - washTime_ < kWasherSprayS; }

private:
    double level_ = 0.0;
    double washedLevel_ = 0.0, washTime_ = -1.0;
    double earlierLevel_ = 0.0, earlierTime_ = -1.0;
    double bugs_ = 0.0, washedBugs_ = 0.0, earlierBugs_ = 0.0;
    int washes_ = 0;
    unsigned seed_ = 0u;
    bool wiped_ = false;
    double sinceWash_ = 0.0;
    double birds_ = 0.0, washedBirds_ = 0.0, earlierBirds_ = 0.0;
    int birdWashes_ = 0;
    unsigned birdSeed_ = 0u;
    int water_ = kWasherTank;

    static double BirdShare(int washes) {
        return washes <= 0 ? 0.0 : washes >= kBirdWashes ? 1.0 : static_cast<double>(washes) / kBirdWashes;
    }
    void NewBirds() {
        birds_ = birds_ > washedBirds_ ? birds_ - washedBirds_ : 0.0;
        washedBirds_ = earlierBirds_ = 0.0;
        birdWashes_ = 0;
        ++birdSeed_;
    }

    double Share(int washes) const {
        if (washes <= 0) return 0.0;
        const int need = WashesNeeded(washedBugs_);
        return washes >= need ? 1.0 : static_cast<double>(washes) / need;
    }
    bool BugsDone() const { return washes_ > 0 && washes_ >= WashesNeeded(washedBugs_); }
    void NewBugs() { // the glass is clean of them: what comes next lands elsewhere
        bugs_ = bugs_ > washedBugs_ ? bugs_ - washedBugs_ : 0.0;
        washedBugs_ = earlierBugs_ = 0.0;
        washes_ = 0;
        ++seed_;
    }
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
