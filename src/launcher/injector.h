// Поиск процесса игры, проверка готовности (DX12 + окно) и внедрение DLL через LoadLibraryW.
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

// Текст ошибки Windows (FormatMessageW) с кодом: "Отказано в доступе. (код 5)".
std::wstring ErrorText(DWORD error);

// PID всех процессов с таким именем exe (без учёта регистра).
std::vector<DWORD> FindProcessesByName(const wchar_t* exeName);

bool IsProcessAlive(DWORD pid);

// Имена загруженных модулей (в нижнем регистре, только имя файла). false, если снимок не удался.
bool GetModuleNames(DWORD pid, std::vector<std::wstring>& names, DWORD* error = nullptr);
bool HasModule(const std::vector<std::wstring>& names, const std::wstring& fileName);
std::wstring FileNameOf(const std::wstring& path);

// Видимое неподчинённое окно верхнего уровня процесса с клиентской областью не меньше minWidth x minHeight.
bool HasGameWindow(DWORD pid, int minWidth = 320, int minHeight = 240);

// Права, с которыми InjectDll открывает процесс.
inline constexpr DWORD kInjectAccess = PROCESS_CREATE_THREAD | PROCESS_QUERY_INFORMATION | PROCESS_VM_OPERATION |
                                       PROCESS_VM_WRITE | PROCESS_VM_READ | SYNCHRONIZE;

// GetLastError() от OpenProcess(kInjectAccess); 0, если процесс открывается.
DWORD ProbeInjectAccess(DWORD pid);

enum class InjectStatus { Ok, AccessDenied, OpenFailed, WrongBitness, Failed };

struct InjectResult {
    InjectStatus status = InjectStatus::Failed;
    DWORD error = 0;
    std::wstring detail;   // по-русски, для сообщения пользователю
};

InjectResult InjectDll(DWORD pid, const std::wstring& dllPath);

} // namespace fc::launcher
