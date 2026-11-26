// Журналы: диагностический (<имя>.log) и журнал изменений changes.log в формате C#-редактора.
#pragma once
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <string>

namespace fc {

// Каталог, в котором лежит модуль (exe или dll), без завершающего слеша.
std::wstring ModuleDir(HMODULE module);

std::string Narrow(const std::wstring& text);   // UTF-16 -> UTF-8
std::wstring Widen(const std::string& text);    // UTF-8 -> UTF-16

// Задаёт каталог журналов и имя диагностического файла (например L"fc27_overlay.log").
void LogInit(const std::wstring& directory, const std::wstring& diagnosticFileName);
const std::wstring& LogDirectory();

// Диагностическая строка (printf-формат, UTF-8): "2026-11-26 13:00:00.123 [tid] текст".
void Log(const char* format, ...);

// Строка аудита в changes.log: "<UTC ISO-8601 с 7 знаками>Z <line>", как в C#-редакторе.
void Audit(const std::string& line);

} // namespace fc
