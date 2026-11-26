// Настройки лаунчера (FC27LiveEditor.ini) и поиск FC27.exe.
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

namespace fc::launcher {

inline constexpr wchar_t kGameExeName[] = L"FC27.exe";
inline constexpr wchar_t kDefaultGamePath[] = L"C:\\Games\\EA.SPORTS.FC.27-InsaneRamZes\\FC27.exe";

struct Settings {
    std::wstring iniPath;
    bool iniRead = false;    // файл найден и прочитан
    std::string encoding;    // "utf-8-bom", "utf-16le", "utf-8", "ansi" (для журнала)
    std::wstring gamePath;   // [Game] Path, полный путь (относительный считается от папки лаунчера) или пусто
    int waitSeconds = 180;   // [Game] WaitSeconds, 10..3600
};

// <exeDir>\FC27LiveEditor.ini.
Settings LoadSettings(const std::wstring& exeDir);
// Читает ini сам (не GetPrivateProfileString): UTF-8 с BOM, UTF-16LE с BOM, UTF-8 без BOM, иначе ANSI.
// Ключи и разделы без учёта регистра, строки ';' и '#' — комментарии. Относительный Path — от baseDir.
Settings LoadSettingsFile(const std::wstring& iniPath, const std::wstring& baseDir);

bool FileExists(const std::wstring& path);
std::wstring FullPath(const std::wstring& path);
std::wstring DirectoryOf(const std::wstring& path);

// Путь из ini, затем <exeDir>\FC27.exe, затем kDefaultGamePath. Пустая строка, если не найден;
// tried получает все проверенные пути.
std::wstring ResolveGamePath(const Settings& settings, const std::wstring& exeDir, std::vector<std::wstring>& tried);

} // namespace fc::launcher
