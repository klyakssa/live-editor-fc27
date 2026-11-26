// Вкладка «Тренер»: поддержка тренеров клуба и сборной в карьере игрока. Поиск блока поддержки и бэкап —
// в фоновом потоке, подъём до максимума и удержание — в кадре (одна-две 4-байтовые записи).
//
// Замки как в page_skillpoints.cpp: фоновый поток берёт только g_lock; join делается без g_lock.
//
// Автовключение: галочка «Держать максимум» сохраняется в overlay-settings.ini (coach.hold). Если она была
// включена, CoachTick сам запускает поиск, как только загружена карьера с созданным игроком, и после успешного
// поиска (автоматического или по кнопке) удержание включается снова. Сбрасывает сохранённую галочку только
// пользователь (галочка, «Не включать автоматически»); потеря блока (другая карьера) или End её не трогают.
// Повторы идут с растущей паузой, после 6 неудач подряд автовключение в этом сеансе сдаётся. Бэкап сохранений
// делается один раз за сеанс игры.
#include "overlay.h"
#include "settings.h"
#include "../core/backup.h"
#include "../core/coachfavor.h"
#include "../core/memory.h"
#include "../core/playstyles.h"

#include "imgui.h"

#include <atomic>
#include <cstdio>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace fc::overlay {
namespace {

constexpr ULONGLONG kHoldPeriodMs = 2000;
constexpr ULONGLONG kDisplayRefreshMs = 500;
constexpr ULONGLONG kNoCareerWaitMs = 10000;   // карьера не загружена: проверить снова через 10 с
const char* const kHoldKey = "coach.hold";

std::mutex g_lock;
std::thread g_worker;
std::atomic<bool> g_busy{false};
bool g_shutdown = false;

cf::Block g_block;
bool g_found = false;
std::wstring g_backupFolder;               // бэкап сохранений перед первой записью (один раз на найденный блок)
bool g_hold = false;
ULONGLONG g_lastHold = 0, g_lastRefresh = 0;
std::string g_message;
bool g_messageError = false;
settings::Retry g_retry;                    // автовключение: когда снова искать
bool g_noCareer = false;                    // под g_lock: последний автопоиск не нашёл созданного игрока
ULONGLONG g_holdSince = 0;                  // под g_lock: когда включено удержание (через минуту неудачи не в счёт)
constexpr ULONGLONG kHoldStableMs = 60000;

void SetMessage(const std::string& text, bool error)
{
    g_message = text;
    g_messageError = error;
    Log("coach: %s", text.c_str());
}

std::string Hex(uintptr_t address)
{
    char text[32];
    snprintf(text, sizeof(text), "%llX", static_cast<unsigned long long>(address));
    return text;
}

std::string Scale(const int (&s)[4])
{
    return std::to_string(s[0]) + "/" + std::to_string(s[1]) + "/" + std::to_string(s[2]) + "/" + std::to_string(s[3]);
}

std::string AuditHead(const char* event)
{
    return std::string(event) + " PID=" + std::to_string(GetCurrentProcessId()) + " ID=" + std::to_string(g_block.state.playerId) +
           " ADDRESS=" + Hex(g_block.address);
}

void StopHold(const char* reason)
{
    if (!g_hold) return;
    g_hold = false;
    Audit(AuditHead("COACH_FAVOR_HOLD_OFF") + " REASON=" + reason);
}

void Lost()
{
    StopHold("block-lost");
    g_found = false;
    if (settings::GetBool(kHoldKey)) {
        g_retry.Failed(GetTickCount64());   // повторяющаяся потеря не должна крутить поиск без паузы
        if (g_retry.GaveUp()) SetMessage("Данные поддержки несколько раз подряд сменились. Автовключение остановлено до перезапуска; нажмите «Найти».", true);
        else SetMessage("Данные поддержки сменились (загружена другая карьера?). Ищу заново, удержание включится само.", false);
    } else {
        SetMessage("Данные поддержки больше не на месте (загружена другая карьера?). Нажмите «Найти».", true);
    }
}

// Под g_lock. Возвращает true, если что-то записано.
bool RaiseNow(const char* event)
{
    std::vector<std::string> changes;
    std::string error = cf::Raise(g_block, changes);
    if (!changes.empty() || !error.empty()) {
        std::string line = AuditHead(event);
        for (const auto& c : changes) line += " " + c;
        line += error.empty() ? " RESULT=OK" : " RESULT=ERROR";
        Audit(line);
    }
    if (!error.empty()) {
        StopHold("write-error");
        SetMessage("Запись не удалась: " + error, true);
        return false;
    }
    return !changes.empty();
}

// Включить удержание после успешного поиска, если галочка сохранена. Под g_lock.
void ResumeSavedHold()
{
    if (g_hold || !settings::GetBool(kHoldKey)) return;
    g_hold = true;
    g_lastHold = g_holdSince = GetTickCount64();
    Audit(AuditHead("COACH_FAVOR_HOLD_ON") + " AUTO=1");
    RaiseNow("COACH_FAVOR_HOLD");
    if (g_hold) SetMessage("Удержание включено само (запомнено с прошлого раза): поддержка возвращается к максимуму каждые 2 секунды.", false);
}

// automatic — запуск из CoachTick (автовключение): без сообщений об ошибке, пока карьера не загружена.
void StartFind(bool automatic)
{
    if (g_shutdown || g_unloading || g_busy.exchange(true)) return;
    if (g_worker.joinable()) g_worker.join();   // прежний поток уже снял g_busy и g_lock не ждёт
    StopHold("search");
    g_found = false;
    if (!automatic) SetMessage("Ищу поддержку тренера...", false);
    if (!automatic) g_retry.Reset();            // ручной поиск снимает «сдался» и паузу
    const std::wstring existingBackup = g_backupFolder;
    g_worker = std::thread([automatic, existingBackup] {
        std::string error;
        cf::Block block;
        std::wstring folder = existingBackup;
        bool noCareer = false;
        try {
            const int id = ps::CreatedPlayerId();
            if (id == 0) {
                noCareer = true;
                error = "Созданный игрок не найден. Загрузите карьеру игрока.";
            } else {
                error = cf::Find(id, block);
            }
            if (error.empty() && folder.empty()) {   // бэкап один раз за сеанс игры
                std::wstring root = LogDirectory();
                folder = backup::Create(backup::DefaultGameRoot(root), root + L"\\Backups", "Перед изменением поддержки тренера (оверлей)");
            }
        } catch (const std::exception& e) {
            error = block.address ? std::string("Резервная копия не создана, запись отменена: ") + e.what() : e.what();
        }
        {
            std::lock_guard<std::mutex> guard(g_lock);
            const ULONGLONG now = GetTickCount64();
            g_noCareer = noCareer;
            if (!error.empty() && automatic) {
                // Автопоиск: карьера не загружена — ждём без увеличения паузы; иначе пауза растёт до 2 минут.
                if (noCareer) g_retry.Wait(now, kNoCareerWaitMs);
                else { g_retry.Failed(now); Log("coach: автовключение не удалось: %s", error.c_str()); }
                if (!noCareer) SetMessage((g_retry.GaveUp() ? "Автовключение остановлено до перезапуска: " : "Автовключение: ") + error, true);
            } else if (error.empty() && !g_shutdown) {
                g_block = block;
                g_found = true;
                g_backupFolder = folder;
                g_lastRefresh = GetTickCount64();
                Audit(AuditHead("COACH_FAVOR_FOUND") + " SCALE=" + Scale(block.state.clubScale) + " NATIONAL_SCALE=" +
                      Scale(block.state.nationalScale) + " BACKUP=" + Narrow(backup::FolderName(folder)));
                SetMessage("Найдено. Включите «Держать максимум», чтобы тренер всегда ставил вас в основу.", false);
                ResumeSavedHold();
            } else if (!error.empty()) {
                g_retry.Wait(now, kNoCareerWaitMs);   // сразу после ручной неудачи автопоиск не повторяется
                SetMessage(error, true);
            }
        }
        g_busy = false;
    });
}

void StatusText(int status)
{
    if (status >= cf::kStartingStatus) ImGui::TextColored(ImVec4(0.4f, 0.9f, 0.5f, 1.0f), "основной состав");
    else ImGui::TextColored(ImVec4(1.0f, 0.75f, 0.35f, 1.0f), "не в основе (статус %d)", status);
}

void FavorRow(const char* who, int points, int target, int status, const int (&scale)[4], bool present)
{
    ImGui::TableNextRow();
    ImGui::TableNextColumn();
    ImGui::TextUnformatted(who);
    ImGui::TableNextColumn();
    if (!present) {
        ImGui::TextDisabled("не вызван");
        ImGui::TableNextColumn();
        ImGui::TextDisabled("—");
        ImGui::TableNextColumn();
        ImGui::TextDisabled("—");
        return;
    }
    if (points >= target) ImGui::TextColored(ImVec4(0.4f, 0.9f, 0.5f, 1.0f), "%d из %d", points, target);
    else ImGui::Text("%d из %d", points, target);
    ImGui::TableNextColumn();
    StatusText(status);
    ImGui::TableNextColumn();
    ImGui::TextDisabled("%d / %d / %d / %d", scale[0], scale[1], scale[2], scale[3]);
}

} // namespace

void CoachPage()
{
    std::lock_guard<std::mutex> guard(g_lock);
    if (g_shutdown) return;
    const bool busy = g_busy.load();

    ImGui::TextWrapped("Загрузите карьеру игрока и дождитесь главного меню карьеры. Игра пересчитывает поддержку "
                       "после матчей и тренировок, поэтому для постоянного места в основе включите «Держать максимум».");
    ImGui::BeginDisabled(busy);
    if (ImGui::Button(g_found ? "Найти заново" : "Найти")) StartFind(false);
    ImGui::EndDisabled();
    if (g_found) {
        ImGui::SameLine();
        ImGui::Text("Игрок %d", g_block.state.playerId);
    }

    if (g_found) {
        const cf::State& s = g_block.state;
        if (ImGui::BeginTable("favor", 4, ImGuiTableFlags_Borders | ImGuiTableFlags_RowBg | ImGuiTableFlags_SizingFixedFit)) {
            ImGui::TableSetupColumn("Тренер");
            ImGui::TableSetupColumn("Поддержка");
            ImGui::TableSetupColumn("Место в составе");
            ImGui::TableSetupColumn("Пороги: поздняя замена / ранняя замена / основа / предел", ImGuiTableColumnFlags_WidthStretch);
            ImGui::TableHeadersRow();
            FavorRow("Клуб", s.club, s.ClubTarget(), s.clubStatus, s.clubScale, true);
            FavorRow("Сборная", s.national, s.NationalTarget(), s.nationalStatus, s.nationalScale, s.InNational());
            ImGui::EndTable();
        }
        ImGui::BeginDisabled(busy);
        if (ImGui::Button("Поднять до максимума")) {
            if (RaiseNow("COACH_FAVOR_RAISE")) SetMessage("Поддержка поднята до максимума.", false);
            else if (!g_messageError) SetMessage("Поддержка уже максимальная.", false);
        }
        ImGui::SameLine();
        bool hold = g_hold;
        if (ImGui::Checkbox("Держать максимум", &hold)) {
            settings::SetBool(kHoldKey, hold);
            if (hold) {
                g_hold = true;
                g_lastHold = g_holdSince = GetTickCount64();
                Audit(AuditHead("COACH_FAVOR_HOLD_ON"));
                RaiseNow("COACH_FAVOR_HOLD");
                if (g_hold) SetMessage("Удержание включено: поддержка возвращается к максимуму каждые 2 секунды.", false);
            } else {
                StopHold("user");
                SetMessage("Удержание выключено.", false);
            }
        }
        ImGui::EndDisabled();
        if (!s.InNational())
            ImGui::TextDisabled("Поддержка сборной появится после первого вызова в сборную — тогда она тоже будет удерживаться.");
    }
    if (settings::GetBool(kHoldKey)) {
        if (!g_found && g_retry.GaveUp()) ImGui::TextDisabled("Автовключение остановлено до перезапуска игры. «Найти» включит его снова.");
        else if (!g_found) ImGui::TextDisabled(busy ? "Автовключение: ищу поддержку тренера..." : "Автовключение: жду загрузки карьеры игрока, затем поиск и удержание включатся сами.");
        else ImGui::TextDisabled("Запомнено: при следующем запуске удержание включится само после загрузки карьеры.");
        if (!g_hold) {
            ImGui::SameLine();
            if (ImGui::SmallButton("Не включать автоматически")) {
                settings::SetBool(kHoldKey, false);
                SetMessage("Автовключение удержания поддержки отменено.", false);
            }
        }
    }
    if (!g_message.empty())
        ImGui::TextColored(g_messageError ? ImVec4(1.0f, 0.45f, 0.4f, 1.0f) : ImVec4(0.8f, 0.8f, 0.8f, 1.0f), "%s", g_message.c_str());
    if (!g_backupFolder.empty()) ImGui::TextDisabled("Резервная копия: Backups\\%s", Narrow(backup::FolderName(g_backupFolder)).c_str());
}

void CoachTick()
{
    if (g_unloading || g_busy.load()) return;
    std::thread finished;
    {
        std::unique_lock<std::mutex> guard(g_lock, std::try_to_lock);
        if (!guard.owns_lock() || g_shutdown) return;
        if (g_worker.joinable()) finished = std::move(g_worker);
        if (!g_found && settings::GetBool(kHoldKey) && g_retry.Due(GetTickCount64())) StartFind(true);
        if (g_found) {
            ULONGLONG now = GetTickCount64();
            if (g_hold && g_holdSince != 0 && now - g_holdSince >= kHoldStableMs) {
                g_retry.Succeeded();
                g_holdSince = 0;
            }
            if (g_hold && now - g_lastHold >= kHoldPeriodMs) {
                g_lastHold = now;
                g_lastRefresh = now;
                if (!cf::Refresh(g_block)) Lost();
                else if (!g_block.state.AtMaximum()) RaiseNow("COACH_FAVOR_HOLD");
            } else if (now - g_lastRefresh >= kDisplayRefreshMs) {
                g_lastRefresh = now;
                if (!cf::Refresh(g_block)) Lost();
            }
        }
    }
    if (finished.joinable()) finished.join();
}

void CoachShutdown()
{
    std::thread worker;
    {
        std::lock_guard<std::mutex> guard(g_lock);
        g_shutdown = true;
        worker = std::move(g_worker);
    }
    if (worker.joinable()) worker.join();   // поток сам берёт g_lock, поэтому ждём без него
    std::lock_guard<std::mutex> guard(g_lock);
    StopHold("unload");
    // После повторного включения (End, затем лаунчер) запомненное удержание должно найтись и включиться само.
    if (settings::GetBool(kHoldKey)) g_found = false;
    g_retry.Reset();
}

void CoachResume()
{
    std::lock_guard<std::mutex> guard(g_lock);
    g_shutdown = false;
}

void CoachProcessExit()
{
    if (g_worker.joinable()) g_worker.detach();
}

} // namespace fc::overlay
