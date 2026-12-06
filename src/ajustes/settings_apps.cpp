#include "settings_apps.h"
#include "ajustes.h"
#include "../comum/idioma.h"
#include <shellapi.h>
#include <algorithm>
#include <cwctype>
#include <utility>

namespace settings_apps {
namespace {

constexpr wchar_t kUninstallKey[] = L"SOFTWARE\\Microsoft\\Windows\\CurrentVersion\\Uninstall";
HANDLE g_uninstallProcess = nullptr;

std::wstring ReadText(HKEY key, const wchar_t* name) {
    DWORD bytes = 0;
    constexpr DWORD types = RRF_RT_REG_SZ | RRF_RT_REG_EXPAND_SZ;
    if (RegGetValueW(key, nullptr, name, types, nullptr, nullptr, &bytes) != ERROR_SUCCESS ||
        bytes < sizeof(wchar_t) || bytes > 128 * 1024) return {};
    std::wstring value(bytes / sizeof(wchar_t), L'\0');
    if (RegGetValueW(key, nullptr, name, types, nullptr, value.data(), &bytes) != ERROR_SUCCESS) return {};
    value.resize(wcslen(value.c_str()));
    return value;
}

DWORD ReadNumber(HKEY key, const wchar_t* name) {
    DWORD value = 0, bytes = sizeof(value);
    if (RegGetValueW(key, nullptr, name, RRF_RT_REG_DWORD, nullptr, &value, &bytes) != ERROR_SUCCESS) return 0;
    return value;
}

std::wstring Expand(const std::wstring& value) {
    DWORD needed = ExpandEnvironmentStringsW(value.c_str(), nullptr, 0);
    if (!needed || needed > 32768) return {};
    std::wstring expanded(needed, L'\0');
    DWORD written = ExpandEnvironmentStringsW(value.c_str(), expanded.data(), needed);
    if (!written || written > needed) return {};
    expanded.resize(written - 1);
    return expanded;
}

bool CommandParts(const std::wstring& raw, std::wstring& file, std::wstring& args) {
    const std::wstring command = Expand(raw);
    const size_t start = command.find_first_not_of(L" \t");
    if (start == std::wstring::npos) return false;

    size_t end = 0;
    if (command[start] == L'"') {
        end = command.find(L'"', start + 1);
        if (end == std::wstring::npos) return false;
        file = command.substr(start + 1, end - start - 1);
        ++end;
    } else {
        std::wstring lower = command;
        for (auto& ch : lower) ch = (wchar_t)towlower(ch);
        end = lower.find(L".exe", start);
        while (end != std::wstring::npos && end + 4 < command.size() && !iswspace(command[end + 4]))
            end = lower.find(L".exe", end + 4);
        if (end == std::wstring::npos) return false;
        end += 4;
        file = command.substr(start, end - start);
    }

    if (file.size() < 7 || !iswalpha(file[0]) || file[1] != L':' || file[2] != L'\\' ||
        _wcsicmp(file.c_str() + file.size() - 4, L".exe") ||
        (end < command.size() && !iswspace(command[end]))) return false;
    const DWORD attributes = GetFileAttributesW(file.c_str());
    if (attributes == INVALID_FILE_ATTRIBUTES || (attributes & FILE_ATTRIBUTE_DIRECTORY)) return false;
    args = command.substr(end);
    return true;
}

bool SameApp(const App& a, const App& b) {
    return !_wcsicmp(a.name.c_str(), b.name.c_str()) &&
           !_wcsicmp(a.publisher.c_str(), b.publisher.c_str()) &&
           !_wcsicmp(a.version.c_str(), b.version.c_str()) &&
           !_wcsicmp(a.productCode.c_str(), b.productCode.c_str()) &&
           !_wcsicmp(a.uninstallFile.c_str(), b.uninstallFile.c_str()) &&
           !_wcsicmp(a.uninstallArgs.c_str(), b.uninstallArgs.c_str());
}

void ReadRegistry(HKEY root, REGSAM view, std::vector<App>& apps) {
    HKEY entries = nullptr;
    if (RegOpenKeyExW(root, kUninstallKey, 0, KEY_READ | view, &entries) != ERROR_SUCCESS) return;
    for (DWORD index = 0; ; ++index) {
        wchar_t id[512]{};
        DWORD length = ARRAYSIZE(id);
        const LONG status = RegEnumKeyExW(entries, index, id, &length, nullptr, nullptr, nullptr, nullptr);
        if (status == ERROR_NO_MORE_ITEMS) break;
        if (status == ERROR_MORE_DATA) continue;
        if (status != ERROR_SUCCESS) break;

        HKEY entry = nullptr;
        if (RegOpenKeyExW(entries, id, 0, KEY_READ | view, &entry) != ERROR_SUCCESS) continue;
        if (ReadNumber(entry, L"SystemComponent") || ReadNumber(entry, L"NoRemove") ||
            !ReadText(entry, L"ParentKeyName").empty()) {
            RegCloseKey(entry);
            continue;
        }

        App app;
        app.name = ReadText(entry, L"DisplayName");
        app.publisher = ReadText(entry, L"Publisher");
        app.version = ReadText(entry, L"DisplayVersion");
        app.sizeKiB = ReadNumber(entry, L"EstimatedSize");
        const std::wstring command = ReadText(entry, L"UninstallString");
        const bool isMsi = ReadNumber(entry, L"WindowsInstaller") != 0;
        GUID product{};
        if (isMsi && length == 38 && SUCCEEDED(CLSIDFromString(id, &product))) {
            app.productCode = id;
            app.canUninstall = true;
        } else if (!command.empty()) {
            app.canUninstall = CommandParts(command, app.uninstallFile, app.uninstallArgs);
        }
        RegCloseKey(entry);

        if (app.name.empty()) continue;
        if (std::none_of(apps.begin(), apps.end(), [&](const App& other) { return SameApp(app, other); }))
            apps.push_back(std::move(app));
    }
    RegCloseKey(entries);
}

std::wstring ErrorText(DWORD error) {
    LPWSTR systemMessage = nullptr;
    const DWORD flags = FORMAT_MESSAGE_ALLOCATE_BUFFER | FORMAT_MESSAGE_FROM_SYSTEM | FORMAT_MESSAGE_IGNORE_INSERTS;
    if (!FormatMessageW(flags, nullptr, error, 0, (LPWSTR)&systemMessage, 0, nullptr) || !systemMessage)
        return std::to_wstring(error);
    std::wstring text = systemMessage;
    LocalFree(systemMessage);
    while (!text.empty() && iswspace(text.back())) text.pop_back();
    return text.empty() ? std::to_wstring(error) : text;
}

}  // namespace

std::vector<App> Installed() {
    std::vector<App> apps;
    for (REGSAM view : { KEY_WOW64_64KEY, KEY_WOW64_32KEY }) {
        ReadRegistry(HKEY_LOCAL_MACHINE, view, apps);
        ReadRegistry(HKEY_CURRENT_USER, view, apps);
    }
    std::stable_sort(apps.begin(), apps.end(), [](const App& a, const App& b) {
        return CompareStringOrdinal(a.name.c_str(), -1, b.name.c_str(), -1, TRUE) == CSTR_LESS_THAN;
    });
    return apps;
}

bool Uninstall(const App& app) {
    if (!app.canUninstall) return false;
    if (g_uninstallProcess) {
        const DWORD state = WaitForSingleObject(g_uninstallProcess, 0);
        if (state == WAIT_TIMEOUT) {
            aj::Notice(L"Desinstalação em andamento", L"Aguarde a desinstalação atual terminar antes de iniciar outra.", L"");
            return false;
        }
        CloseHandle(g_uninstallProcess);
        g_uninstallProcess = nullptr;
    }

    std::wstring details = app.name;
    if (!app.publisher.empty()) { details += L"\n"; details += Tr(L"Editor"); details += L": " + app.publisher; }
    if (!app.version.empty()) { details += L"\n"; details += Tr(L"Versão"); details += L": " + app.version; }
    if (!aj::Confirm(L"Desinstalar aplicativo", L"Tem certeza de que deseja desinstalar este aplicativo?", details,
                     L"Desinstalar", L"Cancelar")) return false;

    std::wstring file = app.uninstallFile;
    std::wstring args = app.uninstallArgs;
    if (!app.productCode.empty()) {
        wchar_t system[MAX_PATH]{};
        const UINT length = GetSystemDirectoryW(system, ARRAYSIZE(system));
        if (!length || length >= ARRAYSIZE(system)) {
            aj::Notice(L"Desinstalar aplicativo", L"Não foi possível iniciar o desinstalador.", L"");
            return false;
        }
        file = std::wstring(system) + L"\\msiexec.exe";
        args = L"/x " + app.productCode;
    }

    SHELLEXECUTEINFOW run{ sizeof(run) };
    run.fMask = SEE_MASK_NOCLOSEPROCESS | SEE_MASK_FLAG_NO_UI;
    run.hwnd = aj::Window();
    run.lpVerb = L"open";
    run.lpFile = file.c_str();
    run.lpParameters = args.c_str();
    run.nShow = SW_SHOWNORMAL;
    if (!ShellExecuteExW(&run)) {
        const DWORD error = GetLastError();
        if (error != ERROR_CANCELLED)
            aj::Notice(L"Desinstalar aplicativo", L"Não foi possível iniciar o desinstalador.", ErrorText(error));
        return false;
    }
    if (run.hProcess) g_uninstallProcess = run.hProcess;
    return true;
}

}  // namespace settings_apps
