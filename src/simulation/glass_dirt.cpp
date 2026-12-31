#include "simulation/glass_dirt.h"

#include <algorithm>
#include <cmath>

namespace rr::sim {

void GlassDirt::Step(double dt, double speed, double rain, double amount, double boost, bool night) {
    if (!(dt > 0.0) || !(amount > 0.0)) return;
    const double metres = std::min(std::abs(speed), 60.0) * std::min(dt, 0.25);
    const double dry = 1.0 - std::clamp(rain * 5.0, 0.0, 1.0); // rain keeps the dust down
    const double add = metres * dry * amount * boost / kDirtFullMetres;
    // Past the fullest dust, what settles shows again where the glass had been cleaned.
    removedDust_ = std::max(0.0, removedDust_ - std::max(0.0, level_ + add - 1.0));
    level_ = std::min(1.0, level_ + add);
    rainWash_ = std::max(0.0, rainWash_ - add * 4.0);
    const double step = std::min(dt, 0.25);
    birds_ = std::min(1.0, birds_ + dry * amount * (std::abs(speed) < 1.0 ? step / kBirdFullParkedS : metres / kBirdFullMetres));
    if (std::abs(speed) > kBugSpeed) bugs_ = std::min(1.0, bugs_ + metres * dry * amount * (night ? 1.6 : 1.0) / kBugFullMetres);
}

void GlassDirt::Scrub(double dt, bool wiping, bool wet, double rain) {
    if (!(dt > 0.0)) return;
    const double s = std::min(dt, 0.25);
    // Rain alone takes the dust off little by little: heavy rain in about two minutes, all over the glass.
    if (rain > 0.1) {
        const double r = std::min(rain, 1.0);
        level_ = std::max(0.0, level_ - s * r * (level_ / 80.0 + 1.0 / 300.0));
        removedDust_ = std::min(removedDust_, level_);
        rainWash_ = std::min(0.6, rainWash_ + s * r / 150.0); // (unevenly: soft patches)
    }
    if (!wiping) return;
    // Pass by pass: with water the dust is gone in about 8 s of wiping; dry it takes about 30 s and drags the insects.
    removedDust_ = std::min(level_, removedDust_ + s * level_ / (wet ? 8.0 : 30.0));
    if (wet) {
        bugsOff_ = std::min(1.0, bugsOff_ + s / 24.0);
        birdsOff_ = std::min(1.0, birdsOff_ + s / 30.0);
        bugSmear_ = std::max(0.0, bugSmear_ - s / 16.0);
        birdSmear_ = std::max(0.0, birdSmear_ - s / 20.0);
    } else {
        if (bugs_ > 0.02) bugSmear_ = std::min(1.0, bugSmear_ + s / 18.0);
        if (birds_ > 0.02) birdSmear_ = std::min(1.0, birdSmear_ + s / 22.0);
    }
    // Clean of them: what comes next lands elsewhere, on a glass the blades have nothing left to take from.
    if (bugsOff_ >= 1.0 && bugSmear_ <= 0.0) bugs_ = 0.0, bugsOff_ = 0.0, ++seed_;
    if (birdsOff_ >= 1.0 && birdSmear_ <= 0.0) birds_ = 0.0, birdsOff_ = 0.0, ++birdSeed_;
}

void GlassDirt::Clear() { *this = GlassDirt{}; }

void GlassDirt::CleanAll() {
    level_ = bugs_ = birds_ = removedDust_ = bugsOff_ = bugSmear_ = birdsOff_ = birdSmear_ = rainWash_ = 0.0;
    washTime_ = -1.0;
    ++seed_;
    ++birdSeed_;
}

} // namespace rr::sim
