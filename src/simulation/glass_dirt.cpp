#include "simulation/glass_dirt.h"

#include <algorithm>
#include <cmath>

namespace rr::sim {

void GlassDirt::Step(double dt, double speed, double rain, double amount) {
    if (!(dt > 0.0) || !(amount > 0.0)) return;
    const double metres = std::min(std::abs(speed), 60.0) * std::min(dt, 0.25);
    const double dry = 1.0 - std::clamp(rain * 5.0, 0.0, 1.0); // rain keeps the dust down
    level_ = std::min(1.0, level_ + metres * dry * amount / kDirtFullMetres);
}

void GlassDirt::Wash(double now, bool wiped) {
    // A press whose water no blade ever wiped cleaned nothing: the one before it stays the earlier one.
    if (wiped && washTime_ >= 0.0) {
        earlierLevel_ = washedLevel_;
        earlierTime_ = washTime_;
    }
    washedLevel_ = level_;
    washTime_ = now;
}

void GlassDirt::Clear() { *this = GlassDirt{}; }

} // namespace rr::sim
