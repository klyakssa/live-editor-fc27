#include "log.h"

#include <cstdarg>
#include <cstdio>
#include <mutex>

namespace fc {
namespace {
std::mutex g_lock;
std::wstring g_directory;
std::wstring g_diagnostic;

void AppendUtf8(const std::wstring& path, const std::string& line)
{
    HANDLE file = CreateFileW(path.c_str(), FILE_APPEND_DATA, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr,
                              OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file == INVALID_HANDLE_VALUE) return;
    DWORD written = 0;
    WriteFile(file, line.data(), static_cast<DWORD>(line.size()), &written, nullptr);
    CloseHandle(file);
}
} // namespace

std::wstring ModuleDir(HMODULE module)
{
    std::wstring path(MAX_PATH, L'\0');
    for (;;) {
        DWORD got = GetModuleFileNameW(module, path.data(), static_cast<DWORD>(path.size()));
        if (got == 0) return L".";
        if (got < path.size()) { path.resize(got); break; }
        path.resize(path.size() * 2);
    }
    size_t slash = path.find_last_of(L"\\/");
    return slash == std::wstring::npos ? L"." : path.substr(0, slash);
}

std::string Narrow(const std::wstring& text)
{
    if (text.empty()) return {};
    int size = WideCharToMultiByte(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), nullptr, 0, nullptr, nullptr);
    std::string out(size, '\0');
    WideCharToMultiByte(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), out.data(), size, nullptr, nullptr);
    return out;
}

std::wstring Widen(const std::string& text)
{
    if (text.empty()) return {};
    int size = MultiByteToWideChar(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), nullptr, 0);
    std::wstring out(size, L'\0');
    MultiByteToWideChar(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), out.data(), size);
    return out;
}

void LogInit(const std::wstring& directory, const std::wstring& diagnosticFileName)
{
    std::lock_guard<std::mutex> guard(g_lock);
    g_directory = directory;
    g_diagnostic = directory + L"\\" + diagnosticFileName;
}

const std::wstring& LogDirectory() { return g_directory; }

void Log(const char* format, ...)
{
    char text[2048];
    va_list args;
    va_start(args, format);
    int n = _vsnprintf_s(text, sizeof(text), _TRUNCATE, format, args);
    va_end(args);
    if (n < 0) n = static_cast<int>(strlen(text));

    SYSTEMTIME t;
    GetLocalTime(&t);
    char head[64];
    _snprintf_s(head, sizeof(head), _TRUNCATE, "%04u-%02u-%02u %02u:%02u:%02u.%03u [%lu] ", t.wYear, t.wMonth, t.wDay,
                t.wHour, t.wMinute, t.wSecond, t.wMilliseconds, GetCurrentThreadId());
    std::string line = std::string(head) + std::string(text, n) + "\r\n";
    OutputDebugStringA(line.c_str());
    std::lock_guard<std::mutex> guard(g_lock);
    if (!g_diagnostic.empty()) AppendUtf8(g_diagnostic, line);
}

void Audit(const std::string& line)
{
    FILETIME ft;
    GetSystemTimePreciseAsFileTime(&ft);
    ULARGE_INTEGER ticks;
    ticks.LowPart = ft.dwLowDateTime;
    ticks.HighPart = ft.dwHighDateTime;
    SYSTEMTIME t;
    FileTimeToSystemTime(&ft, &t);
    char head[64];
    _snprintf_s(head, sizeof(head), _TRUNCATE, "%04u-%02u-%02uT%02u:%02u:%02u.%07lluZ ", t.wYear, t.wMonth, t.wDay,
                t.wHour, t.wMinute, t.wSecond, static_cast<unsigned long long>(ticks.QuadPart % 10000000ULL));
    std::string text = std::string(head) + line + "\r\n";
    std::lock_guard<std::mutex> guard(g_lock);
    if (!g_directory.empty()) AppendUtf8(g_directory + L"\\changes.log", text);
}

} // namespace fc
