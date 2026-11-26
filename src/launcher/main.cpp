// FC27LiveEditor.exe: запускает FC27.exe (или находит уже запущенную игру), ждёт загрузки DX12 и окна,
// затем внедряет fc27_overlay.dll. Окна у лаунчера нет; ошибки показываются через MessageBox.
#include "gamepath.h"
#include "injector.h"

#include "../core/log.h"

#include <shellapi.h>

#include <cstdio>
#include <cwchar>
#include <optional>

using namespace fc;
using namespace fc::launcher;

namespace {

constexpr wchar_t kTitle[] = L"FC 27 Live Editor";

enum Exit : int {
    kOk = 0,
    kBadArgs = 1,
    kDllMissing = 2,
    kGameNotFound = 3,
    kLaunchFailed = 4,
    kTimeout = 5,
    kAccessDenied = 6,
    kInjectFailed = 7,
    kMultipleGames = 8,
    kNotRunning = 9,
    kNotDx12 = 10,
    kAlreadyRunning = 11,
};

// Протокол с оверлеем (DLL создаёт объекты, лаунчер только открывает):
//   мьютекс Local\FC27LiveEditorOverlay_<pid> — оверлей активен;
//   событие Local\FC27LiveEditorReinit_<pid>  — оверлей выключен (End), DLL ждёт сигнала, чтобы включиться снова.
constexpr wchar_t kLauncherMutex[] = L"Local\\FC27LiveEditorLauncher";
constexpr wchar_t kOverlayMutexPrefix[] = L"Local\\FC27LiveEditorOverlay_";
constexpr wchar_t kReinitEventPrefix[] = L"Local\\FC27LiveEditorReinit_";

constexpr wchar_t kElevationText[] = L"Нет доступа к процессу игры. Если игра запущена от имени администратора, "
                                     L"запустите FC27LiveEditor.exe так же.";

bool g_quiet = false;   // --quiet: без MessageBox (для автотестов)

int Fail(int code, const std::wstring& text)
{
    Log("error %d: %s", code, Narrow(text).c_str());
    if (!g_quiet) MessageBoxW(nullptr, text.c_str(), kTitle, MB_OK | MB_ICONERROR | MB_SETFOREGROUND);
    return code;
}

void Info(const std::wstring& text)
{
    Log("info: %s", Narrow(text).c_str());
    if (!g_quiet) MessageBoxW(nullptr, text.c_str(), kTitle, MB_OK | MB_ICONINFORMATION | MB_SETFOREGROUND);
}

struct Options {
    bool noLaunch = false;
    DWORD injectPid = 0;
    std::wstring dll;
    std::wstring selftestIni;   // скрытый --selftest-ini <файл>: разобрать ini и вывести значения
};

std::optional<Options> ParseArgs(std::wstring& error)
{
    Options options;
    int argc = 0;
    wchar_t** argv = CommandLineToArgvW(GetCommandLineW(), &argc);
    if (!argv) return options;
    bool ok = true;
    for (int i = 1; i < argc && ok; ++i) {
        std::wstring arg = argv[i];
        if (arg == L"--no-launch") {
            options.noLaunch = true;
        } else if (arg == L"--quiet") {
            g_quiet = true;
        } else if (arg == L"--selftest-ini" && i + 1 < argc) {
            options.selftestIni = argv[++i];
        } else if (arg == L"--dll" && i + 1 < argc) {
            options.dll = argv[++i];
        } else if (arg == L"--inject-pid" && i + 1 < argc) {
            wchar_t* end = nullptr;
            unsigned long pid = std::wcstoul(argv[++i], &end, 10);
            if (pid == 0 || !end || *end != L'\0') {
                error = L"Неверный PID: " + std::wstring(argv[i]);
                ok = false;
            }
            options.injectPid = static_cast<DWORD>(pid);
        } else {
            error = L"Неизвестный параметр: " + arg +
                    L"\n\nПараметры: --no-launch, --inject-pid <pid>, --dll <путь к fc27_overlay.dll>";
            ok = false;
        }
    }
    LocalFree(argv);
    if (!ok) return std::nullopt;
    return options;
}

enum class WaitOutcome { Ready, Timeout, NeverFound, NotDx12, AccessDenied, Exited };

constexpr int kAccessDeniedPasses = 3;          // подряд неудачных снимков модулей с ERROR_ACCESS_DENIED
constexpr ULONGLONG kLaunchedExitGraceMs = 15000;

// Ждёт, пока у FC27.exe (ищется по имени на каждой итерации) будут d3d12.dll, dxgi.dll и игровое окно.
// launched/launchedPid — процесс, запущенный лаунчером (или nullptr/0): если он завершился и за
// kLaunchedExitGraceMs не появился другой FC27.exe, возвращает Exited с его кодом в exitCode.
WaitOutcome WaitForGame(int waitSeconds, HANDLE launched, DWORD launchedPid, DWORD& readyPid, DWORD& exitCode)
{
    const ULONGLONG deadline = GetTickCount64() + static_cast<ULONGLONG>(waitSeconds) * 1000;
    DWORD lastPid = 0;
    bool everFound = false;
    ULONGLONG vulkanSince = 0;
    int deniedPasses = 0;
    bool trackLaunched = launched != nullptr;
    ULONGLONG launchedGoneSince = 0;
    std::string lastState;
    std::vector<std::wstring> modules;

    while (GetTickCount64() < deadline) {
        std::vector<DWORD> pids = FindProcessesByName(kGameExeName);
        if (trackLaunched) {
            if (!launchedGoneSince && WaitForSingleObject(launched, 0) == WAIT_OBJECT_0) {
                GetExitCodeProcess(launched, &exitCode);
                launchedGoneSince = GetTickCount64();
                Log("launched pid=%lu exited, code 0x%08lX; waiting %llu ms for another FC27.exe", launchedPid, exitCode,
                    kLaunchedExitGraceMs);
            }
            if (launchedGoneSince) {
                std::erase(pids, launchedPid);   // завершённый процесс ещё может числиться в снимке
                if (!pids.empty()) {
                    Log("FC27.exe pid=%lu appeared after the launched process exited", pids[0]);
                    trackLaunched = false;
                } else if (GetTickCount64() - launchedGoneSince >= kLaunchedExitGraceMs) {
                    return WaitOutcome::Exited;
                }
            }
        }
        if (pids.size() == 1) {
            DWORD pid = pids[0];
            everFound = true;
            if (pid != lastPid) {
                Log("found FC27.exe pid=%lu", pid);
                lastPid = pid;
                vulkanSince = 0;
                deniedPasses = 0;
                lastState.clear();
            }
            DWORD snapError = 0;
            bool snap = GetModuleNames(pid, modules, &snapError);
            bool d3d12 = snap && HasModule(modules, L"d3d12.dll");
            bool dxgi = snap && HasModule(modules, L"dxgi.dll");
            bool vulkan = snap && HasModule(modules, L"vulkan-1.dll");
            bool window = HasGameWindow(pid);

            char state[160];
            _snprintf_s(state, sizeof(state), _TRUNCATE, "pid=%lu snapshot=%s(%lu) d3d12=%d dxgi=%d vulkan=%d window=%d", pid,
                        snap ? "ok" : "fail", snap ? 0ul : snapError, d3d12, dxgi, vulkan, window);
            if (lastState != state) {
                Log("state: %s", state);
                lastState = state;
            }

            // Игра запущена с повышенными правами (или защищена): снимок модулей не получится никогда.
            deniedPasses = !snap && snapError == ERROR_ACCESS_DENIED ? deniedPasses + 1 : 0;
            if (deniedPasses >= kAccessDeniedPasses) {
                DWORD openError = ProbeInjectAccess(pid);
                Log("module snapshot denied %d times, OpenProcess(inject rights) error %lu", deniedPasses, openError);
                if (openError == ERROR_ACCESS_DENIED) return WaitOutcome::AccessDenied;
                deniedPasses = 0;
            }

            if (d3d12 && dxgi && window) {
                Log("game ready, waiting 3 s");
                Sleep(3000);
                if (IsProcessAlive(pid)) {
                    readyPid = pid;
                    return WaitOutcome::Ready;
                }
                Log("pid %lu exited during settle delay, keep looking", pid);
                lastPid = 0;
                continue;
            }
            if (window && vulkan && !d3d12) {
                if (!vulkanSince) vulkanSince = GetTickCount64();
                if (GetTickCount64() - vulkanSince >= 20000) return WaitOutcome::NotDx12;
            } else {
                vulkanSince = 0;
            }
        } else if (pids.size() > 1) {
            if (lastState != "multiple") Log("several FC27.exe processes (%zu), waiting", pids.size());
            lastState = "multiple";
        } else if (lastPid) {
            Log("FC27.exe pid=%lu disappeared, keep looking", lastPid);
            lastPid = 0;
            lastState.clear();
        }
        Sleep(500);
    }
    if (trackLaunched && launchedGoneSince) return WaitOutcome::Exited;
    return everFound ? WaitOutcome::Timeout : WaitOutcome::NeverFound;
}

// Мьютекс активного оверлея существует (ERROR_ACCESS_DENIED тоже значит «существует»).
bool OverlayActive(DWORD pid)
{
    const std::wstring name = kOverlayMutexPrefix + std::to_wstring(pid);
    HANDLE mutex = OpenMutexW(SYNCHRONIZE, FALSE, name.c_str());
    if (mutex) {
        CloseHandle(mutex);
        return true;
    }
    return GetLastError() == ERROR_ACCESS_DENIED;
}

int InjectInto(DWORD pid, const std::wstring& dll)
{
    if (OverlayActive(pid)) {
        Log("overlay mutex for pid %lu exists", pid);
        Info(L"Оверлей уже подключён. Нажмите Insert в игре.");
        return kOk;
    }

    const std::wstring eventName = kReinitEventPrefix + std::to_wstring(pid);
    HANDLE reinit = OpenEventW(EVENT_MODIFY_STATE, FALSE, eventName.c_str());
    if (reinit) {
        BOOL set = SetEvent(reinit);
        DWORD setError = set ? 0 : GetLastError();
        CloseHandle(reinit);
        if (!set) return Fail(kInjectFailed, L"Не удалось снова включить оверлей.\n\n" + ErrorText(setError));
        Log("reinit event for pid %lu signalled, waiting for overlay mutex", pid);
        const ULONGLONG deadline = GetTickCount64() + 10000;
        while (GetTickCount64() < deadline) {
            if (OverlayActive(pid)) {
                Log("overlay re-enabled");
                Info(L"Оверлей снова включён. Нажмите Insert в игре.");
                return kOk;
            }
            if (!IsProcessAlive(pid)) return Fail(kNotRunning, L"Игра закрылась, пока включался оверлей.");
            Sleep(100);
        }
        return Fail(kInjectFailed, L"Оверлей загружен, но не включился за 10 секунд. Перезапустите игру.");
    }
    if (GetLastError() == ERROR_ACCESS_DENIED) {
        Log("reinit event for pid %lu exists but access denied", pid);
        return Fail(kAccessDenied, kElevationText);
    }

    // Ни мьютекса, ни события: оверлея нет либо он загружен, но не отвечает. Без списка модулей не внедряем.
    std::vector<std::wstring> modules;
    DWORD snapError = 0;
    if (!GetModuleNames(pid, modules, &snapError)) {
        Log("module snapshot of pid %lu failed: %lu, not injecting", pid, snapError);
        if (snapError == ERROR_ACCESS_DENIED) return Fail(kAccessDenied, kElevationText);
        return Fail(kInjectFailed, L"Не удалось получить список модулей игры, оверлей не подключён. "
                                   L"Запустите FC27LiveEditor.exe ещё раз.\n\n" + ErrorText(snapError));
    }
    if (HasModule(modules, FileNameOf(dll))) {
        Log("%s is loaded in pid %lu but neither mutex nor reinit event exists", Narrow(FileNameOf(dll)).c_str(), pid);
        return Fail(kInjectFailed, L"Оверлей загружен, но не отвечает. Перезапустите игру.");
    }

    Log("injecting %s into pid %lu", Narrow(dll).c_str(), pid);
    InjectResult r = InjectDll(pid, dll);
    switch (r.status) {
    case InjectStatus::Ok:
        Log("injected");
        return kOk;
    case InjectStatus::AccessDenied:
        return Fail(kAccessDenied, kElevationText);
    default:
        return Fail(kInjectFailed, L"Не удалось подключить оверлей к игре.\n\n" + r.detail);
    }
}

// Скрытый режим проверки разбора ini: пишет значения в launcher.log и в stdout (если он перенаправлен).
int SelftestIni(const std::wstring& iniArg, const std::wstring& exeDir)
{
    const Settings s = LoadSettingsFile(FullPath(iniArg), exeDir);
    std::string text = "ini=" + Narrow(s.iniPath) + "\nread=" + (s.iniRead ? "1" : "0") + "\nencoding=" + s.encoding +
                       "\npath=" + Narrow(s.gamePath) + "\nwait=" + std::to_string(s.waitSeconds) + "\n";
    Log("selftest-ini:\n%s", text.c_str());
    HANDLE out = GetStdHandle(STD_OUTPUT_HANDLE);
    if (out && out != INVALID_HANDLE_VALUE) {
        DWORD written = 0;
        WriteFile(out, text.data(), static_cast<DWORD>(text.size()), &written, nullptr);
    }
    return s.iniRead ? kOk : kBadArgs;
}

int Run()
{
    const std::wstring exeDir = ModuleDir(nullptr);
    LogInit(exeDir, L"launcher.log");
    Log("FC27LiveEditor start, dir=%s, cmd=%s", Narrow(exeDir).c_str(), Narrow(GetCommandLineW()).c_str());

    std::wstring argError;
    std::optional<Options> options = ParseArgs(argError);
    if (!options) return Fail(kBadArgs, argError);
    if (!options->selftestIni.empty()) return SelftestIni(options->selftestIni, exeDir);

    // Один лаунчер на сеанс: второй экземпляр иначе ждал бы ту же игру и внедрял параллельно.
    // Дескриптор не закрывается до выхода процесса.
    HANDLE instance = CreateMutexW(nullptr, FALSE, kLauncherMutex);
    const DWORD instanceError = GetLastError();
    if ((instance && instanceError == ERROR_ALREADY_EXISTS) || (!instance && instanceError == ERROR_ACCESS_DENIED)) {
        Log("launcher mutex already exists (error %lu)", instanceError);
        Info(L"Лаунчер уже ждёт запуска игры.");
        return kAlreadyRunning;
    }
    if (!instance) Log("CreateMutexW(launcher) failed: %lu, continuing without single-instance guard", instanceError);

    const std::wstring dll = FullPath(options->dll.empty() ? exeDir + L"\\fc27_overlay.dll" : options->dll);
    if (!FileExists(dll)) return Fail(kDllMissing, L"Не найден файл оверлея:\n" + dll);
    Log("dll: %s", Narrow(dll).c_str());

    if (options->injectPid) {
        Log("--inject-pid %lu: skipping discovery", options->injectPid);
        if (!IsProcessAlive(options->injectPid))
            return Fail(kNotRunning, L"Процесс с PID " + std::to_wstring(options->injectPid) + L" не найден.");
        return InjectInto(options->injectPid, dll);
    }

    const Settings settings = LoadSettings(exeDir);

    std::vector<DWORD> running = FindProcessesByName(kGameExeName);
    HANDLE launched = nullptr;   // только процесс, который запустил сам лаунчер
    DWORD launchedPid = 0;
    if (running.size() > 1)
        return Fail(kMultipleGames, L"Найдено несколько процессов FC27.exe. Оставьте один экземпляр игры.");

    if (running.size() == 1) {
        Log("FC27.exe already running, pid=%lu; not launching another", running[0]);
    } else if (options->noLaunch) {
        return Fail(kNotRunning, L"FC27.exe не запущен. Запустите игру или уберите параметр --no-launch.");
    } else {
        std::vector<std::wstring> tried;
        std::wstring game = ResolveGamePath(settings, exeDir, tried);
        if (game.empty()) {
            std::wstring text = L"Не найден FC27.exe. Проверенные пути:\n";
            for (const auto& path : tried) text += L"  " + path + L"\n";
            text += L"\nУкажите путь к игре в " + settings.iniPath + L" (раздел [Game], Path=).";
            return Fail(kGameNotFound, text);
        }

        std::wstring commandLine = L"\"" + game + L"\"";
        std::wstring workDir = DirectoryOf(game);
        STARTUPINFOW si{};
        si.cb = sizeof(si);
        PROCESS_INFORMATION pi{};
        Log("CreateProcess %s (cwd %s)", Narrow(game).c_str(), Narrow(workDir).c_str());
        if (!CreateProcessW(game.c_str(), commandLine.data(), nullptr, nullptr, FALSE, 0, nullptr, workDir.c_str(), &si, &pi)) {
            DWORD error = GetLastError();
            if (error == ERROR_ELEVATION_REQUIRED)
                return Fail(kAccessDenied, L"Игра требует запуска от имени администратора:\n" + game +
                                               L"\n\nЗапустите FC27LiveEditor.exe от имени администратора "
                                               L"(правая кнопка мыши → «Запуск от имени администратора»).");
            return Fail(kLaunchFailed, L"Не удалось запустить игру:\n" + game + L"\n\n" + ErrorText(error));
        }
        Log("launched pid=%lu", pi.dwProcessId);
        CloseHandle(pi.hThread);
        launched = pi.hProcess;   // закрывается при выходе процесса лаунчера
        launchedPid = pi.dwProcessId;
    }

    DWORD pid = 0;
    DWORD exitCode = 0;
    switch (WaitForGame(settings.waitSeconds, launched, launchedPid, pid, exitCode)) {
    case WaitOutcome::Ready:
        break;
    case WaitOutcome::AccessDenied:
        return Fail(kAccessDenied, kElevationText);
    case WaitOutcome::Exited: {
        wchar_t text[96];
        swprintf_s(text, L"FC27.exe завершилась сразу после запуска (код 0x%08X).", static_cast<unsigned>(exitCode));
        return Fail(kLaunchFailed, text);
    }
    case WaitOutcome::NotDx12:
        return Fail(kNotDx12, L"Игра работает через Vulkan. Оверлей поддерживает только DirectX 12: "
                              L"переключите графику игры на DirectX 12 и перезапустите.");
    case WaitOutcome::NeverFound:
        return Fail(kTimeout, L"Процесс FC27.exe не появился за " + std::to_wstring(settings.waitSeconds) +
                                  L" с. Возможно, игра не запустилась.");
    case WaitOutcome::Timeout:
        return Fail(kTimeout, L"Игра не загрузилась за " + std::to_wstring(settings.waitSeconds) +
                                  L" с (нет окна игры или DirectX 12). Запустите FC27LiveEditor.exe ещё раз, когда "
                                  L"появится меню игры, или увеличьте WaitSeconds в FC27LiveEditor.ini.");
    }
    return InjectInto(pid, dll);
}

} // namespace

int WINAPI wWinMain(HINSTANCE, HINSTANCE, PWSTR, int)
{
    int code = Run();
    Log("exit %d", code);
    return code;
}
