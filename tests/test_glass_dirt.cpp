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

RR_TEST(GlassDirt_WashRemembersTheLevelAndTheMoment) {
    GlassDirt d;
    for (int i = 0; i < 12000; ++i) d.Step(0.1, 20.0, 0.0, 1.0);
    const double first = d.Level();
    d.Wash(100.0, false);
    RR_CHECK(d.WashedLevel() == first && d.WashTime() == 100.0 && d.EarlierTime() < 0.0);
    RR_CHECK(d.Spraying(100.5) && !d.Spraying(102.0));
    d.Wash(110.0, false); // nothing wiped the first press: it is not kept
    RR_CHECK(d.EarlierTime() < 0.0);
    d.Wash(120.0, true);
    RR_CHECK(d.EarlierTime() == 110.0 && d.WashTime() == 120.0);
}
