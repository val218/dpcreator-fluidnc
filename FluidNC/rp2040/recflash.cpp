// RP2040 / RP2350: no recovery partition; the record stays in the local file system.
#include "Driver/recflash.h"

void recflash_hold() {}

RecFlash* recflash_open() {
    return nullptr;
}
