#pragma once
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <string>
#include <vector>

namespace settings_apps {

struct App {
    std::wstring name;
    std::wstring publisher;
    std::wstring version;
    std::wstring productCode;
    std::wstring uninstallFile;
    std::wstring uninstallArgs;
    ULONGLONG sizeKiB = 0;
    bool canUninstall = false;
};

// Desktop applications registered in the Windows uninstall registry (both registry views).
std::vector<App> Installed();

// Prompts for confirmation, then starts the registered uninstaller. Windows/UAC and the
// uninstaller retain their own confirmation and elevation behavior.
bool Uninstall(const App& app);

}  // namespace settings_apps
