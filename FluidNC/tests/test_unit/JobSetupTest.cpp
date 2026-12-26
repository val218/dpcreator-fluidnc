#include <gtest/gtest.h>

#include "JobSetup.h"
#include "ResumeScan.h"

// The record's line, and a job continued with what was set up before it
// (bench, 26 Dec 2026: a T1 laser job came back on T0 with the output off).

namespace {
    JobSetup sample() {
        JobSetup j;
        j.valid    = true;
        j.tool     = 1;
        j.wcs      = 1;
        j.feed     = 1500;
        j.speed    = 12000;
        j.spindle  = 3;
        j.flood    = true;
        j.now_tool = 2;
        j.tlo[2]   = -12.3456f;
        return j;
    }
}

TEST(JobSetup, SavedAndReadBack) {
    char b[160];
    int  n = sample().format(b, sizeof(b));
    ASSERT_GT(n, 0);
    ASSERT_LT(n, 120);
    std::string rec = std::string("homed=1\n") + b;
    JobSetup    r;
    ASSERT_TRUE(r.parse(rec.c_str()));
    EXPECT_EQ(r.tool, 1);
    EXPECT_EQ(r.wcs, 1);
    EXPECT_FALSE(r.inch);
    EXPECT_FALSE(r.relative);
    EXPECT_FLOAT_EQ(r.feed, 1500);
    EXPECT_FLOAT_EQ(r.speed, 12000);
    EXPECT_EQ(r.spindle, 3);
    EXPECT_TRUE(r.flood);
    EXPECT_FALSE(r.mist);
    EXPECT_EQ(r.now_tool, 2);
    EXPECT_NEAR(r.tlo[2], -12.3456f, 0.0001f);
}

TEST(JobSetup, OldOrDamagedRecordsGiveNothing) {
    JobSetup r;
    EXPECT_FALSE(r.parse("homed=1\n"));
    EXPECT_FALSE(r.parse(""));
    EXPECT_FALSE(r.parse(nullptr));
    EXPECT_FALSE(r.parse("setup=1,0,0,17,300"));
    EXPECT_FALSE(r.parse("setup=1,99,0,17,300,1000,3|1,0,0,0\n"));
    EXPECT_FALSE(r.valid);
    char b[8];
    EXPECT_EQ(JobSetup().format(b, sizeof(b)), 0);
}

TEST(ResumeScan, StartsFromWhatWasSetUp) {
    ResumeScan s;
    s.start(sample());
    s.feed_line("G1 X10 Y5");
    EXPECT_EQ(s.wcs, "G55");
    EXPECT_EQ(s.spindle, 3);
    EXPECT_FLOAT_EQ(s.speed, 12000);
    EXPECT_FLOAT_EQ(s.feed, 1500);
    EXPECT_TRUE(s.flood);
    EXPECT_EQ(s.loaded, 1);
}

TEST(ResumeScan, LaserFileOnS0KeepsM3) {
    JobSetup j;
    j.valid    = true;
    j.tool     = 1;
    j.now_tool = 1;
    ResumeScan s;
    s.start(j);
    for (const char* l : { "G21 G90 G17", "G0 Z0", "M3 S0", "G0 X2.00 Y2.00 S0", "G1 X42.00 S0 F3000", "G0 X44.00 Y22.00 S0" }) s.feed_line(l);
    EXPECT_EQ(s.spindle, 3);
    EXPECT_FLOAT_EQ(s.speed, 0);
    EXPECT_EQ(s.loaded, 1);
}

TEST(ResumeScan, ToolInUseIsTheChangedOneNotThePickedOne) {
    ResumeScan s;
    s.feed_line("T1");
    EXPECT_EQ(s.loaded, -1);
    s.feed_line("M6");
    EXPECT_EQ(s.loaded, 1);
    s.feed_line("M6 T2");
    EXPECT_EQ(s.loaded, 2);
    s.feed_line("T3");  // picked early for the next change
    EXPECT_EQ(s.loaded, 2);
    EXPECT_EQ(s.tool, 3);
    s.feed_line("M61 Q4");
    EXPECT_EQ(s.loaded, 4);
    s.feed_line("G59.2");
    EXPECT_EQ(s.wcs, "G59.2");
}

TEST(ResumeScan, WithoutASetupAsBefore) {
    ResumeScan s;
    s.start(JobSetup());
    EXPECT_EQ(s.wcs, "G54");
    EXPECT_EQ(s.spindle, 5);
    EXPECT_EQ(s.loaded, -1);
}

// A job that stopped at its M6 for a tool by hand goes on with the next line:
// the M6 line itself has been read, the rest of it included.
TEST(ResumeScan, AfterAManualToolChange) {
    JobSetup j;
    j.valid = true;
    j.tool  = 1;
    ResumeScan s;
    s.start(j);
    for (const char* l : { "G21 G90", "G0 Z5", "M3 S12000", "G1 X10 Y10 F800", "G0 Z5", "M5", "T2 M6 (6 mm)" }) s.feed_line(l);
    EXPECT_EQ(s.loaded, 2);
    EXPECT_EQ(s.line, 7u);
    EXPECT_EQ(s.spindle, 5);
    EXPECT_FLOAT_EQ(s.pos[2], 5);
    EXPECT_FLOAT_EQ(s.pos[0], 10);
}
