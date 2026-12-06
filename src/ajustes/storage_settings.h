#pragma once
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

namespace storage_settings {

struct RecycleBinInfo {
    bool available = false;
    ULONGLONG items = 0;
    ULONGLONG bytes = 0;
};

RecycleBinInfo QueryRecycleBin();

// Emptying the bin uses the Windows shell confirmation dialog.
bool EmptyRecycleBin();

// Deletes only regular files in the current user's LocalAppData\\Temp tree older than the
// selected age. Reparse points, system/read-only files, and files Windows cannot delete are skipped.
bool CleanOldUserTempFiles(int minimumAgeDays);

}  // namespace storage_settings
