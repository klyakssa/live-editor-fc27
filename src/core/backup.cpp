#include "backup.h"
#include "log.h"

#include <bcrypt.h>
#include <shlobj.h>

#include <algorithm>
#include <cstdio>
#include <filesystem>
#include <stdexcept>

namespace fc::backup {
namespace {

constexpr uint64_t kMaxFile = 128ull * 1024 * 1024;
// FOLDERID_LocalAppData, объявлен здесь, чтобы не тянуть uuid.lib / initguid.
constexpr GUID kLocalAppData = {0xF1B32785, 0x6FBA, 0x4FCF, {0x9D, 0x55, 0x7B, 0x8E, 0x7F, 0x15, 0x70, 0x91}};

struct Handle {
    HANDLE h = INVALID_HANDLE_VALUE;
    ~Handle() { if (h != INVALID_HANDLE_VALUE) CloseHandle(h); }
};

std::wstring Join(const std::wstring& a, const std::wstring& b)
{
    if (a.empty()) return b;
    wchar_t last = a.back();
    return (last == L'\\' || last == L'/') ? a + b : a + L"\\" + b;
}

std::wstring FullPath(const std::wstring& path)
{
    DWORD size = GetFullPathNameW(path.c_str(), 0, nullptr, nullptr);
    if (size == 0) return path;
    std::wstring out(size, L'\0');
    size = GetFullPathNameW(path.c_str(), size, out.data(), nullptr);
    out.resize(size);
    return out;
}

bool IsDirectory(const std::wstring& path)
{
    DWORD attributes = GetFileAttributesW(path.c_str());
    return attributes != INVALID_FILE_ATTRIBUTES && (attributes & FILE_ATTRIBUTE_DIRECTORY);
}

bool IsFile(const std::wstring& path)
{
    DWORD attributes = GetFileAttributesW(path.c_str());
    return attributes != INVALID_FILE_ATTRIBUTES && !(attributes & FILE_ATTRIBUTE_DIRECTORY);
}

std::runtime_error Error(const std::string& text, const std::wstring& name = {})
{
    return std::runtime_error(name.empty() ? text : text + ": " + Narrow(name));
}

// Читает весь файл (не больше maxBytes байт, если limitIsError == false — просто обрезает).
std::vector<uint8_t> ReadFileBytes(const std::wstring& path, DWORD share, size_t maxBytes, bool limitIsError)
{
    Handle file;
    file.h = CreateFileW(path.c_str(), GENERIC_READ, share, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file.h == INVALID_HANDLE_VALUE) {
        DWORD error = GetLastError();
        throw Error(error == ERROR_SHARING_VIOLATION ? "Файл занят другой программой, повторите позже" : "Не удалось открыть файл",
                    path);
    }
    LARGE_INTEGER size{};
    if (!GetFileSizeEx(file.h, &size)) throw Error("Не удалось прочитать файл", path);
    uint64_t total = static_cast<uint64_t>(size.QuadPart);
    if (total > maxBytes) {
        if (limitIsError) throw std::runtime_error("Неожиданный размер сохранения.");
        total = maxBytes;
    }
    std::vector<uint8_t> data(static_cast<size_t>(total));
    size_t done = 0;
    while (done < data.size()) {
        DWORD got = 0;
        DWORD want = static_cast<DWORD>(std::min<size_t>(data.size() - done, 1u << 20));
        if (!ReadFile(file.h, data.data() + done, want, &got, nullptr)) throw Error("Не удалось прочитать файл", path);
        if (got == 0) break;
        done += got;
    }
    data.resize(done);
    return data;
}

void WriteFileBytes(const std::wstring& path, const std::vector<uint8_t>& data)
{
    Handle file;
    file.h = CreateFileW(path.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file.h == INVALID_HANDLE_VALUE) throw Error("Не удалось создать файл резервной копии", path);
    size_t done = 0;
    while (done < data.size()) {
        DWORD written = 0;
        DWORD want = static_cast<DWORD>(std::min<size_t>(data.size() - done, 1u << 20));
        if (!WriteFile(file.h, data.data() + done, want, &written, nullptr) || written == 0)
            throw Error("Не удалось записать файл резервной копии", path);
        done += written;
    }
}

// ^(CmPlr|CmMgrC)\d+$
bool IsCareerName(const std::wstring& name)
{
    size_t prefix = name.starts_with(L"CmPlr") ? 5 : name.starts_with(L"CmMgrC") ? 6 : 0;
    if (prefix == 0 || name.size() == prefix) return false;
    return std::all_of(name.begin() + prefix, name.end(), [](wchar_t c) { return c >= L'0' && c <= L'9'; });
}

struct SaveFile {
    std::wstring path, name;
    FILETIME modified{};
};

// Порт SaveManager.List: сохранения карьеры, новые первыми.
std::vector<SaveFile> ListSaves(const std::wstring& gameRoot)
{
    std::vector<SaveFile> result;
    std::wstring settings = Join(gameRoot, L"settings");
    if (!IsDirectory(settings)) return result;
    WIN32_FIND_DATAW found{};
    HANDLE find = FindFirstFileW(Join(settings, L"Cm*").c_str(), &found);
    if (find == INVALID_HANDLE_VALUE) return result;
    std::vector<SaveFile> candidates;
    do {
        if (found.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) continue;
        std::wstring name = found.cFileName;
        if (IsCareerName(name)) candidates.push_back({Join(settings, name), name, found.ftLastWriteTime});
    } while (FindNextFileW(find, &found));
    FindClose(find);

    for (SaveFile& file : candidates) {
        std::vector<uint8_t> head = ReadFileBytes(file.path, FILE_SHARE_READ | FILE_SHARE_WRITE, 512, false);
        if (head.size() < 300 || memcmp(head.data(), "FBCHUNKS", 8) != 0) continue;
        result.push_back(std::move(file));
    }
    std::stable_sort(result.begin(), result.end(),
                     [](const SaveFile& a, const SaveFile& b) { return CompareFileTime(&a.modified, &b.modified) > 0; });
    return result;
}

std::string XmlAttribute(const std::string& text)
{
    std::string out;
    for (char c : text) {
        switch (c) {
        case '&': out += "&amp;"; break;
        case '<': out += "&lt;"; break;
        case '>': out += "&gt;"; break;
        case '"': out += "&quot;"; break;
        case '\r': out += "&#xD;"; break;
        case '\n': out += "&#xA;"; break;
        case '\t': out += "&#x9;"; break;
        default: out += c;
        }
    }
    return out;
}

// DateTime.UtcNow.ToString("o"): 2026-11-26T10:00:00.0000000Z
std::string UtcRoundTrip()
{
    FILETIME ft;
    GetSystemTimePreciseAsFileTime(&ft);
    ULARGE_INTEGER ticks;
    ticks.LowPart = ft.dwLowDateTime;
    ticks.HighPart = ft.dwHighDateTime;
    SYSTEMTIME t;
    FileTimeToSystemTime(&ft, &t);
    char text[64];
    _snprintf_s(text, sizeof(text), _TRUNCATE, "%04u-%02u-%02uT%02u:%02u:%02u.%07lluZ", t.wYear, t.wMonth, t.wDay, t.wHour,
                t.wMinute, t.wSecond, static_cast<unsigned long long>(ticks.QuadPart % 10000000ULL));
    return text;
}

std::wstring NewFolderName()
{
    SYSTEMTIME t;
    GetLocalTime(&t);
    uint8_t random[3] = {};
    if (!BCRYPT_SUCCESS(BCryptGenRandom(nullptr, random, sizeof(random), BCRYPT_USE_SYSTEM_PREFERRED_RNG)))
        throw std::runtime_error("Не удалось получить случайное имя папки резервной копии.");
    wchar_t text[64];
    _snwprintf_s(text, _countof(text), _TRUNCATE, L"%04u-%02u-%02u_%02u-%02u-%02u_%02x%02x%02x", t.wYear, t.wMonth, t.wDay,
                 t.wHour, t.wMinute, t.wSecond, random[0], random[1], random[2]);
    return text;
}

} // namespace

std::wstring DefaultGameRoot(const std::wstring& overlayDirectory)
{
    std::wstring config = Join(overlayDirectory, L"save-folder.txt");
    if (IsFile(config)) {
        try {
            std::vector<uint8_t> bytes = ReadFileBytes(config, FILE_SHARE_READ | FILE_SHARE_WRITE, 65536, false);
            std::string text(bytes.begin(), bytes.end());
            if (text.starts_with("\xEF\xBB\xBF")) text.erase(0, 3);
            text = text.substr(0, text.find_first_of("\r\n"));
            const char* blank = " \t\"";
            size_t first = text.find_first_not_of(blank), last = text.find_last_not_of(blank);
            std::wstring folder = first == std::string::npos ? std::wstring{} : Widen(text.substr(first, last - first + 1));
            if (!folder.empty() && IsDirectory(folder)) return folder;
        } catch (const std::exception&) {
            // нечитаемый save-folder.txt — как будто его нет
        }
    }
    PWSTR local = nullptr;
    std::wstring root;
    if (SUCCEEDED(SHGetKnownFolderPath(kLocalAppData, 0, nullptr, &local)) && local) root = local;
    CoTaskMemFree(local);
    return Join(root, L"EA SPORTS FC 27");
}

std::wstring Create(const std::wstring& gameRoot, const std::wstring& backupRoot, const std::string& reasonUtf8)
{
    struct Item {
        std::wstring path, name;
        const char* kind;
    };
    std::vector<Item> items;
    for (SaveFile& save : ListSaves(gameRoot)) items.push_back({save.path, save.name, "career"});
    std::wstring config = Join(gameRoot, L"fcsetup.ini");
    if (IsFile(config)) items.push_back({config, L"fcsetup.ini", "config"});
    if (items.empty())
        throw std::runtime_error("Сохранения и fcsetup.ini не найдены. Укажите папку EA SPORTS FC 27 в файле "
                                 "save-folder.txt рядом с оверлеем.");

    std::wstring folder = FullPath(Join(backupRoot, NewFolderName()));
    std::error_code ec;
    std::filesystem::create_directories(folder, ec);
    if (ec || !IsDirectory(folder)) throw Error("Не удалось создать папку резервной копии", folder);

    std::string manifest = "\xEF\xBB\xBF<?xml version=\"1.0\" encoding=\"utf-8\"?>\r\n<backup sourceRoot=\"" +
                           XmlAttribute(Narrow(FullPath(gameRoot))) + "\" reason=\"" + XmlAttribute(reasonUtf8) +
                           "\" createdUtc=\"" + UtcRoundTrip() + "\">\r\n";
    for (const Item& item : items) {
        // FILE_SHARE_READ без FILE_SHARE_WRITE: пока снимаем копию, писать в файл никто не может.
        std::vector<uint8_t> bytes = ReadFileBytes(item.path, FILE_SHARE_READ, kMaxFile, true);
        std::wstring destination = Join(folder, item.name);
        WriteFileBytes(destination, bytes);
        std::string hash = Sha256Hex(bytes);
        if (Sha256Hex(ReadFileBytes(destination, FILE_SHARE_READ, kMaxFile, true)) != hash)
            throw std::runtime_error("Не удалось проверить резервную копию.");
        manifest += "  <file name=\"" + XmlAttribute(Narrow(item.name)) + "\" kind=\"" + item.kind + "\" sha256=\"" + hash + "\" />\r\n";
    }
    manifest += "</backup>";
    WriteFileBytes(Join(folder, L"manifest.xml"), std::vector<uint8_t>(manifest.begin(), manifest.end()));
    return folder;
}

std::wstring FolderName(const std::wstring& folderPath)
{
    std::wstring path = folderPath;
    while (!path.empty() && (path.back() == L'\\' || path.back() == L'/')) path.pop_back();
    size_t slash = path.find_last_of(L"\\/");
    return slash == std::wstring::npos ? path : path.substr(slash + 1);
}

std::string Sha256Hex(const std::vector<uint8_t>& data)
{
    BCRYPT_ALG_HANDLE algorithm = nullptr;
    if (!BCRYPT_SUCCESS(BCryptOpenAlgorithmProvider(&algorithm, BCRYPT_SHA256_ALGORITHM, nullptr, 0)))
        throw std::runtime_error("Не удалось вычислить SHA-256.");
    uint8_t digest[32] = {};
    NTSTATUS status = BCryptHash(algorithm, nullptr, 0, const_cast<PUCHAR>(data.data()), static_cast<ULONG>(data.size()),
                                 digest, sizeof(digest));
    BCryptCloseAlgorithmProvider(algorithm, 0);
    if (!BCRYPT_SUCCESS(status)) throw std::runtime_error("Не удалось вычислить SHA-256.");
    static const char hex[] = "0123456789abcdef";
    std::string out;
    for (uint8_t b : digest) {
        out += hex[b >> 4];
        out += hex[b & 15];
    }
    return out;
}

} // namespace fc::backup
