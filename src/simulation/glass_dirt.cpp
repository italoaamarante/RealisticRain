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
    // Rain alone washes the dust slowly: heavy rain leaves its tracks in about a minute.
    if (rain > 0.1) rainWash_ = std::min(1.0, rainWash_ + s * std::min(rain, 1.0) / 60.0);
    if (!wiping) return;
    // With water: the dust is gone in about 4 s of wiping; dry: it takes about 15 s and leaves the insects smeared.
    removedDust_ = std::min(level_, removedDust_ + s * level_ / (wet ? 4.0 : 15.0));
    if (wet) {
        bugsOff_ = std::min(1.0, bugsOff_ + s / 14.0);
        birdsOff_ = std::min(1.0, birdsOff_ + s / 18.0);
        bugSmear_ = std::max(0.0, bugSmear_ - s / 9.0);
        birdSmear_ = std::max(0.0, birdSmear_ - s / 11.0);
    } else {
        if (bugs_ > 0.02) bugSmear_ = std::min(1.0, bugSmear_ + s / 3.0);
        if (birds_ > 0.02) birdSmear_ = std::min(1.0, birdSmear_ + s / 4.0);
    }
    // Clean of them: what comes next lands elsewhere, on a glass the blades have nothing left to take from.
    if (bugsOff_ >= 1.0 && bugSmear_ <= 0.0) bugs_ = 0.0, bugsOff_ = 0.0, ++seed_;
    if (birdsOff_ >= 1.0 && birdSmear_ <= 0.0) birds_ = 0.0, birdsOff_ = 0.0, ++birdSeed_;
}

void GlassDirt::Clear() { *this = GlassDirt{}; }

} // namespace rr::sim
