// RecStore.h - the job recovery record in a flash partition of its own.
//
// Why: a LittleFS rewrite of the record now and then erases a 4 KB block,
// and while the flash erases, nothing but IRAM code runs - the step segment
// buffer is not refilled and can run empty (R3 Monitor, Dec 2026: saves of
// 176-296 ms, one underrun each). Here a save only programs pages that were
// erased earlier (well under 1 ms); erasing is done separately, when the
// machine stands still (Recovery.cpp decides when).
//
// Layout: the partition is a ring of 4 KB sectors, each of 16 pages of 256
// bytes. A record takes one or more whole pages, never across a sector
// boundary:
//   0  magic   u32  'RPC1'
//   4  seq     u32  grows with every record; the highest valid one is current
//   8  len     u16  payload bytes
//   10 spare   u16  0xFFFF
//   12 crc     u32  CRC-32 of bytes 4..11 and the payload
//   16 payload
// A record cut short by a power cut fails its CRC and is skipped (the one
// before it stays current). A page is written to only when all of its bytes
// read 0xFF.
#pragma once
#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

// The flash under the store (esp32: the "recovery" partition; host: a file).
class RecFlash {
public:
    virtual ~RecFlash() = default;
    virtual uint32_t size()                                          = 0;  // bytes, whole sectors
    virtual bool     read(uint32_t off, void* buf, uint32_t n)       = 0;
    virtual bool     write(uint32_t off, const void* buf, uint32_t n) = 0;  // only clears bits
    virtual bool     erase(uint32_t off, uint32_t n)                 = 0;  // sector aligned
};

class RecStore {
public:
    static const uint32_t SECTOR  = 4096;
    static const uint32_t PAGE    = 256;
    static const uint32_t PER_SEC = SECTOR / PAGE;
    static const uint32_t HDR     = 16;
    static const uint32_t MAGIC   = 0x31435052;  // "RPC1"
    static const uint32_t MAX_LEN = SECTOR - HDR;

    // Scans the partition: finds the newest record and the erased sectors.
    bool begin(RecFlash* f);
    bool ok() const { return _f != nullptr; }

    // The newest valid record's payload; false when there is none.
    bool latest(std::string& out) const;

    // Writes a record into erased pages; false (nothing written) when there
    // is no room without an erase - see need_erase() / erase_one().
    bool append(const char* data, uint32_t len);

    // Room for a record of len bytes without erasing first?
    bool fits(uint32_t len) const;

    // Erases one used sector (the next one ahead of the write position that
    // holds nothing current). false: nothing to erase. Takes 25-300 ms.
    bool erase_one();
    bool has_dirty() const;

    // Pages that can still be written without an erase.
    uint32_t free_pages() const;
    uint32_t pages() const { return _sectors * PER_SEC; }

    // How much to stretch the save interval as the erased room runs low:
    // 1 while at least half is free, 2 from a quarter, 4 from an eighth, 8 below.
    uint32_t interval_factor() const;

    uint32_t erases() const { return _erases; }
    uint32_t appends() const { return _appends; }
    uint32_t seq() const { return _seq; }

    static uint32_t crc32(uint32_t crc, const void* data, size_t n);

private:
    RecFlash*         _f       = nullptr;
    uint32_t          _sectors = 0;
    std::vector<bool> _clean;          // sector all 0xFF
    uint32_t          _wp      = 0;    // next page to write
    bool              _have    = false;
    uint32_t          _seq     = 0;    // newest valid record
    uint32_t          _curPage = 0;    // its first page
    uint32_t          _erases  = 0;
    uint32_t          _appends = 0;

    uint32_t pages_for(uint32_t len) const { return (HDR + len + PAGE - 1) / PAGE; }
    bool     page_erased(uint32_t page) const;
    bool     sector_erased(uint32_t sec) const;
    bool     read_record(uint32_t page, uint32_t& seq, uint32_t& len, std::string* payload) const;
    bool     find_room(uint32_t need, uint32_t& page) const;
};
