// RecStore.cpp - see RecStore.h
#include "RecStore.h"
#include <cstring>

uint32_t RecStore::crc32(uint32_t crc, const void* data, size_t n) {
    const uint8_t* p = static_cast<const uint8_t*>(data);
    crc              = ~crc;
    while (n--) {
        crc ^= *p++;
        for (int k = 0; k < 8; k++) {
            crc = (crc >> 1) ^ (0xEDB88320u & (0u - (crc & 1u)));
        }
    }
    return ~crc;
}

static uint32_t rd32(const uint8_t* p) {
    return uint32_t(p[0]) | uint32_t(p[1]) << 8 | uint32_t(p[2]) << 16 | uint32_t(p[3]) << 24;
}
static void wr32(uint8_t* p, uint32_t v) {
    p[0] = uint8_t(v);
    p[1] = uint8_t(v >> 8);
    p[2] = uint8_t(v >> 16);
    p[3] = uint8_t(v >> 24);
}

// a newer than b, allowing for the counter wrapping
static bool newer(uint32_t a, uint32_t b) {
    return int32_t(a - b) > 0;
}

bool RecStore::page_erased(uint32_t page) const {
    uint8_t buf[PAGE];
    if (!_f->read(page * PAGE, buf, PAGE)) {
        return false;
    }
    for (uint32_t i = 0; i < PAGE; i++) {
        if (buf[i] != 0xFF) {
            return false;
        }
    }
    return true;
}

bool RecStore::sector_erased(uint32_t sec) const {
    for (uint32_t p = 0; p < PER_SEC; p++) {
        if (!page_erased(sec * PER_SEC + p)) {
            return false;
        }
    }
    return true;
}

bool RecStore::read_record(uint32_t page, uint32_t& seq, uint32_t& len, std::string* payload) const {
    uint8_t h[HDR];
    if (!_f->read(page * PAGE, h, HDR) || rd32(h) != MAGIC) {
        return false;
    }
    seq = rd32(h + 4);
    len = uint32_t(h[8]) | uint32_t(h[9]) << 8;
    if (len > MAX_LEN || (page % PER_SEC) + pages_for(len) > PER_SEC) {
        return false;
    }
    std::string body(len, '\0');
    if (len && !_f->read(page * PAGE + HDR, &body[0], len)) {
        return false;
    }
    uint32_t crc = crc32(0, h + 4, 8);
    crc          = crc32(crc, body.data(), len);
    if (crc != rd32(h + 12)) {
        return false;
    }
    if (payload) {
        *payload = std::move(body);
    }
    return true;
}

bool RecStore::begin(RecFlash* f) {
    _f       = nullptr;
    _have    = false;
    _seq     = 0;
    _wp      = 0;
    _erases  = 0;
    _appends = 0;
    if (!f || f->size() < 2 * SECTOR) {
        return false;
    }
    _f       = f;
    _sectors = f->size() / SECTOR;
    _clean.assign(_sectors, false);
    for (uint32_t s = 0; s < _sectors; s++) {
        _clean[s] = sector_erased(s);
        if (_clean[s]) {
            continue;
        }
        uint32_t p = 0;
        while (p < PER_SEC) {
            uint32_t seq, len;
            uint32_t page = s * PER_SEC + p;
            if (read_record(page, seq, len, nullptr)) {
                if (!_have || newer(seq, _seq)) {
                    _have    = true;
                    _seq     = seq;
                    _curPage = page;
                }
                p += pages_for(len);
            } else {
                p++;  // erased, a torn record or junk
            }
        }
    }
    if (_have) {
        uint32_t seq, len;
        read_record(_curPage, seq, len, nullptr);
        _wp = (_curPage + pages_for(len)) % pages();
    }
    return true;
}

bool RecStore::latest(std::string& out) const {
    if (!_f || !_have) {
        return false;
    }
    uint32_t seq, len;
    return read_record(_curPage, seq, len, &out);
}

// Pages [page, page + need) erased and in one sector.
bool RecStore::find_room(uint32_t need, uint32_t& page) const {
    uint32_t cur = _wp / PER_SEC;
    uint32_t off = _wp % PER_SEC;
    if (off && off + need <= PER_SEC) {
        bool all = true;
        for (uint32_t p = 0; p < need && all; p++) {
            all = page_erased(_wp + p);
        }
        if (all) {
            page = _wp;
            return true;
        }
    }
    // The next erased sector, starting with the current one when the write
    // position is at its start.
    for (uint32_t i = off ? 1 : 0; i < _sectors; i++) {
        uint32_t s = (cur + i) % _sectors;
        if (_clean[s]) {
            page = s * PER_SEC;
            return true;
        }
    }
    return false;
}

bool RecStore::fits(uint32_t len) const {
    uint32_t page;
    return _f && len <= MAX_LEN && find_room(pages_for(len), page);
}

bool RecStore::append(const char* data, uint32_t len) {
    if (!_f || len > MAX_LEN) {
        return false;
    }
    const uint32_t need = pages_for(len);
    for (int attempt = 0; attempt < 2; attempt++) {
        uint32_t page;
        if (!find_room(need, page)) {
            return false;
        }
        std::vector<uint8_t> buf(HDR + len, 0xFF);
        uint32_t             seq = _have ? _seq + 1 : 1;
        wr32(&buf[0], MAGIC);
        wr32(&buf[4], seq);
        buf[8] = uint8_t(len);
        buf[9] = uint8_t(len >> 8);
        if (len) {
            memcpy(&buf[HDR], data, len);
        }
        uint32_t crc = crc32(0, &buf[4], 8);
        crc          = crc32(crc, data, len);
        wr32(&buf[12], crc);

        uint32_t s = page / PER_SEC;
        _clean[s]  = false;
        _wp        = (page + need) % pages();
        bool     wrote = _f->write(page * PAGE, buf.data(), uint32_t(buf.size()));
        uint32_t rseq, rlen;
        if (wrote && read_record(page, rseq, rlen, nullptr) && rseq == seq) {
            _have    = true;
            _seq     = seq;
            _curPage = page;
            _appends++;
            return true;
        }
        // Did not read back (a worn or disturbed page): the rest of this
        // sector is not trusted any more; try the next erased sector once.
        _wp = ((s + 1) % _sectors) * PER_SEC;
    }
    return false;
}

uint32_t RecStore::free_pages() const {
    if (!_f) {
        return 0;
    }
    uint32_t cur  = _wp / PER_SEC;
    uint32_t off  = _wp % PER_SEC;
    uint32_t free = 0;
    for (uint32_t s = 0; s < _sectors; s++) {
        if (_clean[s]) {
            free += PER_SEC;
        }
    }
    if (off && !_clean[cur]) {
        free += PER_SEC - off;  // the rest of the sector being written (written in order)
    }
    return free;
}

uint32_t RecStore::interval_factor() const {
    uint32_t f = free_pages(), n = pages();
    if (2 * f >= n) {
        return 1;
    }
    if (4 * f >= n) {
        return 2;
    }
    if (8 * f >= n) {
        return 4;
    }
    return 8;
}

bool RecStore::has_dirty() const {
    if (!_f) {
        return false;
    }
    uint32_t cur = _wp / PER_SEC;
    bool     off = _wp % PER_SEC;
    for (uint32_t s = 0; s < _sectors; s++) {
        if (_clean[s] || (_have && s == _curPage / PER_SEC) || (off && s == cur)) {
            continue;
        }
        return true;
    }
    return false;
}

bool RecStore::erase_one() {
    if (!_f) {
        return false;
    }
    uint32_t cur = _wp / PER_SEC;
    bool     off = _wp % PER_SEC;
    // nearest ahead of the write position first: that is where the next records go
    for (uint32_t i = 0; i < _sectors; i++) {
        uint32_t s = (cur + i) % _sectors;
        if (_clean[s] || (_have && s == _curPage / PER_SEC) || (off && s == cur)) {
            continue;
        }
        bool done = _f->erase(s * SECTOR, SECTOR) && sector_erased(s);
        _clean[s] = done;
        _erases++;
        return done;
    }
    return false;
}
