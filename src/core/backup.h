// Резервные копии сохранений. Порт SaveManager.Backup (Core.cs) с тем же форматом manifest.xml.
#pragma once
#include <cstdint>
#include <string>
#include <vector>

namespace fc::backup {

// Если в overlayDirectory есть save-folder.txt (одна строка, UTF-8) и этот каталог существует — он,
// иначе %LOCALAPPDATA%\EA SPORTS FC 27 (как в C#-редакторе).
std::wstring DefaultGameRoot(const std::wstring& overlayDirectory);

// Копирует settings\CmPlr<цифры>|CmMgrC<цифры> (файл начинается с "FBCHUNKS", >= 300 байт) и fcsetup.ini
// в <backupRoot>\yyyy-MM-dd_HH-mm-ss_<6 hex>\, проверяет SHA-256 каждой копии, пишет manifest.xml:
// <backup sourceRoot="..." reason="..." createdUtc="..."><file name="..." kind="career|config" sha256="..."/></backup>
// Возвращает полный путь созданной папки. Бросает std::runtime_error (UTF-8 по-русски) при ошибке.
std::wstring Create(const std::wstring& gameRoot, const std::wstring& backupRoot, const std::string& reasonUtf8);

// Имя папки бэкапа без пути (для строки BACKUP= в changes.log).
std::wstring FolderName(const std::wstring& folderPath);

std::string Sha256Hex(const std::vector<uint8_t>& data);   // нижний регистр, через BCrypt

} // namespace fc::backup
