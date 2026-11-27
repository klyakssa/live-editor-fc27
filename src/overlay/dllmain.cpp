// Точка входа fc27_overlay.dll: в DllMain только запуск потока, вся работа — в InitThread.
//
// Протокол с лаунчером (имена с pid процесса игры):
//   мьютекс Local\FC27LiveEditorOverlay_<pid> — оверлей активен (хуки стоят);
//   событие Local\FC27LiveEditorReinit_<pid>  — оверлей выключен клавишей End и ждёт: SetEvent включает его снова.
// Перед установкой первого хука DLL закрепляется в процессе (GET_MODULE_HANDLE_EX_FLAG_PIN) и больше не
// выгружается: после End потоки игры ещё могут оказаться в коде хуков или WndProc. Поток InitThread
// после End засыпает на событии, а после сигнала ставит хуки и ImGui заново.
#include "overlay.h"
#include "../core/skillpoints.h"

#include <string>

namespace fc::overlay {

HMODULE g_module = nullptr;
std::atomic<bool> g_unloading{false};

namespace {

std::atomic<HANDLE> g_unloadEvent{nullptr};
constexpr DWORD kInputRescanMs = 2000;

std::wstring MainExePath()
{
    std::wstring path(MAX_PATH, L'\0');
    for (;;) {
        DWORD got = GetModuleFileNameW(nullptr, path.data(), static_cast<DWORD>(path.size()));
        if (got == 0) return L"?";
        if (got < path.size()) { path.resize(got); return path; }
        path.resize(path.size() * 2);
    }
}

// Ждёт загрузки d3d12.dll игрой. false — не дождались (или игра на Vulkan).
bool WaitForD3D12()
{
    for (int i = 0; i < 120 * 4; ++i) {
        if (GetModuleHandleW(L"d3d12.dll")) return true;
        if (g_unloading) return false;
        Sleep(250);
    }
    if (GetModuleHandleW(L"vulkan-1.dll")) Log("Vulkan не поддерживается: d3d12.dll не загружен, загружен vulkan-1.dll");
    else Log("d3d12.dll не загружен за 120 с — оверлей выгружается");
    return false;
}

bool PinModule()
{
    HMODULE pinned = nullptr;
    if (GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_PIN,
                           reinterpret_cast<LPCWSTR>(&PinModule), &pinned))
        return true;
    Log("Не удалось закрепить DLL в процессе (ошибка %lu)", GetLastError());
    return false;
}

// Выход до установки хуков: наш код нигде не зарегистрирован, DLL можно выгрузить.
[[noreturn]] void UnloadAndExit(HANDLE active)
{
    if (HANDLE e = g_unloadEvent.exchange(nullptr)) CloseHandle(e);
    if (active) CloseHandle(active);
    Log("=== fc27_overlay выгружен");
    FreeLibraryAndExitThread(g_module, 0);
}

// Спящий режим после End. Порядок важен для лаунчера: событие появляется раньше, чем исчезает мьютекс,
// и мьютекс появляется раньше, чем закрывается событие, — между ними нет момента «оверлея нет».
// true — сигнал получен, active заменён новым мьютексом; false — спать не на чем (событие не создаётся),
// active не тронут.
bool WaitForReinit(HANDLE& active, const std::wstring& mutexName, const std::wstring& reinitName)
{
    HANDLE reinit = CreateEventW(nullptr, FALSE, FALSE, reinitName.c_str());
    if (!reinit) {
        Log("Событие %s не создано (ошибка %lu) — повторное включение без перезапуска игры недоступно",
            Narrow(reinitName).c_str(), GetLastError());
        return false;
    }
    if (GetLastError() == ERROR_ALREADY_EXISTS) ResetEvent(reinit);   // старый сигнал не должен будить сразу
    if (active) CloseHandle(active);
    active = nullptr;
    Log("Оверлей выключен: DLL остаётся в процессе и ждёт повторного запуска лаунчера");
    for (;;) {
        WaitForSingleObject(reinit, INFINITE);
        HANDLE mutex = CreateMutexW(nullptr, FALSE, mutexName.c_str());
        if (mutex && GetLastError() != ERROR_ALREADY_EXISTS) {
            CloseHandle(reinit);
            active = mutex;
            return true;
        }
        Log("Сигнал включения получен, но мьютекс оверлея занят (ошибка %lu) — ждём дальше", GetLastError());
        if (mutex) CloseHandle(mutex);
    }
}

DWORD WINAPI InitThread(LPVOID)
{
    LogInit(ModuleDir(g_module), L"fc27_overlay.log");
    const DWORD pid = GetCurrentProcessId();
    const std::wstring exe = MainExePath();
    Log("=== fc27_overlay загружен: pid %lu, exe %s, версия игры %s", pid, Narrow(exe).c_str(),
        sp::GameVersion().c_str());

    const std::wstring mutexName = L"Local\\FC27LiveEditorOverlay_" + std::to_wstring(pid);
    const std::wstring reinitName = L"Local\\FC27LiveEditorReinit_" + std::to_wstring(pid);
    HANDLE active = CreateMutexW(nullptr, FALSE, mutexName.c_str());
    if (!active || GetLastError() == ERROR_ALREADY_EXISTS) {
        Log("Оверлей уже загружен в этот процесс (или мьютекс недоступен, ошибка %lu) — второй экземпляр выгружается",
            GetLastError());
        UnloadAndExit(active);
    }
    if (HANDLE sleeping = OpenEventW(EVENT_MODIFY_STATE, FALSE, reinitName.c_str())) {
        // Другая копия DLL выключена и спит: будим её, а эта копия выгружается.
        Log("В процессе есть выключенный оверлей — он включается снова, второй экземпляр выгружается");
        CloseHandle(active);
        active = nullptr;
        SetEvent(sleeping);
        CloseHandle(sleeping);
        UnloadAndExit(nullptr);
    }

    const size_t slash = exe.find_last_of(L"\\/");
    const std::wstring name = slash == std::wstring::npos ? exe : exe.substr(slash + 1);
    if (_wcsicmp(name.c_str(), L"FC27.exe") != 0) Log("Внимание: главный модуль не FC27.exe (%s)", Narrow(name).c_str());

    g_unloadEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (!g_unloadEvent.load() || !WaitForD3D12()) UnloadAndExit(active);
    if (!PinModule()) {
        Log("Хуки DX12 не ставятся без закрепления DLL — оверлей выгружается");
        UnloadAndExit(active);
    }

    for (;;) {
        g_unloading = false;
        ResetEvent(g_unloadEvent.load());
        SkillPointsResume();
        PlaystylesResume();
        CoachResume();
        MatchResume();
        InjuryResume();
        if (Dx12HookInstall()) {
            InputBlockEnable();
            // Пока оверлей включён, раз в kInputRescanMs подхватываются модули ввода, которые игра загрузила позже
            // (dinput8.dll, xinput*.dll); если нового нет, это несколько GetModuleHandleW.
            while (WaitForSingleObject(g_unloadEvent.load(), kInputRescanMs) == WAIT_TIMEOUT) InputBlockEnable();
            Log("Выключение по запросу (End)");
            g_unloading = true;
            InputBlockDisable();     // ввод игре возвращается сразу, до долгого снятия DX12
            Dx12HookRemove();        // хуки сняты, потоки вышли из Present, ресурсы ImGui/D3D12 и WndProc освобождены
            SkillPointsShutdown();   // только теперь: ни один Present не внутри UiRender
            PlaystylesShutdown();
            CoachShutdown();
            MatchShutdown();
            InjuryShutdown();
        } else {
            Log("Хуки DX12 не установлены — оверлей выключен");
        }
        if (!WaitForReinit(active, mutexName, reinitName)) break;   // спать не на чем: DLL остаётся закреплённой
        Log("=== fc27_overlay включается снова по сигналу лаунчера");
    }
    if (HANDLE e = g_unloadEvent.exchange(nullptr)) CloseHandle(e);
    if (active) CloseHandle(active);
    Log("=== fc27_overlay: поток завершён, DLL остаётся в процессе");
    ExitThread(0);   // не FreeLibraryAndExitThread: после хуков DLL не выгружается
}

} // namespace

void RequestUnload()
{
    g_unloading = true;
    if (HANDLE e = g_unloadEvent) SetEvent(e);
}

} // namespace fc::overlay

BOOL WINAPI DllMain(HINSTANCE instance, DWORD reason, LPVOID reserved)
{
    if (reason == DLL_PROCESS_ATTACH) {
        DisableThreadLibraryCalls(instance);
        fc::overlay::g_module = instance;
        HANDLE thread = CreateThread(nullptr, 0, fc::overlay::InitThread, nullptr, 0, nullptr);
        if (!thread) return FALSE;
        CloseHandle(thread);
    } else if (reason == DLL_PROCESS_DETACH && reserved != nullptr) {
        // Выход процесса: остальные потоки уже убиты, держим loader lock — только отпустить std::thread.
        fc::overlay::SkillPointsProcessExit();
        fc::overlay::PlaystylesProcessExit();
        fc::overlay::CoachProcessExit();
        fc::overlay::MatchProcessExit();
        fc::overlay::InjuryProcessExit();
    }
    // Обычная выгрузка (reserved == nullptr) возможна только до установки хуков: тогда фоновых задач нет.
    return TRUE;
}
