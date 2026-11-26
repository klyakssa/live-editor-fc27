// Общие объявления оверлея (DLL внутри FC27.exe).
#pragma once
#include "../core/log.h"

#include <atomic>
#include <mutex>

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

// --- добавлено оболочкой оверлея ---
// dllmain.cpp: запрос выгрузки (End). Ставит g_unloading и будит поток InitThread.
void RequestUnload();
// dx12_hook.cpp: один замок на все вызовы ImGui (WndProc игрового окна и кадр в Present).
std::mutex& ImGuiMutex();

} // namespace fc::overlay
