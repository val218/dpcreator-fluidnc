#include <gtest/gtest.h>

#include "MpgReport.h"

using namespace MpgReport;

namespace {
    std::string text(const char* in) {
        Report r;
        if (!parse(in, r)) {
            return "refused";
        }
        char b[96];
        format(r, b, sizeof(b));
        return b;
    }
}

TEST(MpgReport, PassesAReportOn) {
    EXPECT_EQ(text("id=A1B2C3D4E5F6:link=on:batt=low:mv=2180"), "[MSG:MPG:id=A1B2C3D4E5F6:link=on:batt=low:mv=2180]");
    EXPECT_EQ(text("id=a1b2c3d4e5f6:link=sleep:batt=ok:mv=2990"), "[MSG:MPG:id=A1B2C3D4E5F6:link=sleep:batt=ok:mv=2990]");
    EXPECT_EQ(text("mv=0:batt=unknown:link=lost:id=A1B2C3D4E5F6"), "[MSG:MPG:id=A1B2C3D4E5F6:link=lost:batt=unknown:mv=0]");
}

TEST(MpgReport, SkipsKeysItDoesNotKnow) {
    EXPECT_EQ(text("id=A1B2C3D4E5F6:link=on:batt=empty:mv=1950:rssi=-61:something=quite long to skip"),
              "[MSG:MPG:id=A1B2C3D4E5F6:link=on:batt=empty:mv=1950]");
}

TEST(MpgReport, RefusesWhatIsNotAReport) {
    for (const char* s : { "",
                           "id=A1B2C3D4E5F6",
                           "id=A1B2C3D4E5:link=on:batt=ok:mv=1",
                           "id=A1B2C3D4E5FG:link=on:batt=ok:mv=1",
                           "id=A1:B2:C3:D4:E5:F6:link=on:batt=ok:mv=1",
                           "id=A1B2C3D4E5F6:link=yes:batt=ok:mv=1",
                           "id=A1B2C3D4E5F6:link=on:batt=87:mv=1",
                           "id=A1B2C3D4E5F6:link=on:batt=ok:mv=",
                           "id=A1B2C3D4E5F6:link=on:batt=ok:mv=-5",
                           "id=A1B2C3D4E5F6:link=on:batt=ok:mv=99999",
                           "id=A1B2C3D4E5F6:link=on:batt=ok:mv=1234567890123456789",
                           "id=A1B2C3D4E5F6:link=on:batt=ok:",
                           ":::" }) {
        EXPECT_EQ(text(s), "refused") << s;
    }
}

TEST(MpgReport, VoltageAloneIsNoChange) {
    Report a, b;
    ASSERT_TRUE(parse("id=A1B2C3D4E5F6:link=on:batt=ok:mv=2900", a));
    ASSERT_TRUE(parse("id=A1B2C3D4E5F6:link=on:batt=ok:mv=2890", b));
    EXPECT_TRUE(a.same(b));
    ASSERT_TRUE(parse("id=A1B2C3D4E5F6:link=on:batt=low:mv=2190", b));
    EXPECT_FALSE(a.same(b));
}
