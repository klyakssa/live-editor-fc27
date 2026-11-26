#include "gamepath.h"

#include "../core/log.h"

#include <cstring>
#include <cwchar>

namespace fc::launcher {

namespace {

constexpr DWORD kMaxIniBytes = 1 << 20;

std::wstring Trim(const std::wstring& text, const wchar_t* chars = L" \t\r\n\x00A0\xFEFF")
{
    size_t first = text.find_first_not_of(chars);
    if (first == std::wstring::npos) return {};
    size_t last = text.find_last_not_of(chars);
    return text.substr(first, last - first + 1);
}

bool ReadAll(const std::wstring& path, std::string& bytes, DWORD& error)
{
    HANDLE file = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                              OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file == INVALID_HANDLE_VALUE) {
        error = GetLastError();
        return false;
    }
    LARGE_INTEGER size{};
    bool ok = GetFileSizeEx(file, &size) != 0;
    if (!ok) {
        error = GetLastError();
    } else if (size.QuadPart > kMaxIniBytes) {
        error = ERROR_FILE_TOO_LARGE;
        ok = false;
    } else {
        bytes.resize(static_cast<size_t>(size.QuadPart));
        DWORD got = 0;
        ok = bytes.empty() || (ReadFile(file, bytes.data(), static_cast<DWORD>(bytes.size()), &got, nullptr) && got == bytes.size());
        if (!ok) error = GetLastError();
    }
    CloseHandle(file);
    return ok;
}

std::wstring Decode(const std::string& bytes, UINT codePage, DWORD flags, bool& ok)
{
    ok = true;
    if (bytes.empty()) return {};
    int size = MultiByteToWideChar(codePage, flags, bytes.data(), static_cast<int>(bytes.size()), nullptr, 0);
    if (size <= 0) {
        ok = false;
        return {};
    }
    std::wstring out(static_cast<size_t>(size), L'\0');
    MultiByteToWideChar(codePage, flags, bytes.data(), static_cast<int>(bytes.size()), out.data(), size);
    return out;
}

std::wstring DecodeIni(const std::string& bytes, std::string& encoding)
{
    bool ok = false;
    if (bytes.size() >= 3 && static_cast<unsigned char>(bytes[0]) == 0xEF && static_cast<unsigned char>(bytes[1]) == 0xBB &&
        static_cast<unsigned char>(bytes[2]) == 0xBF) {
        encoding = "utf-8-bom";
        return Decode(bytes.substr(3), CP_UTF8, 0, ok);
    }
    if (bytes.size() >= 2 && static_cast<unsigned char>(bytes[0]) == 0xFF && static_cast<unsigned char>(bytes[1]) == 0xFE) {
        encoding = "utf-16le";
        std::wstring out((bytes.size() - 2) / sizeof(wchar_t), L'\0');
        if (!out.empty()) memcpy(out.data(), bytes.data() + 2, out.size() * sizeof(wchar_t));
        return out;
    }
    std::wstring text = Decode(bytes, CP_UTF8, MB_ERR_INVALID_CHARS, ok);
    if (ok) {
        encoding = "utf-8";
        return text;
    }
    encoding = "ansi";
    return Decode(bytes, CP_ACP, 0, ok);
}

bool IsAbsolute(const std::wstring& path)
{
    auto slash = [](wchar_t c) { return c == L'\\' || c == L'/'; };
    if (path.size() >= 3 && path[1] == L':' && slash(path[2])) return true;   // C:\...
    return path.size() >= 2 && slash(path[0]) && slash(path[1]);             // \\server\share, \\?\...
}

// Относительный путь — от baseDir; "\Games\FC27.exe" — от корня диска baseDir.
std::wstring ResolveAgainst(const std::wstring& path, const std::wstring& baseDir)
{
    if (path.empty()) return path;
    if (IsAbsolute(path)) return FullPath(path);
    if ((path[0] == L'\\' || path[0] == L'/') && baseDir.size() >= 2 && baseDir[1] == L':')
        return FullPath(baseDir.substr(0, 2) + path);
    if (path.size() >= 2 && path[1] == L':') return FullPath(path);   // "C:FC27.exe": оставляем Windows
    return FullPath(baseDir + L"\\" + path);
}

} // namespace

Settings LoadSettings(const std::wstring& exeDir)
{
    return LoadSettingsFile(exeDir + L"\\FC27LiveEditor.ini", exeDir);
}

Settings LoadSettingsFile(const std::wstring& iniPath, const std::wstring& baseDir)
{
    Settings s;
    s.iniPath = iniPath;
    std::string bytes;
    DWORD error = 0;
    if (!ReadAll(iniPath, bytes, error)) {
        Log("settings: cannot read %s: %lu, using defaults", Narrow(iniPath).c_str(), error);
        return s;
    }
    s.iniRead = true;
    const std::wstring text = DecodeIni(bytes, s.encoding);

    std::wstring section;
    bool havePath = false, haveWait = false;
    size_t pos = 0;
    while (pos <= text.size()) {
        size_t eol = text.find(L'\n', pos);
        if (eol == std::wstring::npos) eol = text.size();
        std::wstring line = Trim(text.substr(pos, eol - pos));
        pos = eol + 1;
        if (line.empty() || line[0] == L';' || line[0] == L'#') continue;
        if (line[0] == L'[') {
            size_t close = line.find(L']');
            section = Trim(close == std::wstring::npos ? line.substr(1) : line.substr(1, close - 1));
            continue;
        }
        size_t eq = line.find(L'=');
        if (eq == std::wstring::npos || _wcsicmp(section.c_str(), L"Game") != 0) continue;
        std::wstring key = Trim(line.substr(0, eq));
        std::wstring value = Trim(line.substr(eq + 1));
        if (!havePath && _wcsicmp(key.c_str(), L"Path") == 0) {
            havePath = true;
            // Кавычки по краям допускаются: Path="C:\...\FC27.exe". ';' внутри пути — часть пути.
            s.gamePath = ResolveAgainst(Trim(value, L" \t\""), baseDir);
        } else if (!haveWait && _wcsicmp(key.c_str(), L"WaitSeconds") == 0) {
            haveWait = true;
            std::wstring number = Trim(value.substr(0, value.find(L';')));
            wchar_t* end = nullptr;
            long wait = std::wcstol(number.c_str(), &end, 10);
            if (number.empty() || !end || *end != L'\0') {
                Log("settings: WaitSeconds='%s' is not a number, using %d", Narrow(value).c_str(), s.waitSeconds);
            } else {
                s.waitSeconds = wait < 10 ? 10 : (wait > 3600 ? 3600 : static_cast<int>(wait));
            }
        }
    }
    Log("settings: ini=%s encoding=%s path='%s' wait=%d", Narrow(s.iniPath).c_str(), s.encoding.c_str(),
        Narrow(s.gamePath).c_str(), s.waitSeconds);
    return s;
}

bool FileExists(const std::wstring& path)
{
    DWORD attributes = GetFileAttributesW(path.c_str());
    return attributes != INVALID_FILE_ATTRIBUTES && !(attributes & FILE_ATTRIBUTE_DIRECTORY);
}

std::wstring FullPath(const std::wstring& path)
{
    DWORD size = GetFullPathNameW(path.c_str(), 0, nullptr, nullptr);
    if (size == 0) return path;
    std::wstring out(size, L'\0');
    DWORD got = GetFullPathNameW(path.c_str(), size, out.data(), nullptr);
    if (got == 0 || got >= size) return path;
    out.resize(got);
    return out;
}

std::wstring DirectoryOf(const std::wstring& path)
{
    size_t slash = path.find_last_of(L"\\/");
    return slash == std::wstring::npos ? L"." : path.substr(0, slash);
}

std::wstring ResolveGamePath(const Settings& settings, const std::wstring& exeDir, std::vector<std::wstring>& tried)
{
    std::vector<std::wstring> candidates;
    if (!settings.gamePath.empty()) candidates.push_back(FullPath(settings.gamePath));
    candidates.push_back(exeDir + L"\\" + kGameExeName);
    candidates.push_back(kDefaultGamePath);
    for (const auto& candidate : candidates) {
        tried.push_back(candidate);
        bool found = FileExists(candidate);
        Log("game path candidate %s: %s", Narrow(candidate).c_str(), found ? "found" : "missing");
        if (found) return candidate;
    }
    return {};
}

} // namespace fc::launcher
