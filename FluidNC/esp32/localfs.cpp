#include "Driver/localfs.h"
#include "Driver/spiffs.h"    // spiffs_format
#include "Driver/littlefs.h"  // littlefs_format
#include "Driver/recflash.h"  // recflash_hold
#include "FluidPath.h"
#include <cstddef>  // NULL
#include <cstring>
#include <string>
#include "string_util.h"
#include "Config.h"
#include "esp_partition.h"
#include "Logging.h"

const char* spiffsName      = "spiffs";
const char* spiffsPartition = "spiffs";
const char* spiffsPrefix    = "/spiffs";

const char* littlefsName      = "littlefs";
const char* littlefsPartition = "littlefs";
const char* littlefsPrefix    = "/littlefs";

bool createme = false;

// A LittleFS that does not mount must not be formatted when the partition
// table was just changed under it: the 16 MB R3 layout used to give the file
// system 9.9 MB and now gives the last 1 MB to the job recovery record
// ("recovery", right after it). LittleFS cannot shrink, so a 9.9 MB file
// system refuses to mount in 8.9 MB - and formatting it would lose
// config.yaml. So: a partition that still holds a LittleFS (its superblock
// name "littlefs" sits at byte 8 of block 0 or 1) with the recovery partition
// right behind it is left alone. Any other mount failure formats, as before.
static bool littlefs_wont_fit(const char* label) {
    const esp_partition_t* fs  = esp_partition_find_first(ESP_PARTITION_TYPE_DATA, ESP_PARTITION_SUBTYPE_ANY, label);
    const esp_partition_t* rec = esp_partition_find_first(ESP_PARTITION_TYPE_DATA, esp_partition_subtype_t(0x40), "recovery");
    if (!fs || !rec || fs->address + fs->size != rec->address) {
        return false;
    }
    for (uint32_t block = 0; block < 2; block++) {
        char magic[8];
        if (esp_partition_read(fs, block * 4096 + 8, magic, sizeof(magic)) == ESP_OK && memcmp(magic, "littlefs", 8) == 0) {
            return true;
        }
    }
    return false;
}

bool localfs_mount() {
    SD.prefix = "/sd";

    if (spiffs_mount(spiffsPartition, false) == ESP_OK) {
        LocalFS.prefix = spiffsPrefix;
        return true;
    }
    // Mount LittleFS, create if necessary
    if (littlefs_mount(littlefsPartition) == ESP_OK || littlefs_mount(spiffsPartition) == ESP_OK) {
        LocalFS.prefix = littlefsPrefix;
        return true;
    }
    if (littlefs_wont_fit(littlefsPartition) || littlefs_wont_fit(spiffsPartition)) {
        recflash_hold();
        log_error("The local file system was made for a larger partition: not mounted, nothing erased");
        log_error("Flash r3-16m-merged-flash.bin from the flash page (it backs up config.yaml first),");
        log_error("or put back the previous r3-16m-partitions.bin at 0x8000: every file is still there");
        log_error("($LocalFS/Format makes a new, empty file system instead)");
        return false;
    }
    if (littlefs_mount(littlefsPartition, true) == ESP_OK || littlefs_mount(spiffsPartition, true) == ESP_OK) {
        LocalFS.prefix = littlefsPrefix;
        return true;
    }
    log_error("Cannot mount or create a local filesystem");
    return false;
}

void localfs_unmount() {
    if (LocalFS.prefix == spiffsPrefix) {
        spiffs_unmount();
        return;
    }
    if (LocalFS.prefix == littlefsPrefix) {
        littlefs_unmount();
        return;
    }
    LocalFS.prefix = "";
}

bool localfs_format(std::string fsname) {
    if (fsname != "format" || fsname != LocalFS.name) {
        fsname = littlefsName;  // Default to littlefs
    }
    if (fsname == spiffsName) {
        localfs_unmount();
        if (spiffs_format(spiffsPartition) == ESP_OK) {
            if (spiffs_mount(spiffsPartition) == ESP_OK) {
                LocalFS.prefix = spiffsPrefix;
                return false;
            }
        }
    }
    if (fsname == littlefsName) {
        localfs_unmount();
        // First try to create a LittleFS filesystm in a partition named "littlefs"
        if (littlefs_format(littlefsPartition) == ESP_OK) {
            if (littlefs_mount(littlefsPartition) == ESP_OK) {
                LocalFS.prefix = littlefsPrefix;
                return false;
            }
        }
        // Failing that, try to create it in a partition named "spiffs".
        // This is due to a quirk of ESP-IDF history.
        if (littlefs_format(spiffsPartition) == ESP_OK) {
            if (littlefs_mount(spiffsPartition) == ESP_OK) {
                LocalFS.prefix = littlefsPrefix;
                return false;
            }
        }
        localfs_mount();
        return true;
    }
    LocalFS.prefix = "";
    return true;
}

uint64_t localfs_size() {
    std::error_code ec;

    auto space = std::filesystem::space(LocalFS.prefix, ec);
    if (ec) {
        return 0;
    }
    return space.capacity;
}
