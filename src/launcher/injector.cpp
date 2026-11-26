#include "injector.h"

#include "../core/log.h"

#include <tlhelp32.h>

#include <cwctype>

namespace fc::launcher {
namespace {

struct Handle {
    HANDLE h = nullptr;
    explicit Handle(HANDLE value) : h(value == INVALID_HANDLE_VALUE ? nullptr : value) {}
    ~Handle() { if (h) CloseHandle(h); }
    Handle(const Handle&) = delete;
    Handle& operator=(const Handle&) = delete;
    explicit operator bool() const { return h != nullptr; }
};

std::wstring Lower(std::wstring text)
{
    for (auto& c : text) c = static_cast<wchar_t>(std::towlower(c));
    return text;
}

struct WindowSearch {
    DWORD pid;
    int minWidth;
    int minHeight;
    bool found;
};

BOOL CALLBACK EnumWindowProc(HWND hwnd, LPARAM param)
{
    auto* search = reinterpret_cast<WindowSearch*>(param);
    DWORD owner = 0;
    GetWindowThreadProcessId(hwnd, &owner);
    if (owner != search->pid || !IsWindowVisible(hwnd) || GetWindow(hwnd, GW_OWNER) != nullptr) return TRUE;
    RECT rc{};
    if (!GetClientRect(hwnd, &rc)) return TRUE;
    if (rc.right - rc.left >= search->minWidth && rc.bottom - rc.top >= search->minHeight) {
        search->found = true;
        return FALSE;
    }
    return TRUE;
}

} // namespace

std::wstring ErrorText(DWORD error)
{
    wchar_t* buffer = nullptr;
    DWORD length = FormatMessageW(FORMAT_MESSAGE_ALLOCATE_BUFFER | FORMAT_MESSAGE_FROM_SYSTEM | FORMAT_MESSAGE_IGNORE_INSERTS,
                                  nullptr, error, 0, reinterpret_cast<wchar_t*>(&buffer), 0, nullptr);
    std::wstring text = length && buffer ? std::wstring(buffer, length) : std::wstring(L"Неизвестная ошибка.");
    if (buffer) LocalFree(buffer);
    while (!text.empty() && (text.back() == L'\r' || text.back() == L'\n' || text.back() == L' ')) text.pop_back();
    return text + L" (код " + std::to_wstring(error) + L")";
}

std::vector<DWORD> FindProcessesByName(const wchar_t* exeName)
{
    std::vector<DWORD> pids;
    Handle snapshot(CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0));
    if (!snapshot) {
        Log("process snapshot failed: %lu", GetLastError());
        return pids;
    }
    PROCESSENTRY32W entry{};
    entry.dwSize = sizeof(entry);
    for (BOOL ok = Process32FirstW(snapshot.h, &entry); ok; ok = Process32NextW(snapshot.h, &entry)) {
        if (_wcsicmp(entry.szExeFile, exeName) == 0) pids.push_back(entry.th32ProcessID);
    }
    return pids;
}

bool IsProcessAlive(DWORD pid)
{
    Handle process(OpenProcess(SYNCHRONIZE, FALSE, pid));
    if (!process) return GetLastError() == ERROR_ACCESS_DENIED;   // существует, но недоступен
    return WaitForSingleObject(process.h, 0) == WAIT_TIMEOUT;
}

bool GetModuleNames(DWORD pid, std::vector<std::wstring>& names, DWORD* error)
{
    names.clear();
    DWORD last = 0;
    // Пока процесс стартует, снимок может падать с ERROR_BAD_LENGTH / ERROR_PARTIAL_COPY: повторяем.
    for (int attempt = 0; attempt < 10; ++attempt) {
        Handle snapshot(CreateToolhelp32Snapshot(TH32CS_SNAPMODULE | TH32CS_SNAPMODULE32, pid));
        if (!snapshot) {
            last = GetLastError();
            if (last == ERROR_BAD_LENGTH || last == ERROR_PARTIAL_COPY) {
                Sleep(50);
                continue;
            }
            break;
        }
        MODULEENTRY32W entry{};
        entry.dwSize = sizeof(entry);
        for (BOOL ok = Module32FirstW(snapshot.h, &entry); ok; ok = Module32NextW(snapshot.h, &entry)) {
            names.push_back(Lower(entry.szModule));
        }
        if (!names.empty()) return true;
        last = GetLastError();
        Sleep(50);
    }
    if (error) *error = last;
    return false;
}

bool HasModule(const std::vector<std::wstring>& names, const std::wstring& fileName)
{
    std::wstring wanted = Lower(fileName);
    for (const auto& name : names) {
        if (name == wanted) return true;
    }
    return false;
}

std::wstring FileNameOf(const std::wstring& path)
{
    size_t slash = path.find_last_of(L"\\/");
    return slash == std::wstring::npos ? path : path.substr(slash + 1);
}

bool HasGameWindow(DWORD pid, int minWidth, int minHeight)
{
    WindowSearch search{pid, minWidth, minHeight, false};
    EnumWindows(EnumWindowProc, reinterpret_cast<LPARAM>(&search));
    return search.found;
}

DWORD ProbeInjectAccess(DWORD pid)
{
    Handle process(OpenProcess(kInjectAccess, FALSE, pid));
    return process ? 0 : GetLastError();
}

InjectResult InjectDll(DWORD pid, const std::wstring& dllPath)
{
    InjectResult result;
    Handle process(OpenProcess(kInjectAccess, FALSE, pid));
    if (!process) {
        result.error = GetLastError();
        result.status = result.error == ERROR_ACCESS_DENIED ? InjectStatus::AccessDenied : InjectStatus::OpenFailed;
        result.detail = L"Не удалось открыть процесс игры: " + ErrorText(result.error);
        Log("OpenProcess(%lu) failed: %lu", pid, result.error);
        return result;
    }

    BOOL wow64 = FALSE;
    if (IsWow64Process(process.h, &wow64) && wow64) {
        result.status = InjectStatus::WrongBitness;
        result.detail = L"Процесс игры 32-битный, оверлей рассчитан на 64-битную игру.";
        Log("target %lu is WOW64", pid);
        return result;
    }

    const SIZE_T bytes = (dllPath.size() + 1) * sizeof(wchar_t);
    void* remote = VirtualAllocEx(process.h, nullptr, bytes, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
    if (!remote) {
        result.error = GetLastError();
        result.detail = L"VirtualAllocEx: " + ErrorText(result.error);
        Log("VirtualAllocEx failed: %lu", result.error);
        return result;
    }
    SIZE_T written = 0;
    if (!WriteProcessMemory(process.h, remote, dllPath.c_str(), bytes, &written) || written != bytes) {
        result.error = GetLastError();
        result.detail = L"WriteProcessMemory: " + ErrorText(result.error);
        Log("WriteProcessMemory failed: %lu", result.error);
        VirtualFreeEx(process.h, remote, 0, MEM_RELEASE);
        return result;
    }

    // kernel32 загружается по одному адресу во всех процессах одной разрядности в рамках сеанса.
    auto loadLibrary = reinterpret_cast<LPTHREAD_START_ROUTINE>(
        GetProcAddress(GetModuleHandleW(L"kernel32.dll"), "LoadLibraryW"));
    Handle thread(CreateRemoteThread(process.h, nullptr, 0, loadLibrary, remote, 0, nullptr));
    if (!thread) {
        result.error = GetLastError();
        result.detail = L"CreateRemoteThread: " + ErrorText(result.error);
        Log("CreateRemoteThread failed: %lu", result.error);
        VirtualFreeEx(process.h, remote, 0, MEM_RELEASE);
        return result;
    }
    Log("remote LoadLibraryW thread started");

    DWORD wait = WaitForSingleObject(thread.h, 30000);
    if (wait != WAIT_OBJECT_0) {
        // Поток ещё может читать путь: память не освобождаем.
        result.error = wait == WAIT_TIMEOUT ? WAIT_TIMEOUT : GetLastError();
        result.detail = L"Загрузка оверлея в игре не завершилась за 30 секунд.";
        Log("remote thread wait result %lu", wait);
        return result;
    }
    DWORD exitCode = 0;
    GetExitCodeThread(thread.h, &exitCode);
    VirtualFreeEx(process.h, remote, 0, MEM_RELEASE);
    Log("remote thread finished, exit code (low 32 bits of HMODULE) 0x%08lX", exitCode);

    std::vector<std::wstring> modules;
    DWORD snapError = 0;
    if (GetModuleNames(pid, modules, &snapError)) {
        if (HasModule(modules, FileNameOf(dllPath))) {
            result.status = InjectStatus::Ok;
            return result;
        }
        result.detail = L"LoadLibraryW в процессе игры не загрузил оверлей (см. fc27_overlay.log рядом с DLL).";
        Log("module not found after injection");
        return result;
    }
    // Снимок модулей не удался: остаётся только (усечённый) код возврата LoadLibraryW.
    Log("module snapshot after injection failed: %lu", snapError);
    if (exitCode != 0) {
        result.status = InjectStatus::Ok;
        return result;
    }
    result.detail = L"LoadLibraryW вернул ошибку, оверлей не загружен.";
    return result;
}

} // namespace fc::launcher
