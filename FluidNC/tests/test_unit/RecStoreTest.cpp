#include "gtest/gtest.h"
#include "RecStore.h"

#include <cstring>
#include <string>
#include <vector>

namespace {
    // NOR flash as the chip behaves: a write can only clear bits, an erase
    // sets a whole sector back to 0xFF. cutAfter > 0 stops a write after that
    // many bytes (a power cut in the middle of a page program).
    struct NorSim : RecFlash {
        std::vector<uint8_t> mem;
        int                  cutAfter = 0;
        int                  eraseCnt = 0;
        int                  writeCnt = 0;
        explicit NorSim(uint32_t bytes, uint8_t fill = 0xFF) : mem(bytes, fill) {}
        uint32_t size() override { return uint32_t(mem.size()); }
        bool     read(uint32_t off, void* buf, uint32_t n) override {
            if (off + n > mem.size()) return false;
            memcpy(buf, &mem[off], n);
            return true;
        }
        bool write(uint32_t off, const void* buf, uint32_t n) override {
            if (off + n > mem.size()) return false;
            writeCnt++;
            const uint8_t* p = static_cast<const uint8_t*>(buf);
            uint32_t       k = n;
            if (cutAfter > 0 && uint32_t(cutAfter) < n) k = uint32_t(cutAfter);
            for (uint32_t i = 0; i < k; i++) mem[off + i] &= p[i];
            return k == n;
        }
        bool erase(uint32_t off, uint32_t n) override {
            if (off % RecStore::SECTOR || n % RecStore::SECTOR || off + n > mem.size()) return false;
            eraseCnt++;
            memset(&mem[off], 0xFF, n);
            return true;
        }
    };

    std::string rec(int i) { return "REC1\nrunning\n" + std::to_string(i) + "\n\n/sd/job.nc\n"; }

    std::string latest_after_boot(NorSim& f) {
        RecStore s;
        EXPECT_TRUE(s.begin(&f));
        std::string out;
        s.latest(out);
        return out;
    }
}

TEST(RecStore, Crc32Reference) {
    EXPECT_EQ(RecStore::crc32(0, "123456789", 9), 0xCBF43926u);
}

TEST(RecStore, EmptyPartition) {
    NorSim   f(64 * 1024);
    RecStore s;
    ASSERT_TRUE(s.begin(&f));
    std::string out;
    EXPECT_FALSE(s.latest(out));
    EXPECT_EQ(s.free_pages(), s.pages());
    EXPECT_EQ(s.interval_factor(), 1u);
    EXPECT_FALSE(s.has_dirty());
}

TEST(RecStore, TooSmallOrMissing) {
    RecStore s;
    EXPECT_FALSE(s.begin(nullptr));
    NorSim f(4096);
    EXPECT_FALSE(s.begin(&f));
    EXPECT_FALSE(s.append("x", 1));
}

TEST(RecStore, AppendAndReadBack) {
    NorSim   f(64 * 1024);
    RecStore s;
    ASSERT_TRUE(s.begin(&f));
    for (int i = 1; i <= 40; i++) {
        ASSERT_TRUE(s.append(rec(i).data(), rec(i).size()));
        std::string out;
        ASSERT_TRUE(s.latest(out));
        EXPECT_EQ(out, rec(i));
    }
    EXPECT_EQ(f.eraseCnt, 0);           // a save never erases
    EXPECT_EQ(latest_after_boot(f), rec(40));  // found again after a restart
}

TEST(RecStore, NoEraseNeededUntilFull) {
    NorSim   f(64 * 1024);  // 16 sectors, 256 one-page records
    RecStore s;
    ASSERT_TRUE(s.begin(&f));
    int n = 0;
    while (s.append(rec(n).data(), rec(n).size())) n++;
    EXPECT_EQ(n, 256);
    EXPECT_EQ(f.eraseCnt, 0);
    EXPECT_EQ(s.free_pages(), 0u);
    EXPECT_FALSE(s.fits(10));
    EXPECT_EQ(s.interval_factor(), 8u);
    // Erasing makes room again; the current record is never erased.
    ASSERT_TRUE(s.has_dirty());
    ASSERT_TRUE(s.erase_one());
    EXPECT_TRUE(s.fits(10));
    EXPECT_EQ(latest_after_boot(f), rec(n - 1));
    ASSERT_TRUE(s.append(rec(999).data(), rec(999).size()));
    EXPECT_EQ(latest_after_boot(f), rec(999));
}

TEST(RecStore, WrapsAroundManyTimes) {
    NorSim   f(32 * 1024);
    RecStore s;
    ASSERT_TRUE(s.begin(&f));
    for (int i = 0; i < 5000; i++) {
        if (!s.fits(rec(i).size())) {
            ASSERT_TRUE(s.erase_one());
        }
        ASSERT_TRUE(s.append(rec(i).data(), rec(i).size()));
        if (i % 97 == 0) {
            EXPECT_EQ(latest_after_boot(f), rec(i));
        }
    }
    EXPECT_EQ(latest_after_boot(f), rec(4999));
    // keep erasing while idle: everything but the current sector gets clean
    while (s.erase_one()) {}
    EXPECT_FALSE(s.has_dirty());
    EXPECT_GE(s.free_pages(), s.pages() - RecStore::PER_SEC);
    EXPECT_EQ(latest_after_boot(f), rec(4999));
}

TEST(RecStore, IntervalStretchesAsRoomRunsLow) {
    NorSim   f(64 * 1024);  // 256 pages
    RecStore s;
    ASSERT_TRUE(s.begin(&f));
    std::vector<uint32_t> seen;
    for (int i = 0; i < 256; i++) {
        seen.push_back(s.interval_factor());
        ASSERT_TRUE(s.append(rec(i).data(), rec(i).size()));
    }
    EXPECT_EQ(seen[0], 1u);
    EXPECT_EQ(seen[127], 1u);   // 129 free of 256
    EXPECT_EQ(seen[130], 2u);
    EXPECT_EQ(seen[200], 4u);
    EXPECT_EQ(seen[240], 8u);
}

TEST(RecStore, PowerCutAtEveryByteKeepsThePreviousRecord) {
    std::string a = rec(1), b = "REC1\ninterrupted\n12345\nalarm 3\n/sd/a/longer/path/to/the/job file.nc\n";
    for (int cut = 1; cut < int(RecStore::HDR + b.size()); cut++) {
        NorSim   f(32 * 1024);
        RecStore s;
        ASSERT_TRUE(s.begin(&f));
        ASSERT_TRUE(s.append(a.data(), a.size()));
        f.cutAfter = cut;
        s.append(b.data(), b.size());
        f.cutAfter = 0;
        // after the restart: still the first record, and saving goes on
        RecStore s2;
        ASSERT_TRUE(s2.begin(&f));
        std::string out;
        ASSERT_TRUE(s2.latest(out)) << "cut " << cut;
        EXPECT_EQ(out, a) << "cut " << cut;
        ASSERT_TRUE(s2.append(b.data(), b.size())) << "cut " << cut;
        EXPECT_EQ(latest_after_boot(f), b) << "cut " << cut;
    }
}

TEST(RecStore, PowerCutDuringEraseIsRepaired) {
    NorSim   f(32 * 1024);
    RecStore s;
    ASSERT_TRUE(s.begin(&f));
    for (int i = 0; i < 40; i++) ASSERT_TRUE(s.append(rec(i).data(), rec(i).size()));
    // half of sector 0 erased, then the power went
    memset(&f.mem[0], 0xFF, 2048);
    RecStore s2;
    ASSERT_TRUE(s2.begin(&f));
    std::string out;
    ASSERT_TRUE(s2.latest(out));
    EXPECT_EQ(out, rec(39));
    EXPECT_TRUE(s2.has_dirty());  // sector 0 is erased again later
    while (s2.erase_one()) {}
    EXPECT_EQ(latest_after_boot(f), rec(39));
}

TEST(RecStore, OldFileSystemJunkIsNotARecord) {
    // a fresh partition over what used to be LittleFS blocks
    NorSim f(64 * 1024, 0x00);
    for (size_t i = 0; i < f.mem.size(); i++) f.mem[i] = uint8_t(i * 7 + (i >> 9));
    // even the magic at a page start does not make a record without the CRC
    f.mem[4096] = 'R'; f.mem[4097] = 'P'; f.mem[4098] = 'C'; f.mem[4099] = '1';
    RecStore s;
    ASSERT_TRUE(s.begin(&f));
    std::string out;
    EXPECT_FALSE(s.latest(out));
    EXPECT_EQ(s.free_pages(), 0u);
    EXPECT_FALSE(s.append("x", 1));  // no room until erased
    ASSERT_TRUE(s.erase_one());
    ASSERT_TRUE(s.append(rec(5).data(), rec(5).size()));
    EXPECT_EQ(latest_after_boot(f), rec(5));
}

TEST(RecStore, LongRecordsTakeSeveralPagesInOneSector) {
    NorSim      f(32 * 1024);
    RecStore    s;
    std::string big(1000, 'p');
    ASSERT_TRUE(s.begin(&f));
    for (int i = 0; i < 30; i++) {
        std::string r = big + std::to_string(i);
        if (!s.fits(r.size())) {
            ASSERT_TRUE(s.erase_one());
        }
        ASSERT_TRUE(s.append(r.data(), r.size()));
        EXPECT_EQ(latest_after_boot(f), r);
    }
    std::string tooBig(RecStore::MAX_LEN + 1, 'x');
    EXPECT_FALSE(s.append(tooBig.data(), tooBig.size()));
}

TEST(RecStore, FailedWriteMovesToTheNextSector) {
    NorSim   f(32 * 1024);
    RecStore s;
    ASSERT_TRUE(s.begin(&f));
    ASSERT_TRUE(s.append(rec(1).data(), rec(1).size()));
    f.cutAfter = 5;  // the next program fails; the retry goes to sector 1
    EXPECT_FALSE(s.append(rec(2).data(), rec(2).size()));
    f.cutAfter = 0;
    EXPECT_EQ(latest_after_boot(f), rec(1));
    ASSERT_TRUE(s.append(rec(3).data(), rec(3).size()));
    EXPECT_EQ(latest_after_boot(f), rec(3));
}
