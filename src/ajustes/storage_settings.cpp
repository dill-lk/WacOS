#include "storage_settings.h"
#include "ajustes.h"
#include "../comum/idioma.h"
#include <shlobj.h>
#include <shellapi.h>
#include <shlwapi.h>
#include <algorithm>
#include <climits>
#include <string>
#include <utility>
#include <vector>

namespace storage_settings {
namespace {

constexpr ULONGLONG kTicksPerDay = 24ULL * 60 * 60 * 10000000;
constexpr size_t kMaxCandidates = 20000;
constexpr unsigned kMaxDepth = 8;

struct Candidate {
    std::wstring path;
    ULONGLONG bytes = 0;
    ULONGLONG lastWrite = 0;
};

ULONGLONG FileTimeValue(const FILETIME& time) {
    return (ULONGLONG(time.dwHighDateTime) << 32) | time.dwLowDateTime;
}

std::wstring FormatSize(ULONGLONG bytes) {
    wchar_t text[64]{};
    if (StrFormatByteSizeW((LONGLONG)std::min<ULONGLONG>(bytes, LLONG_MAX), text, ARRAYSIZE(text))) return text;
    return std::to_wstring(bytes) + L" bytes";
}

bool LocalTempFolder(std::wstring& path) {
    PWSTR local = nullptr;
    if (FAILED(SHGetKnownFolderPath(FOLDERID_LocalAppData, KF_FLAG_DEFAULT, nullptr, &local)) || !local) return false;
    path = local;
    CoTaskMemFree(local);
    if (path.empty()) return false;
    if (path.back() != L'\\') path.push_back(L'\\');
    path += L"Temp";
    const DWORD attributes = GetFileAttributesW(path.c_str());
    return attributes != INVALID_FILE_ATTRIBUTES && (attributes & FILE_ATTRIBUTE_DIRECTORY) &&
           !(attributes & FILE_ATTRIBUTE_REPARSE_POINT);
}

void CollectOldFiles(const std::wstring& directory, ULONGLONG cutoff, unsigned depth,
                     std::vector<Candidate>& files, size_t& visited, bool& scanLimited) {
    if (depth > kMaxDepth || files.size() >= kMaxCandidates || visited >= kMaxCandidates * 4) {
        scanLimited = true;
        return;
    }
    std::wstring pattern = directory;
    if (!pattern.empty() && pattern.back() != L'\\') pattern.push_back(L'\\');
    pattern.push_back(L'*');

    WIN32_FIND_DATAW data{};
    HANDLE find = FindFirstFileW(pattern.c_str(), &data);
    if (find == INVALID_HANDLE_VALUE) {
        const DWORD error = GetLastError();
        if (error != ERROR_FILE_NOT_FOUND && error != ERROR_PATH_NOT_FOUND) scanLimited = true;
        return;
    }
    do {
        if (!wcscmp(data.cFileName, L".") || !wcscmp(data.cFileName, L"..")) continue;
        if (++visited >= kMaxCandidates * 4) { scanLimited = true; break; }
        if (files.size() >= kMaxCandidates) { scanLimited = true; break; }
        const DWORD attrs = data.dwFileAttributes;
        if (attrs & FILE_ATTRIBUTE_REPARSE_POINT) continue;  // never follow junctions or symlinks

        std::wstring path = directory;
        if (!path.empty() && path.back() != L'\\') path.push_back(L'\\');
        path += data.cFileName;
        if (path.size() >= 32760) continue;

        if (attrs & FILE_ATTRIBUTE_DIRECTORY) {
            CollectOldFiles(path, cutoff, depth + 1, files, visited, scanLimited);
            continue;
        }
        if (attrs & (FILE_ATTRIBUTE_SYSTEM | FILE_ATTRIBUTE_READONLY)) continue;
        const ULONGLONG lastWrite = FileTimeValue(data.ftLastWriteTime);
        if (lastWrite >= cutoff) continue;
        const ULONGLONG bytes = (ULONGLONG(data.nFileSizeHigh) << 32) | data.nFileSizeLow;
        files.push_back({ std::move(path), bytes, lastWrite });
    } while (FindNextFileW(find, &data));
    if (!scanLimited && GetLastError() != ERROR_NO_MORE_FILES) scanLimited = true;
    FindClose(find);
}

std::vector<Candidate> OldUserTempFiles(bool& folderAvailable, bool& scanLimited, int minimumAgeDays,
                                        ULONGLONG& cutoff) {
    folderAvailable = false;
    scanLimited = false;
    cutoff = 0;
    std::wstring root;
    if (!LocalTempFolder(root)) return {};
    folderAvailable = true;

    FILETIME now{};
    GetSystemTimeAsFileTime(&now);
    const ULONGLONG current = FileTimeValue(now);
    const ULONGLONG age = ULONGLONG(minimumAgeDays) * kTicksPerDay;
    cutoff = current > age ? current - age : 0;
    std::vector<Candidate> files;
    size_t visited = 0;
    CollectOldFiles(root, cutoff, 0, files, visited, scanLimited);
    return files;
}

bool StillEligible(const Candidate& file, ULONGLONG cutoff) {
    WIN32_FILE_ATTRIBUTE_DATA current{};
    if (!GetFileAttributesExW(file.path.c_str(), GetFileExInfoStandard, &current)) return false;
    if (current.dwFileAttributes & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT |
                                    FILE_ATTRIBUTE_SYSTEM | FILE_ATTRIBUTE_READONLY)) return false;
    const ULONGLONG lastWrite = FileTimeValue(current.ftLastWriteTime);
    const ULONGLONG bytes = (ULONGLONG(current.nFileSizeHigh) << 32) | current.nFileSizeLow;
    return lastWrite == file.lastWrite && lastWrite < cutoff && bytes == file.bytes;
}

}  // namespace

RecycleBinInfo QueryRecycleBin() {
    SHQUERYRBINFO info{ sizeof(info) };
    if (FAILED(SHQueryRecycleBinW(nullptr, &info))) return {};
    return { true, (ULONGLONG)std::max<LONGLONG>(LONGLONG{ 0 }, info.i64NumItems),
             (ULONGLONG)std::max<LONGLONG>(LONGLONG{ 0 }, info.i64Size) };
}

bool EmptyRecycleBin() {
    const RecycleBinInfo info = QueryRecycleBin();
    if (!info.available) {
        aj::Notice(L"Lixeira", L"Não foi possível consultar a Lixeira.", L"");
        return false;
    }
    if (!info.items) {
        aj::Notice(L"Lixeira", L"A Lixeira está vazia.", L"");
        return false;
    }

    // Do not pass SHERB_NOCONFIRMATION: the Windows shell must ask before permanent deletion.
    const HRESULT result = SHEmptyRecycleBinW(aj::Window(), nullptr, SHERB_NOSOUND);
    if (FAILED(result)) {
        aj::Notice(L"Lixeira", L"Falha ao limpar a Lixeira.", L"");
        return false;
    }
    return true;
}

bool CleanOldUserTempFiles(int minimumAgeDays) {
    const int days = std::clamp(minimumAgeDays, 1, 365);
    bool folderAvailable = false, scanLimited = false;
    ULONGLONG cutoff = 0;
    const auto files = OldUserTempFiles(folderAvailable, scanLimited, days, cutoff);
    if (!folderAvailable) {
        aj::Notice(L"Limpar arquivos temporários", L"Não foi possível abrir a pasta temporária deste usuário.", L"");
        return false;
    }
    if (files.empty()) {
        if (scanLimited)
            aj::Notice(L"Limpar arquivos temporários", L"Busca limitada por segurança.", L"Arquivos temporários adicionais podem permanecer.");
        else
            aj::Notice(L"Limpar arquivos temporários", L"Nenhum arquivo temporário antigo foi encontrado.", L"");
        return false;
    }

    ULONGLONG estimated = 0;
    for (const auto& file : files) estimated += file.bytes;
    std::wstring content = Tr(L"Somente arquivos mais antigos que o limite escolhido são considerados. Pastas e arquivos que o Windows não consegue remover são mantidos.");
    content += L"\n\n";
    content += Tr(L"Idade mínima: ");
    content += std::to_wstring(days);
    content += L" ";
    content += Tr(L"dias");
    content += L"\n\n";
    content += Tr(L"Arquivos encontrados: ");
    content += std::to_wstring(files.size());
    content += L"\n";
    content += Tr(L"Espaço estimado: ");
    content += FormatSize(estimated);
    if (scanLimited) {
        content += L"\n\n";
        content += Tr(L"Busca limitada por segurança.");
        content += L" ";
        content += Tr(L"Arquivos temporários adicionais podem permanecer.");
    }
    if (!aj::Confirm(L"Limpar arquivos temporários", L"Remover os arquivos temporários encontrados?", content,
                     L"Limpar", L"Cancelar")) return false;

    ULONGLONG removedBytes = 0;
    size_t removedCount = 0;
    for (const auto& file : files) {
        // Do not delete a path if it changed after the preview was built or the user confirmed.
        if (StillEligible(file, cutoff) && DeleteFileW(file.path.c_str())) {
            ++removedCount;
            removedBytes += file.bytes;
        }
    }

    if (!removedCount) {
        aj::Notice(L"Limpar arquivos temporários", L"Nenhum arquivo pôde ser removido.",
                   L"Os arquivos mudaram desde a prévia, estão em uso ou o acesso foi negado.");
        return false;
    }
    std::wstring result = Tr(L"Arquivos removidos: ") + std::to_wstring(removedCount);
    result += L"\n";
    result += Tr(L"Espaço liberado: ");
    result += FormatSize(removedBytes);
    if (removedCount < files.size()) {
        result += L"\n\n";
        result += Tr(L"Alguns arquivos mudaram, estão em uso ou o acesso foi negado; foram mantidos.");
    }
    if (scanLimited) {
        result += L"\n\n";
        result += Tr(L"Busca limitada por segurança.");
        result += L" ";
        result += Tr(L"Arquivos temporários adicionais podem permanecer.");
    }
    aj::Notice(L"Arquivos temporários removidos", L"A limpeza terminou.", result);
    return true;
}

}  // namespace storage_settings
