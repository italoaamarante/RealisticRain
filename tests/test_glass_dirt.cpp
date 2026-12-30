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

RR_TEST(GlassDirt_InsectsComeOffWashingByWashing) {
    GlassDirt d;
    d.Soil(); // full of insects: seven washings
    const unsigned seed = d.BugSeed();
    RR_CHECK(WashesNeeded(1.0) == 7 && WashesNeeded(0.05) == 3 && WashesNeeded(0.45) == 5);
    double now = 100.0;
    for (int k = 1; k <= 7; ++k, now += 20.0) {
        d.Wash(now, k > 1);
        d.NoteWiper(true);
        RR_CHECK(d.BugsCleaned() > (k - 1) / 7.0 && d.BugSeed() == seed);
        for (int i = 0; i < 100; ++i) d.Step(0.1, 0.0, 0.0, 1.0);
    }
    RR_CHECK(d.Bugs() == 0.0 && d.BugsCleaned() == 0.0 && d.BugSeed() != seed);
}

RR_TEST(GlassDirt_WashingWithoutWipersDoesNotCount) {
    GlassDirt d;
    d.Soil();
    d.Wash(100.0, false);
    d.Wash(120.0, false);
    d.Wash(140.0, false);
    RR_CHECK(d.BugsCleaned() < 0.15);
    for (int i = 0; i < 200; ++i) d.Step(0.1, 0.0, 0.0, 1.0);
    RR_CHECK(d.Bugs() == 1.0);
}

RR_TEST(GlassDirt_BirdDroppingsComeOffInThreeWashings) {
    GlassDirt d;
    for (int i = 0; i < 40000; ++i) d.Step(0.1, 0.0, 0.0, 1.0); // parked and dry
    RR_CHECK(d.Birds() > 0.99 && d.Bugs() == 0.0);
    double t = 100.0;
    for (int i = 0; i < kBirdWashes; ++i, t += 20.0) {
        d.Wash(t, true);
        d.NoteWiper(true);
    }
    RR_CHECK(d.BirdsCleaned() == 1.0);
}

RR_TEST(GlassDirt_ReservoirRunsOutAndRefills) {
    GlassDirt d;
    for (int i = 0; i < kWasherTank; ++i) RR_CHECK(d.UseWater());
    RR_CHECK(!d.UseWater() && d.Water() == 0);
    d.Refill();
    RR_CHECK(d.Water() == kWasherTank);
}
