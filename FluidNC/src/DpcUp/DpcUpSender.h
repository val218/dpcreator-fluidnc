// Copyright (c) 2026 - dpCREATOR
// Use of this source code is governed by a GPLv3 license that can be found in the LICENSE file.

// DPC-UP/1 sender (docs/DPC-UP.md): the R3's side of an update of a UART
// device (pendant, IO16). Portable: no ESP-IDF or FluidNC dependencies, so the
// host test runs it against the pendant's real receiver.
#pragma once
#include <cstddef>
#include <cstdint>
#include <functional>
#include <string>

namespace DpcUp {

    // Frame types and status codes (section 3)
    enum : uint8_t {
        HELLO_REQ = 0x01, HELLO_RSP = 0x02, UPD_BEGIN = 0x10, UPD_BEGIN_ACK = 0x11, UPD_DATA = 0x12, UPD_DATA_ACK = 0x13,
        UPD_END = 0x14, UPD_END_ACK = 0x15, UPD_ABORT = 0x16, REBOOT = 0x17, LOG = 0x18,
    };
    const char* statusName(int st);  // "BAD_OFFSET"...; "TIMEOUT" for -1

    uint32_t crc32(const uint8_t* p, size_t n);  // CRC-32/ISO-HDLC (zlib)

    // SHA-256, portable (the host build has no mbedTLS)
    class Sha256 {
    public:
        Sha256() { reset(); }
        void reset();
        void update(const uint8_t* p, size_t n);
        void finish(uint8_t out[32]);

    private:
        uint32_t _h[8];
        uint64_t _len;
        uint8_t  _buf[64];
        size_t   _n;
        void     block(const uint8_t* b);
    };
    std::string hex(const uint8_t* p, size_t n);
    bool        unhex(const std::string& s, std::string& out);  // false: not even-length hex
    bool        unbase64(const std::string& s, std::string& out);
    size_t   cobsEncode(const uint8_t* in, size_t n, uint8_t* out);  // out: n + n/254 + 2, ends with 0x00
    size_t   cobsDecode(const uint8_t* in, size_t n, uint8_t* out, size_t outMax);  // 0 = bad

    // Version (section 9): MAJOR.MINOR.PATCH[-dpc.N]
    bool parseVersion(const char* s, uint32_t v[4]);
    int  compareVersions(const uint32_t a[4], const uint32_t b[4]);

    // value of key in "k=v k=v" (HELLO fields), "" if missing
    std::string field(const std::string& kv, const char* key);

    struct Io {
        std::function<void(const uint8_t*, size_t)>              write;
        std::function<size_t(uint8_t*, size_t, uint32_t waitMs)> read;  // 0 on timeout
    };

    struct Image {
        uint32_t                                                  size = 0;
        uint8_t                                                   sha256[32];
        std::string                                               version, hw;
        uint8_t                                                   devType = 0;
        uint8_t                                                   target  = 0;  // 0 app, 1 recovery app
        std::function<size_t(uint32_t off, uint8_t* buf, size_t n)> readAt;     // the image bytes
        std::string                                               sigDer;       // DER, <= 72 bytes
    };

    enum class State : uint8_t { Checking, WaitingDevice, Erasing, Sending, Verifying, Rebooting, Done, Failed, RolledBack };
    const char* stateName(State s);

    // One binary session: requests with retries (stop-and-wait, section 3).
    class Link {
    public:
        explicit Link(const Io& io) : _io(io) {}
        // a request; the answer's payload in rsp. false: no answer after the retries
        bool request(uint8_t type, const uint8_t* p, size_t n, uint8_t expect, std::string& rsp, uint32_t timeoutMs, int tries = 5);
        void send(uint8_t type, const uint8_t* p, size_t n);  // no answer expected (REBOOT)
        bool hello(std::string& fields, uint32_t timeoutMs = 500, int tries = 3);

    private:
        const Io& _io;
        uint16_t  _seq = 0;
        uint8_t   _enc[4200];
        size_t    _encLen = 0;
        bool      _overflow = false;
        bool      readFrame(uint8_t& type, uint16_t& seq, std::string& payload, uint32_t timeoutMs);
    };

    struct Progress {
        State       state = State::Checking;
        uint32_t    done = 0, total = 0;
        std::string detail;  // error / status name
    };

    // The transfer after the device said [DPC:UPDATE OK] (or is in recovery
    // mode): BEGIN, DATA (resume aware), END. REBOOT is sent separately.
    // `abort` is polled between frames. true: END_ACK OK.
    bool transfer(Link& link, const Image& img, uint16_t maxBlock, const std::function<void(const Progress&)>& progress,
                  const std::function<bool()>& abort, std::string& err);

}  // namespace DpcUp
