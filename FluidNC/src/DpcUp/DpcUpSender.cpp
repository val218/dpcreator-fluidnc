// Copyright (c) 2026 - dpCREATOR
// Use of this source code is governed by a GPLv3 license that can be found in the LICENSE file.

#include "DpcUpSender.h"

#include <esp_heap_caps.h>  // the transfer buffers live in PSRAM

#include <cstdlib>
#include <cstring>

namespace DpcUp {

    const char* statusName(int st) {
        static const char* const N[] = { "OK",           "BUSY",        "BAD_SIZE",          "BAD_OFFSET",         "FLASH_ERROR", "HASH_MISMATCH",
                                         "SIG_INVALID", "WRONG_DEVICE", "DOWNGRADE_REFUSED", "NOT_IN_UPDATE_MODE", "INTERNAL" };
        if (st < 0) {
            return "TIMEOUT";
        }
        return st < (int)(sizeof(N) / sizeof(N[0])) ? N[st] : "UNKNOWN";
    }

    const char* stateName(State s) {
        switch (s) {
            case State::Checking:
                return "checking";
            case State::WaitingDevice:
                return "waiting_device";
            case State::Erasing:
                return "erasing";
            case State::Sending:
                return "sending";
            case State::Verifying:
                return "verifying";
            case State::Rebooting:
                return "rebooting";
            case State::Done:
                return "done";
            case State::Failed:
                return "failed";
            case State::RolledBack:
                return "rolled_back";
        }
        return "?";
    }

    // The transfer buffers (about 17 KB) sat in internal RAM all the time,
    // for a pendant or IO16 update that runs a few minutes a year. They are
    // now taken from PSRAM the first time an update needs them (R3.1,
    // 18 Dec 2026). nullptr only if PSRAM and internal RAM are both out:
    // the caller then fails the transfer cleanly.
    template <typename T>
    static T* psram_buf(size_t count) {
        void* p = heap_caps_malloc(count * sizeof(T), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        if (!p) {
            p = heap_caps_malloc(count * sizeof(T), MALLOC_CAP_8BIT);
        }
        return static_cast<T*>(p);
    }

    uint32_t crc32(const uint8_t* p, size_t n) {
        static uint32_t* t = nullptr;
        if (!t) {
            uint32_t* nt = psram_buf<uint32_t>(256);
            if (nt) {
                for (uint32_t i = 0; i < 256; i++) {
                    uint32_t c = i;
                    for (int k = 0; k < 8; k++) {
                        c = c & 1 ? 0xEDB88320u ^ (c >> 1) : c >> 1;
                    }
                    nt[i] = c;
                }
                t = nt;
            }
        }
        uint32_t c = 0xFFFFFFFFu;
        if (t) {
            while (n--) {
                c = t[(c ^ *p++) & 0xFF] ^ (c >> 8);
            }
        } else {  // no memory for the table: bitwise, same result
            while (n--) {
                c ^= *p++;
                for (int k = 0; k < 8; k++) {
                    c = c & 1 ? 0xEDB88320u ^ (c >> 1) : c >> 1;
                }
            }
        }
        return c ^ 0xFFFFFFFFu;
    }

    // ---- SHA-256 (FIPS 180-4)
    static const uint32_t K256[64] = {
        0x428a2f98, 0x71374491, 0xb5c0fbcf, 0xe9b5dba5, 0x3956c25b, 0x59f111f1, 0x923f82a4, 0xab1c5ed5, 0xd807aa98, 0x12835b01, 0x243185be,
        0x550c7dc3, 0x72be5d74, 0x80deb1fe, 0x9bdc06a7, 0xc19bf174, 0xe49b69c1, 0xefbe4786, 0x0fc19dc6, 0x240ca1cc, 0x2de92c6f, 0x4a7484aa,
        0x5cb0a9dc, 0x76f988da, 0x983e5152, 0xa831c66d, 0xb00327c8, 0xbf597fc7, 0xc6e00bf3, 0xd5a79147, 0x06ca6351, 0x14292967, 0x27b70a85,
        0x2e1b2138, 0x4d2c6dfc, 0x53380d13, 0x650a7354, 0x766a0abb, 0x81c2c92e, 0x92722c85, 0xa2bfe8a1, 0xa81a664b, 0xc24b8b70, 0xc76c51a3,
        0xd192e819, 0xd6990624, 0xf40e3585, 0x106aa070, 0x19a4c116, 0x1e376c08, 0x2748774c, 0x34b0bcb5, 0x391c0cb3, 0x4ed8aa4a, 0x5b9cca4f,
        0x682e6ff3, 0x748f82ee, 0x78a5636f, 0x84c87814, 0x8cc70208, 0x90befffa, 0xa4506ceb, 0xbef9a3f7, 0xc67178f2,
    };
    static inline uint32_t ror(uint32_t x, int n) { return (x >> n) | (x << (32 - n)); }
    void Sha256::reset() {
        static const uint32_t H0[8] = { 0x6a09e667, 0xbb67ae85, 0x3c6ef372, 0xa54ff53a, 0x510e527f, 0x9b05688c, 0x1f83d9ab, 0x5be0cd19 };
        memcpy(_h, H0, sizeof(_h));
        _len = 0, _n = 0;
    }
    void Sha256::block(const uint8_t* b) {
        uint32_t w[64];
        for (int i = 0; i < 16; i++) {
            w[i] = (uint32_t)b[4 * i] << 24 | b[4 * i + 1] << 16 | b[4 * i + 2] << 8 | b[4 * i + 3];
        }
        for (int i = 16; i < 64; i++) {
            uint32_t s0 = ror(w[i - 15], 7) ^ ror(w[i - 15], 18) ^ (w[i - 15] >> 3);
            uint32_t s1 = ror(w[i - 2], 17) ^ ror(w[i - 2], 19) ^ (w[i - 2] >> 10);
            w[i]        = w[i - 16] + s0 + w[i - 7] + s1;
        }
        uint32_t a = _h[0], b2 = _h[1], c = _h[2], d = _h[3], e = _h[4], f = _h[5], g = _h[6], h = _h[7];
        for (int i = 0; i < 64; i++) {
            uint32_t t1 = h + (ror(e, 6) ^ ror(e, 11) ^ ror(e, 25)) + ((e & f) ^ (~e & g)) + K256[i] + w[i];
            uint32_t t2 = (ror(a, 2) ^ ror(a, 13) ^ ror(a, 22)) + ((a & b2) ^ (a & c) ^ (b2 & c));
            h = g, g = f, f = e, e = d + t1, d = c, c = b2, b2 = a, a = t1 + t2;
        }
        _h[0] += a, _h[1] += b2, _h[2] += c, _h[3] += d, _h[4] += e, _h[5] += f, _h[6] += g, _h[7] += h;
    }
    void Sha256::update(const uint8_t* p, size_t n) {
        _len += n;
        while (n) {
            size_t k = 64 - _n < n ? 64 - _n : n;
            memcpy(_buf + _n, p, k);
            _n += k, p += k, n -= k;
            if (_n == 64) {
                block(_buf);
                _n = 0;
            }
        }
    }
    void Sha256::finish(uint8_t out[32]) {
        uint64_t bits = _len * 8;
        uint8_t  pad  = 0x80;
        update(&pad, 1);
        uint8_t z = 0;
        while (_n != 56) {
            update(&z, 1);
        }
        uint8_t L[8];
        for (int i = 0; i < 8; i++) {
            L[i] = bits >> (56 - 8 * i);
        }
        update(L, 8);
        for (int i = 0; i < 8; i++) {
            out[4 * i] = _h[i] >> 24, out[4 * i + 1] = _h[i] >> 16, out[4 * i + 2] = _h[i] >> 8, out[4 * i + 3] = _h[i];
        }
        reset();
    }

    std::string hex(const uint8_t* p, size_t n) {
        static const char* H = "0123456789abcdef";
        std::string        s;
        for (size_t i = 0; i < n; i++) {
            s += H[p[i] >> 4], s += H[p[i] & 15];
        }
        return s;
    }
    bool unhex(const std::string& s, std::string& out) {
        out.clear();
        if (s.size() % 2) {
            return false;
        }
        auto d = [](char c) { return c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 : c >= 'A' && c <= 'F' ? c - 'A' + 10 : -1; };
        for (size_t i = 0; i < s.size(); i += 2) {
            int a = d(s[i]), b = d(s[i + 1]);
            if (a < 0 || b < 0) {
                return false;
            }
            out += (char)(a * 16 + b);
        }
        return true;
    }
    bool unbase64(const std::string& s, std::string& out) {
        out.clear();
        uint32_t acc = 0;
        int      bits = 0;
        for (char c : s) {
            int v = c >= 'A' && c <= 'Z' ? c - 'A' : c >= 'a' && c <= 'z' ? c - 'a' + 26 : c >= '0' && c <= '9' ? c - '0' + 52 : c == '+' || c == '-' ? 62 : c == '/' || c == '_' ? 63 : c == '=' ? -2 : -1;
            if (v == -2) {
                break;
            }
            if (v < 0) {
                return false;
            }
            acc = acc << 6 | v, bits += 6;
            if (bits >= 8) {
                bits -= 8;
                out += (char)(acc >> bits);
            }
        }
        return !out.empty();
    }

    size_t cobsEncode(const uint8_t* in, size_t n, uint8_t* out) {
        size_t  o = 1, codeAt = 0;
        uint8_t code = 1;
        for (size_t i = 0; i < n; i++) {
            if (in[i] == 0) {
                out[codeAt] = code, code = 1, codeAt = o++;
            } else {
                out[o++] = in[i];
                if (++code == 0xFF) {
                    out[codeAt] = code, code = 1, codeAt = o++;
                }
            }
        }
        out[codeAt] = code;
        out[o++]    = 0;
        return o;
    }

    size_t cobsDecode(const uint8_t* in, size_t n, uint8_t* out, size_t outMax) {
        size_t o = 0, i = 0;
        while (i < n) {
            uint8_t code = in[i++];
            if (!code) {
                return 0;
            }
            for (uint8_t k = 1; k < code; k++) {
                if (i >= n || o >= outMax) {
                    return 0;
                }
                out[o++] = in[i++];
            }
            if (code != 0xFF && i < n) {
                if (o >= outMax) {
                    return 0;
                }
                out[o++] = 0;
            }
        }
        return o;
    }

    bool parseVersion(const char* s, uint32_t v[4]) {
        v[3] = 0;
        for (int i = 0; i < 3; i++) {
            if (*s < '0' || *s > '9') {
                return false;
            }
            char*         e;
            unsigned long x = strtoul(s, &e, 10);
            if (e - s > 9) {
                return false;
            }
            v[i] = (uint32_t)x;
            s    = e;
            if (i < 2) {
                if (*s != '.') {
                    return false;
                }
                ++s;
            }
        }
        if (!*s) {
            return true;
        }
        if (strncmp(s, "-dpc.", 5)) {
            return false;
        }
        s += 5;
        if (*s < '0' || *s > '9') {
            return false;
        }
        char*         e;
        unsigned long x = strtoul(s, &e, 10);
        if (*e || e - s > 9) {
            return false;
        }
        v[3] = (uint32_t)x;
        return true;
    }

    int compareVersions(const uint32_t a[4], const uint32_t b[4]) {
        for (int i = 0; i < 4; i++) {
            if (a[i] != b[i]) {
                return a[i] < b[i] ? -1 : 1;
            }
        }
        return 0;
    }

    std::string field(const std::string& kv, const char* key) {
        std::string k = std::string(key) + "=";
        size_t      p = 0;
        while ((p = kv.find(k, p)) != std::string::npos) {
            if (p == 0 || kv[p - 1] == ' ' || kv[p - 1] == '[') {
                size_t s = p + k.size(), e = kv.find_first_of(" ]", s);
                return kv.substr(s, e == std::string::npos ? std::string::npos : e - s);
            }
            p += k.size();
        }
        return "";
    }

    // ---- Link
    void Link::send(uint8_t type, const uint8_t* p, size_t n) {
        static uint8_t* f   = nullptr;
        static uint8_t* out = nullptr;
        if (!f) {
            f = psram_buf<uint8_t>(4200);
        }
        if (!out) {
            out = psram_buf<uint8_t>(4240);
        }
        if (!f || !out || n > 4096 + 4) {
            return;  // the request then times out and the transfer fails cleanly
        }
        ++_seq;
        f[0] = type, f[1] = _seq & 0xFF, f[2] = _seq >> 8, f[3] = n & 0xFF, f[4] = n >> 8;
        if (n) {
            memcpy(f + 5, p, n);
        }
        uint32_t c = crc32(f, 5 + n);
        f[5 + n] = c, f[6 + n] = c >> 8, f[7 + n] = c >> 16, f[8 + n] = c >> 24;
        size_t k = cobsEncode(f, 9 + n, out);
        _io.write(out, k);
    }

    bool Link::readFrame(uint8_t& type, uint16_t& seq, std::string& payload, uint32_t timeoutMs) {
        static uint8_t* frame = nullptr;
        if (!frame) {
            frame = psram_buf<uint8_t>(4200);
            if (!frame) {
                return false;
            }
        }
        uint8_t b[256];
        uint32_t       waited = 0;
        // the reader may return less than asked: read byte batches until a 0x00
        while (waited <= timeoutMs) {
            size_t n = _io.read(b, 1, 20);
            if (!n) {
                waited += 20;
                continue;
            }
            if (b[0] != 0) {
                if (_encLen < sizeof(_enc)) {
                    _enc[_encLen++] = b[0];
                } else {
                    _overflow = true;
                }
                continue;
            }
            size_t k = (_overflow || !_encLen) ? 0 : cobsDecode(_enc, _encLen, frame, 4200);
            _encLen = 0, _overflow = false;
            if (k < 9) {
                continue;  // noise / text: skipped
            }
            uint16_t len = frame[3] | frame[4] << 8;
            if ((size_t)len + 9 != k) {
                continue;
            }
            uint32_t c = frame[5 + len] | frame[6 + len] << 8 | frame[7 + len] << 16 | (uint32_t)frame[8 + len] << 24;
            if (c != crc32(frame, 5 + len)) {
                continue;
            }
            type = frame[0];
            seq  = frame[1] | frame[2] << 8;
            payload.assign((const char*)frame + 5, len);
            return true;
        }
        return false;
    }

    bool Link::request(uint8_t type, const uint8_t* p, size_t n, uint8_t expect, std::string& rsp, uint32_t timeoutMs, int tries) {
        for (int t = 0; t < tries; t++) {
            if (t == 0) {
                send(type, p, n);
            } else {
                // a retry: the same seq, so the device answers again without applying it twice
                --_seq;
                send(type, p, n);
            }
            uint8_t  rt;
            uint16_t rs;
            for (int k = 0; k < 4 && readFrame(rt, rs, rsp, timeoutMs); k++) {  // skip a late answer to an earlier request
                if (rs == _seq && rt == expect) {
                    return true;
                }
                if (rt == UPD_ABORT && rs == _seq) {
                    return false;
                }
            }
        }
        return false;
    }

    bool Link::hello(std::string& fields, uint32_t timeoutMs, int tries) {
        return request(HELLO_REQ, nullptr, 0, HELLO_RSP, fields, timeoutMs, tries);
    }

    // ---- transfer
    static void put32(uint8_t* p, uint32_t v) {
        p[0] = v, p[1] = v >> 8, p[2] = v >> 16, p[3] = v >> 24;
    }
    static uint32_t le32(const std::string& s, size_t at) {
        return s.size() < at + 4 ? 0
                                 : (uint8_t)s[at] | (uint8_t)s[at + 1] << 8 | (uint8_t)s[at + 2] << 16 | (uint32_t)(uint8_t)s[at + 3] << 24;
    }

    bool transfer(Link& link, const Image& img, uint16_t maxBlock, const std::function<void(const Progress&)>& progress,
                  const std::function<bool()>& abort, std::string& err) {
        Progress pr;
        pr.total = img.size;
        auto set = [&](State s, const std::string& d = "") {
            pr.state = s, pr.detail = d;
            if (progress) {
                progress(pr);
            }
        };
        if (maxBlock == 0 || maxBlock > 4096) {
            maxBlock = 4096;
        }
        // BEGIN: size, sha256, block, target, dev_type, hw, version
        uint8_t b[4 + 32 + 4 + 64];
        size_t  n = 0;
        put32(b, img.size), n = 4;
        memcpy(b + n, img.sha256, 32), n += 32;
        b[n++] = maxBlock & 0xFF, b[n++] = maxBlock >> 8, b[n++] = img.target, b[n++] = img.devType;
        if (img.hw.size() > 31 || img.version.size() > 31) {
            err = "hw / version too long";
            set(State::Failed, err);
            return false;
        }
        memcpy(b + n, img.hw.c_str(), img.hw.size() + 1), n += img.hw.size() + 1;
        memcpy(b + n, img.version.c_str(), img.version.size() + 1), n += img.version.size() + 1;
        set(State::Erasing);
        std::string rsp;
        if (!link.request(UPD_BEGIN, b, n, UPD_BEGIN_ACK, rsp, 30000) || rsp.empty()) {
            err = "the device did not answer (BEGIN)";
            set(State::Failed, err);
            return false;
        }
        if (rsp[0] != 0) {
            err = std::string("refused: ") + statusName((uint8_t)rsp[0]);
            set(State::Failed, err);
            return false;
        }
        uint32_t off = le32(rsp, 1);  // resume
        if (off > img.size) {
            off = 0;
        }
        static uint8_t* d = nullptr;
        if (!d) {
            d = psram_buf<uint8_t>(4 + 4096);
        }
        if (!d) {
            err = "no memory for the transfer";
            set(State::Failed, err);
            return false;
        }
        int badOffsets = 0;
        set(State::Sending);
        while (off < img.size) {
            if (abort && abort()) {
                uint8_t st = 0;
                link.request(UPD_ABORT, &st, 1, UPD_ABORT, rsp, 1000, 1);
                err = "aborted";
                set(State::Failed, err);
                return false;
            }
            size_t k = img.size - off < maxBlock ? img.size - off : maxBlock;
            put32(d, off);
            if (img.readAt(off, d + 4, k) != k) {
                err = "can't read the image file";
                set(State::Failed, err);
                return false;
            }
            if (!link.request(UPD_DATA, d, 4 + k, UPD_DATA_ACK, rsp, 1000) || rsp.empty()) {
                err = "the device stopped answering";
                set(State::Failed, err);
                return false;
            }
            uint8_t  st   = rsp[0];
            uint32_t next = le32(rsp, 1);
            if (st == 3 && next <= img.size && ++badOffsets < 5) {  // BAD_OFFSET: continue where the device is
                off = next;
                continue;
            }
            if (st != 0) {
                err = std::string("DATA: ") + statusName(st);
                set(State::Failed, err);
                return false;
            }
            off     = next;
            pr.done = off;
            set(State::Sending);
        }
        // END: the signature
        set(State::Verifying);
        if (img.sigDer.empty() || img.sigDer.size() > 72) {
            err = "no signature";
            set(State::Failed, err);
            return false;
        }
        uint8_t e[73];
        e[0] = (uint8_t)img.sigDer.size();
        memcpy(e + 1, img.sigDer.data(), img.sigDer.size());
        if (!link.request(UPD_END, e, 1 + img.sigDer.size(), UPD_END_ACK, rsp, 10000) || rsp.empty()) {
            err = "the device did not answer (END)";
            set(State::Failed, err);
            return false;
        }
        if (rsp[0] != 0) {
            err = std::string("END: ") + statusName((uint8_t)rsp[0]);
            set(State::Failed, err);
            return false;
        }
        return true;
    }

}  // namespace DpcUp
