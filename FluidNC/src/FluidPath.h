#pragma once

#include <filesystem>
#include <string_view>
#include <memory>
#include "Driver/localfs.h"

namespace stdfs = std::filesystem;

struct Volume {
    const char* name;
    std::string prefix;
};
extern Volume SD;
extern Volume LocalFS;

// dpCREATOR: after a failed mount the card counts as absent, and SD access
// fails at once (no card init, no lock) until sd_check_async() ($SD/Mount)
// finds one. True while absent or while that check runs.
bool sd_unavailable();
int  sd_users();  // files / listings on the SD card open now (approximate, for reports)
// $SD/Mount: look for a card again, in the background; false if there is no
// SD card in the config. The result is logged ("SD card: found" / "none").
bool sd_check_async();

// Helper class to manage SD card mount/unmount lifecycle
class SDMountState {
public:
    SDMountState();
    ~SDMountState();
};

class FluidPath : public stdfs::path {
private:
    FluidPath(const std::string_view name, const Volume& fs, std::error_code*);

    std::shared_ptr<SDMountState> _sd_mount_state;
    bool                          _isSD = false;

public:
    FluidPath(const std::string_view name, const Volume& fs, std::error_code& ec) noexcept : FluidPath(name, fs, &ec) {}
    FluidPath(const std::string_view name, const Volume& fs) : FluidPath(name, fs, nullptr) {}

    ~FluidPath() = default;

    FluidPath() = default;

    FluidPath(const FluidPath& o) = default;             // copy
    FluidPath(FluidPath&& o) = default;                  // move
    FluidPath& operator=(const FluidPath& o) = default;  // copy assignment
    FluidPath& operator=(FluidPath&& o) = default;       // move assignment

    // true if there is something after the mount name.
    // /localfs/foo -> true,  /localfs -> false
    bool hasTail() { return ++(++begin()) != end(); }

    static const std::string canonPath(const std::string_view filename, const Volume& defaultFs);
};

#include <Print.h>
inline Print& operator<<(Print& lhs, FluidPath path) {
    lhs.print(path.string().c_str());
    return lhs;
}
