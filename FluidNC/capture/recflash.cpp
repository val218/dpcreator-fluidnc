// Host builds: the recovery partition is a file, native_recovery.bin, in the
// working directory, behaving like NOR flash (a write only clears bits, an
// erase sets a sector back to 0xFF). Created erased, 1 MB like the R3's
// partition. FLUIDNC_RECPART=0 leaves it out (recovery then uses the local
// file system, as a board without the partition does); FLUIDNC_RECPART=<KB>
// sets its size.
#include "Driver/recflash.h"
#include "RecStore.h"
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>

namespace {
    bool _hold = false;

    class FileFlash : public RecFlash {
        FILE*    _f    = nullptr;
        uint32_t _size = 0;

    public:
        bool open(const char* path, uint32_t size) {
            _size = size;
            _f    = fopen(path, "r+b");
            if (_f) {
                fseek(_f, 0, SEEK_END);
                long have = ftell(_f);
                if (have == long(size)) {
                    return true;
                }
                fclose(_f);
            }
            _f = fopen(path, "w+b");
            if (!_f) {
                return false;
            }
            std::vector<uint8_t> ff(RecStore::SECTOR, 0xFF);
            for (uint32_t o = 0; o < size; o += RecStore::SECTOR) {
                fwrite(ff.data(), 1, ff.size(), _f);
            }
            fflush(_f);
            return true;
        }
        uint32_t size() override { return _size; }
        bool     read(uint32_t off, void* buf, uint32_t n) override {
            if (off + n > _size || fseek(_f, long(off), SEEK_SET)) {
                return false;
            }
            return fread(buf, 1, n, _f) == n;
        }
        bool write(uint32_t off, const void* buf, uint32_t n) override {
            std::vector<uint8_t> cur(n);
            if (!read(off, cur.data(), n)) {
                return false;
            }
            const uint8_t* p = static_cast<const uint8_t*>(buf);
            for (uint32_t i = 0; i < n; i++) {
                cur[i] &= p[i];
            }
            if (fseek(_f, long(off), SEEK_SET) || fwrite(cur.data(), 1, n, _f) != n) {
                return false;
            }
            fflush(_f);
            return true;
        }
        bool erase(uint32_t off, uint32_t n) override {
            if (off % RecStore::SECTOR || n % RecStore::SECTOR || off + n > _size || fseek(_f, long(off), SEEK_SET)) {
                return false;
            }
            std::vector<uint8_t> ff(n, 0xFF);
            bool                 ok = fwrite(ff.data(), 1, n, _f) == n;
            fflush(_f);
            return ok;
        }
    };
}

void recflash_hold() {
    _hold = true;
}

RecFlash* recflash_open() {
    if (_hold) {
        return nullptr;
    }
    uint32_t    kb  = 1024;
    const char* env = getenv("FLUIDNC_RECPART");
    if (env) {
        kb = uint32_t(strtoul(env, nullptr, 10));
        if (kb == 0) {
            return nullptr;
        }
    }
    static FileFlash f;
    static bool      opened = f.open("native_recovery.bin", kb * 1024);
    return opened ? &f : nullptr;
}
