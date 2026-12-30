#include "simulation/glass_dirt.h"

#include <algorithm>
#include <cmath>

namespace rr::sim {

void GlassDirt::Step(double dt, double speed, double rain, double amount, double boost, bool night) {
    if (!(dt > 0.0)) return;
    sinceWash_ += std::min(dt, 0.25);
    if (wiped_ && sinceWash_ > 9.0 && BugsDone()) NewBugs(); // (once the water and the last pass are over)
    if (wiped_ && sinceWash_ > 9.0 && birdWashes_ >= kBirdWashes) NewBirds();
    if (!(amount > 0.0)) return;
    const double metres = std::min(std::abs(speed), 60.0) * std::min(dt, 0.25);
    const double dry = 1.0 - std::clamp(rain * 5.0, 0.0, 1.0); // rain keeps the dust down
    level_ = std::min(1.0, level_ + metres * dry * amount * boost / kDirtFullMetres);
    const double step = std::min(dt, 0.25);
    birds_ = std::min(1.0, birds_ + dry * amount * (std::abs(speed) < 1.0 ? step / kBirdFullParkedS : metres / kBirdFullMetres));
    if (std::abs(speed) > kBugSpeed) bugs_ = std::min(1.0, bugs_ + metres * dry * amount * (night ? 1.6 : 1.0) / kBugFullMetres);
}

void GlassDirt::Wash(double now, bool wiped) {
    // A press whose water no blade ever wiped cleaned nothing: the one before it stays the earlier one.
    if (wiped && washTime_ >= 0.0) {
        earlierLevel_ = washedLevel_;
        earlierTime_ = washTime_;
        earlierBugs_ = washedBugs_;
        earlierBirds_ = washedBirds_;
    }
    if (wiped && birdWashes_ >= kBirdWashes) NewBirds();
    if (birds_ > 0.02 && (birdWashes_ == 0 || (wiped && now - washTime_ > 1.0))) ++birdWashes_;
    if (wiped && BugsDone()) NewBugs();
    // A washing counts once its water was wiped; a second press on top of the first is the same washing.
    if (bugs_ > 0.02 && (washes_ == 0 || (wiped && now - washTime_ > 1.0))) ++washes_;
    wiped_ = false;
    sinceWash_ = 0.0;
    washedLevel_ = level_;
    washedBugs_ = bugs_;
    washedBirds_ = birds_;
    washTime_ = now;
}

void GlassDirt::Clear() { *this = GlassDirt{}; }

} // namespace rr::sim
