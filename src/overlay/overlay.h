// Общие объявления оверлея (DLL внутри FC27.exe).
#pragma once
#include "../core/log.h"

#include <atomic>
#include <mutex>

namespace fc::ps { struct Masks; }

namespace fc::overlay {

extern HMODULE g_module;                 // HMODULE самой DLL
extern std::atomic<bool> g_unloading;    // запрошена выгрузка (End): рендер и ввод перестают трогать ImGui

// --- dx12_hook.cpp ---
// Ставит хуки IDXGISwapChain::Present (vtable 8), ResizeBuffers (13) и
// ID3D12CommandQueue::ExecuteCommandLists (10) через замену ячеек vtable (MinHook — запасной путь). Адреса берутся с временных
// device/swapchain на скрытом окне. Возвращает false (и пишет причину в лог), если DX12 недоступен.
bool Dx12HookInstall();
// Снимает хуки, ждёт выхода из Present, освобождает ресурсы ImGui/DX12 и WndProc.
void Dx12HookRemove();
// true после успешной инициализации ImGui на первом Present.
bool Dx12Ready();

// --- input.cpp ---
// Сабкласс WndProc окна swapchain. Insert переключает меню; пока меню открыто, сообщения мыши и
// клавиатуры уходят в ImGui и не доходят до игры, курсор показывается (ImGui рисует свой курсор).
void InputAttach(HWND window);
void InputDetach();
// Окно, ввод которого сейчас перехвачен (nullptr — ни одного: Insert/End не работают, меню не получает ввод).
HWND InputActiveWindow();
inline bool InputWindowActive() { return InputActiveWindow() != nullptr; }

// --- ui.cpp ---
bool UiVisible();
void UiToggle();
// Шрифты: Segoe UI (C:\Windows\Fonts\segoeui.ttf) с кириллицей; при отсутствии — встроенный шрифт ImGui.
void UiSetupFonts();
// Рисует всё окно оверлея. Вызывается из Present между ImGui::NewFrame() и ImGui::Render().
void UiRender();

// --- page_skillpoints.cpp ---
void SkillPointsPage();       // содержимое вкладки «Очки навыков»
void SkillPointsTick();       // вызывается каждый кадр, даже когда меню скрыто (удержание значения)
void SkillPointsShutdown();   // остановить фоновые задачи перед выгрузкой (после того как Present больше не рисует UI)
void SkillPointsResume();     // снять флаг выгрузки перед повторной установкой хуков (после End и сигнала лаунчера)
void SkillPointsProcessExit();

// --- page_playstyles.cpp ---
void PlaystylesPage();        // вкладка «Стили игры»
void PlaystylesTick();        // каждый кадр целевого swapchain: удержание стилей после матчей
void PlaystylesShutdown();    // как SkillPointsShutdown
void PlaystylesResume();      // как SkillPointsResume
void PlaystylesProcessExit(); // как SkillPointsProcessExit // DLL_PROCESS_DETACH при выходе процесса: под loader lock, только освободить std::thread без join

// --- page_coach.cpp ---
void CoachPage();             // вкладка «Тренер»: поддержка тренеров клуба и сборной
void CoachTick();             // каждый кадр целевого swapchain: удержание максимума
void CoachShutdown();         // как SkillPointsShutdown
void CoachResume();           // как SkillPointsResume
void CoachProcessExit();      // как SkillPointsProcessExit

// --- page_match.cpp ---
void MatchPage();             // вкладка «Матч»: оценка за матч
void MatchTick();             // каждый кадр целевого swapchain: удержание 10.0 в текущем матче
void MatchShutdown();         // как SkillPointsShutdown
void MatchResume();           // как SkillPointsResume
void MatchProcessExit();      // как SkillPointsProcessExit
// Держится ли сейчас защита от травм в данных матча (слой «в матче» вкладки «Травмы»); reason — почему нет.
bool MatchInjuryGuard(std::string& reason);
void BoostPage();             // вкладка «Усиление» (скорость и мощный удар вашего игрока; состояние — из page_match)

// --- page_injury.cpp ---
void InjuryPage();            // вкладка «Травмы»
void InjuryTick();            // каждый кадр целевого swapchain: снятие травм в карьере
void InjuryShutdown();        // как SkillPointsShutdown
void InjuryResume();          // как SkillPointsResume
void InjuryProcessExit();     // как SkillPointsProcessExit
// Если защита от травм включена: снять «склонность к травмам» (TRAIT2/IconTrait2 бит 11) и поставить
// «надёжного игрока» (TRAIT2 бит 8). Вызывается и удержанием стилей, чтобы оно не возвращало вредную черту.
void EnforceInjuryTraits(ps::Masks& masks);

// --- добавлено оболочкой оверлея ---
// dllmain.cpp: запрос выгрузки (End). Ставит g_unloading и будит поток InitThread.
void RequestUnload();
// dx12_hook.cpp: один замок на все вызовы ImGui (WndProc игрового окна и кадр в Present).
std::mutex& ImGuiMutex();

// --- input_block.cpp ---
// Пока меню открыто, игра не получает ввод и в обход WndProc: DirectInput8 (GetDeviceState/GetDeviceData),
// XInput (GetState/GetStateEx/GetKeystroke), GetAsyncKeyState/GetKeyState/GetKeyboardState, сырой ввод
// (GetRawInputData/GetRawInputBuffer), SetCursorPos и ClipCursor. Вызовы из нашей DLL и из user32.dll не трогаются.
// Хуки MinHook создаются один раз и не удаляются (DLL закреплена); только поток InitThread.
// Блокировка действует, только пока меню «живое» (InputMenuLive): видно, окно перехвачено и кадр с меню был
// не дольше 500 мс назад. Иначе (ошибка отрисовки, потеря окна) игра получает ввод как обычно.
void InputBlockEnable();    // после Dx12HookInstall и периодически: подхватывает модули ввода, загруженные позже
void InputBlockDisable();   // при End, до Dx12HookRemove: MH_DisableHook, обработчики становятся прозрачными
// Перед открытием меню (поток окна): запомнить клавиши и кнопки мыши, зажатые сейчас, и ограничение курсора.
// При открытом меню игра получает только их отпускания (иначе они «залипнут»); отпускания клавиш, нажатых уже
// в меню, ей не отдаются.
void InputBlockMenuOpening();
void InputBlockMenuClosed();   // после закрытия меню Insert: вернуть игре ограничение курсора
void InputBlockMenuDrawn();    // DrawFrame: кадр с меню отрисован
void InputBlockFrame();        // каждый Present: закрытие меню другим путём (крестик, ошибка) тоже возвращает курсор
bool InputMenuLive();
// WndProc: отдать ли игре сообщение об отпускании vk (клавиша/кнопка была зажата при открытии; отдаётся один раз).
bool InputTakeHeldRelease(UINT vk);
// WM_INPUT несёт такое отпускание: сообщение игре отдаётся и при открытом меню (остальное в нём обнуляет хук).
bool InputRawHasRelease(LPARAM rawInput);

} // namespace fc::overlay
