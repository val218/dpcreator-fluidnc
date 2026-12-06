// Host test driver for FluidNC/src/DpcUp/DpcUpSender (the R3's DPC-UP/1 sender):
// talks to a fake device (test_sender.py) over stdin/stdout.
//   sender_main <image> <sha256 hex> <sig hex> <version> [abort_at_pct]
#include "DpcUp/DpcUpSender.h"
#include <cstdio>
#include <cstring>
#include <fstream>
#include <poll.h>
#include <unistd.h>
#include <vector>

int main(int argc, char** argv) {
    std::ifstream        f(argv[1], std::ios::binary);
    std::vector<uint8_t> img((std::istreambuf_iterator<char>(f)), {});
    DpcUp::Io            io;
    io.write = [](const uint8_t* b, size_t n) { (void)!write(1, b, n); };
    io.read  = [](uint8_t* b, size_t n, uint32_t w) -> size_t {
        pollfd p { 0, POLLIN, 0 };
        if (poll(&p, 1, (int)w) <= 0) return 0;
        ssize_t k = read(0, b, n);
        return k > 0 ? (size_t)k : 0;
    };
    DpcUp::Link link(io);
    std::string h;
    bool        hok = link.hello(h);
    fprintf(stderr, "HELLO %d %s\n", hok, h.c_str());
    DpcUp::Image im;
    im.size = img.size(), im.devType = 2, im.hw = "TC1-A", im.version = argv[4];
    std::string sha, sig;
    DpcUp::unhex(argv[2], sha);
    DpcUp::unhex(argv[3], sig);
    memcpy(im.sha256, sha.data(), 32);
    im.sigDer = sig;
    im.readAt = [&](uint32_t off, uint8_t* b, size_t n) { memcpy(b, img.data() + off, n); return n; };
    int         abortAt = argc > 5 ? atoi(argv[5]) : -1, pct = 0;
    std::string err;
    bool        ok = DpcUp::transfer(
        link, im, 4096, [&](const DpcUp::Progress& p) { pct = p.total ? p.done * 100 / p.total : 0; }, [&] { return abortAt >= 0 && pct >= abortAt; },
        err);
    fprintf(stderr, "RESULT %d %s\n", ok, err.c_str());
    if (ok) {
        uint8_t z = 0;
        link.send(DpcUp::REBOOT, &z, 1);
    }
    return ok ? 0 : 1;
}
