// The "jobrec" data partition (job recovery record) for RecStore (see Driver/recflash.h).
#include "Driver/recflash.h"
#include "RecStore.h"
#include "esp_partition.h"

namespace {
    // Data partition subtype for the record: one of the "custom" subtypes
    // (0x40-0xFE). The table (FluidNC/ld/esp32s3/app3M_spiffs9M_16MB.csv) uses
    // the same number.
    const esp_partition_subtype_t REC_SUBTYPE = esp_partition_subtype_t(0x40);

    bool _hold = false;

    class PartitionFlash : public RecFlash {
        const esp_partition_t* _p;

    public:
        explicit PartitionFlash(const esp_partition_t* p) : _p(p) {}
        uint32_t size() override { return _p->size / RecStore::SECTOR * RecStore::SECTOR; }
        bool     read(uint32_t off, void* buf, uint32_t n) override { return esp_partition_read(_p, off, buf, n) == ESP_OK; }
        bool     write(uint32_t off, const void* buf, uint32_t n) override { return esp_partition_write(_p, off, buf, n) == ESP_OK; }
        bool     erase(uint32_t off, uint32_t n) override { return esp_partition_erase_range(_p, off, n) == ESP_OK; }
    };
}

void recflash_hold() {
    _hold = true;
}

RecFlash* recflash_open() {
    if (_hold) {
        return nullptr;
    }
    const esp_partition_t* p = esp_partition_find_first(ESP_PARTITION_TYPE_DATA, REC_SUBTYPE, "jobrec");
    if (!p) {
        return nullptr;
    }
    static PartitionFlash f(p);
    return &f;
}
