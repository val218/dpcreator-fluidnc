#pragma once
// The flash partition that holds the job recovery record (RecStore.h).
// esp32: the data partition labelled "recovery" (16 MB R3 layout); host
// builds: a file next to the program. nullptr when there is none - recovery
// then keeps its record in the local file system, as before.
class RecFlash;
RecFlash* recflash_open();

// The local file system was not mounted because it was made for a larger
// partition than the table now gives it (an R3 moved from the old 16 MB
// layout by USB without its file system image). Its last blocks lie in the
// recovery partition: they are kept untouched so going back to the old
// partitions.bin finds every file again.
void recflash_hold();
