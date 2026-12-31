#include "simulation/glass_dirt.h"
#include "test_framework.h"

using namespace rr::sim;

RR_TEST(GlassDirt_SettlesWithDistanceNotStanding) {
    GlassDirt d;
    for (int i = 0; i < 6000; ++i) d.Step(0.1, 0.0, 0.0, 1.0);
    RR_CHECK(d.Level() == 0.0);
    for (int i = 0; i < 12000; ++i) d.Step(0.1, 20.0, 0.0, 1.0); // 24 km
    RR_CHECK(d.Level() > 0.29 && d.Level() < 0.31);
    const double before = d.Level();
    d.Step(0.1, 20.0, 1.0, 1.0); // heavy rain
    RR_CHECK(d.Level() == before);
    d.Step(0.1, 20.0, 0.0, 0.0); // turned down to nothing
    RR_CHECK(d.Level() == before);
}

RR_TEST(GlassCrack_KnockCracksAndRepairClears) {
    GlassCrack c;
    c.Step(2, 0.05, 20.0);
    RR_CHECK(c.Seed() == 0u); // the first reading is no knock
    c.Step(2, 0.0501, 20.0);
    RR_CHECK(c.Seed() == 0u); // slow wear
    c.Step(2, 0.08, 20.0);
    RR_CHECK(c.Seed() != 0u);
    c.Step(0, 0.08, 20.0);
    RR_CHECK(c.Seed() == 0u);
    c.Step(2, 0.0, 0.0);
    RR_CHECK(c.Seed() == 0u); // repaired
    c.Step(1, 0.0, 0.0);
    RR_CHECK(c.Seed() != 0u);
}

RR_TEST(GlassDirt_InsectsNeedSpeedAndLooseGroundSoilsFaster) {
    GlassDirt d;
    for (int i = 0; i < 1000; ++i) d.Step(0.1, 5.0, 0.0, 1.0);
    RR_CHECK(d.Bugs() == 0.0);
    for (int i = 0; i < 1000; ++i) d.Step(0.1, 20.0, 0.0, 1.0);
    RR_CHECK(d.Bugs() > 0.0);
    RR_CHECK(LooseGroundBoost(false, 20.0) == 1.0 && LooseGroundBoost(true, 0.0) == 1.0 && LooseGroundBoost(true, 30.0) == 15.0);
}

RR_TEST(GlassDirt_WipingTakesTheDustOffBitByBit) {
    GlassDirt d;
    d.Soil(5.0);
    RR_CHECK(d.CleanSince() == 5.0 && d.RemovedDust() == 0.0);
    d.Scrub(0.25, false, true, 0.0); // water, no blades
    RR_CHECK(d.RemovedDust() == 0.0);
    for (int i = 0; i < 4; ++i) d.Scrub(0.25, true, false, 0.0); // one dry second
    const double dry = d.RemovedDust();
    RR_CHECK(dry > 0.0 && dry < 0.1 && d.BugSmear() > 0.0 && d.BugsOff() == 0.0);
    d.Wash(6.0);
    d.Wash(6.5); // pressing again never brings dirt back
    RR_CHECK(d.RemovedDust() == dry && d.Spraying(7.0));
    for (int i = 0; i < 20; ++i) d.Scrub(0.25, true, true, 0.0);
    RR_CHECK(d.RemovedDust() == d.Level() && d.BugsOff() > 0.3);
}

RR_TEST(GlassDirt_RainWashesAndNewDustCoversTheTracks) {
    GlassDirt d;
    d.Soil();
    for (int i = 0; i < 240; ++i) d.Scrub(0.25, false, true, 1.0);
    RR_CHECK(d.RainWash() > 0.99 && d.RemovedDust() == 0.0);
    for (int i = 0; i < 10000; ++i) d.Step(0.1, 20.0, 0.0, 1.0);
    RR_CHECK(d.RainWash() < 0.01);
}
