// Вкладка «Травмы»: созданный игрок никогда не выбывает из-за травм. Три слоя, только данные игры:
//  1) в матче — предел тяжести травмы 0 и запрет травм зафиксированного игрока (держит page_match через
//     mr::Holder, пока идёт матч; см. src/core/matchrating.h);
//  2) в карьере — любая появившаяся травма (симуляция, тренировка, сюжет) снимается в течение 2 секунд так же,
//     как это делает игра в день выздоровления (src/core/injury.h);
//  3) в базе — скрытая черта «склонность к травмам» (TRAIT2 бит 11) убирается, «надёжный игрок» (бит 8) ставится.
// Галочка хранится в overlay-settings.ini (injury.hold) и включается сама после загрузки карьеры, как удержания
// на других вкладках. Перед первой записью за сеанс копируются сохранения.
#include "overlay.h"
#include "settings.h"
#include "../core/backup.h"
#include "../core/injury.h"
#include "../core/memory.h"
#include "../core/playstyles.h"

#include "imgui.h"

#include <atomic>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace fc::overlay {
namespace {

constexpr ULONGLONG kHealPeriodMs = 2000;
constexpr ULONGLONG kNoCareerWaitMs = 10000;
const char* const kHoldKey = "injury.hold";

std::mutex g_lock;
std::thread g_worker;
std::atomic<bool> g_busy{false};
bool g_shutdown = false;
uintptr_t g_fm = 0;                 // менеджер физической формы (0 — не найден)
int g_playerId = 0;
std::wstring g_backupFolder;
std::string g_careerState, g_traitsState, g_lastHeal;
bool g_careerError = false;
settings::Retry g_retry;
ULONGLONG g_lastHealTick = 0;
ULONGLONG g_foundSince = 0;         // когда найден менеджер: через минуту прошлые неудачи поиска не в счёт
constexpr ULONGLONG kStableMs = 60000;

std::string Head(const char* event)
{
    return std::string(event) + " PID=" + std::to_string(GetCurrentProcessId()) + " ID=" + std::to_string(g_playerId);
}

// Скрытые черты в базе: без «склонности к травмам», с «надёжным игроком». Фоновый поток, без g_lock.
std::string FixTraits(int playerId, std::string& audit)
{
    try {
        auto session = ps::Session::Open();
        ps::Player p = session->Read(playerId);
        ps::Masks want = p.masks;
        EnforceInjuryTraits(want);
        if (want == p.masks) return "Скрытые черты уже в порядке: «склонности к травмам» нет, «надёжный игрок» есть.";
        ps::Masks before = p.masks;
        std::string error = session->Apply(p, want);
        audit = "INJURY_TRAITS PID=" + std::to_string(GetCurrentProcessId()) + " ID=" + std::to_string(playerId) + " MASKS=" + before.Text() + ">" +
                p.masks.Text() + (error.empty() ? " RESULT=OK" : " RESULT=ERROR");
        if (!error.empty()) return "Скрытые черты не изменены: " + error;
        return "Скрытые черты: «склонность к травмам» убрана, «надёжный игрок» добавлен.";
    } catch (const std::exception& e) {
        return std::string("Скрытые черты не изменены: ") + e.what();
    }
}

void StartFind(bool automatic)
{
    if (g_shutdown || g_unloading || g_busy.exchange(true)) return;
    if (g_worker.joinable()) g_worker.join();
    if (!automatic) {
        g_retry.Reset();
        g_fm = 0;                   // пока идёт ручной поиск, старый менеджер не используется
        g_careerState = "Ищу данные формы игроков...";
        g_careerError = false;
    }
    const std::wstring existingBackup = g_backupFolder;
    g_worker = std::thread([automatic, existingBackup] {
        const int id = ps::CreatedPlayerId();
        uintptr_t fm = 0;
        std::string error, traits, traitsAudit;
        std::wstring folder = existingBackup;
        if (id == 0) error = "Созданный игрок не найден. Загрузите карьеру игрока.";
        else error = inj::FindManager(id, fm);
        if (error.empty() && folder.empty()) {
            try {
                std::wstring root = LogDirectory();
                folder = backup::Create(backup::DefaultGameRoot(root), root + L"\\Backups", "Перед защитой от травм (оверлей)");
            } catch (const std::exception& e) {
                error = std::string("Резервная копия не создана, запись отменена: ") + e.what();
            }
        }
        if (error.empty()) traits = FixTraits(id, traitsAudit);
        {
            std::lock_guard<std::mutex> guard(g_lock);
            const ULONGLONG now = GetTickCount64();
            if (!traitsAudit.empty()) Audit(traitsAudit);   // запись в базу уже сделана — в журнал в любом случае
            if (!g_shutdown) {
                if (error.empty()) {
                    g_fm = fm;
                    g_playerId = id;
                    g_backupFolder = folder;
                    g_traitsState = traits;
                    g_careerState = "Данные формы найдены: травмы снимаются сразу.";
                    g_careerError = false;
                    g_lastHealTick = 0;
                    g_foundSince = now;
                    Audit(Head("INJURY_GUARD_FOUND") + " FM=" + std::to_string(fm) + " BACKUP=" + Narrow(backup::FolderName(folder)));
                } else if (automatic && id == 0) {
                    g_retry.Wait(now, kNoCareerWaitMs);
                } else {
                    if (automatic) g_retry.Failed(now);
                    else g_retry.Wait(now, kNoCareerWaitMs);
                    g_careerState = (automatic && g_retry.GaveUp() ? "Поиск остановлен до перезапуска: " : "") + error;
                    g_careerError = true;
                }
            }
        }
        g_busy = false;
    });
}

} // namespace

void EnforceInjuryTraits(ps::Masks& m)
{
    if (!settings::GetBool(kHoldKey)) return;
    m.trait2 = (m.trait2 & ~(1 << 11)) | (1 << 8);   // бит 11 CAREER_INJURY_PRONE снят, бит 8 CAREER_SOLID_PLAYER поставлен
    m.icon2 &= ~(1 << 11);
}

void InjuryPage()
{
    std::lock_guard<std::mutex> guard(g_lock);
    if (g_shutdown) return;
    ImGui::TextWrapped("В матчах вашему игроку не назначается травма (предел тяжести 0), а травма из симуляции, тренировки или "
                       "сюжета снимается в течение двух секунд. Включите галочку один раз: защита запоминается и включается сама "
                       "после загрузки карьеры.");
    bool hold = settings::GetBool(kHoldKey);
    if (ImGui::Checkbox("Игрок никогда не травмируется", &hold)) {
        settings::SetBool(kHoldKey, hold);
        Audit(Head(hold ? "INJURY_GUARD_ON" : "INJURY_GUARD_OFF"));
        if (hold) StartFind(false);
    }
    if (!hold) return;
    const std::string& build = inj::CheckBuild();
    ImGui::Spacing();
    ImGui::SeparatorText("В карьере");
    if (!build.empty()) ImGui::TextColored(ImVec4(1.0f, 0.45f, 0.4f, 1.0f), "%s", build.c_str());
    else if (g_fm) ImGui::TextColored(ImVec4(0.4f, 0.9f, 0.5f, 1.0f), "%s", g_careerState.c_str());
    else if (g_busy.load()) ImGui::TextDisabled("Ищу данные формы игроков...");
    else if (!g_careerState.empty()) ImGui::TextColored(g_careerError ? ImVec4(1.0f, 0.75f, 0.35f, 1.0f) : ImVec4(0.8f, 0.8f, 0.8f, 1.0f), "%s", g_careerState.c_str());
    else ImGui::TextDisabled("Жду загрузки карьеры игрока.");
    if (!g_lastHeal.empty()) ImGui::TextDisabled("%s", g_lastHeal.c_str());
    ImGui::BeginDisabled(g_busy.load());
    if (ImGui::SmallButton(g_fm ? "Найти заново" : "Найти")) StartFind(false);
    ImGui::EndDisabled();

    ImGui::SeparatorText("В матче");
    std::string matchReason;
    if (MatchInjuryGuard(matchReason)) ImGui::TextColored(ImVec4(0.4f, 0.9f, 0.5f, 1.0f), "Защита в этом матче держится (предел тяжести травмы 0).");
    else ImGui::TextDisabled("%s", matchReason.empty() ? "Матч не идёт." : matchReason.c_str());

    ImGui::SeparatorText("Скрытые черты");
    ImGui::TextDisabled("%s", g_traitsState.empty() ? "Будут исправлены после того, как найдутся данные карьеры." : g_traitsState.c_str());
    if (!g_backupFolder.empty()) ImGui::TextDisabled("Резервная копия: Backups\\%s", Narrow(backup::FolderName(g_backupFolder)).c_str());
}

void InjuryTick()
{
    if (g_unloading || g_busy.load()) return;
    std::thread finished;
    {
        std::unique_lock<std::mutex> guard(g_lock, std::try_to_lock);
        if (!guard.owns_lock() || g_shutdown) return;
        if (g_worker.joinable()) finished = std::move(g_worker);
        const ULONGLONG now = GetTickCount64();
        if (settings::GetBool(kHoldKey)) {
            if (!g_fm) {
                if (g_retry.Due(now)) StartFind(true);
            } else if (now - g_lastHealTick >= kHealPeriodMs) {
                g_lastHealTick = now;
                inj::HealResult r = inj::Heal(g_fm, g_playerId);
                if (r.alive && g_foundSince != 0 && now - g_foundSince >= kStableMs) {
                    g_retry.Succeeded();    // менеджер держится минуту: прошлые неудачи не копятся до «сдался»
                    g_foundSince = 0;
                }
                if (r.transient) {
                    // Вектор перестраивается — просто повтор на следующем тике.
                } else if (!r.alive) {
                    // Карьера выгружена или загружена другая: ищем заново с растущей паузой.
                    Audit(Head("INJURY_GUARD_LOST") + " REASON=" + r.error);
                    g_fm = 0;
                    g_foundSince = 0;
                    g_retry.Failed(now);
                    g_careerError = g_retry.GaveUp();
                    g_careerState = g_careerError ? "Данные формы несколько раз подряд сменились. Поиск остановлен до перезапуска; нажмите «Найти»."
                                                  : "Данные формы сменились (другая карьера?). Ищу заново.";
                } else if (!r.changes.empty()) {
                    for (const auto& c : r.changes) Audit(Head("INJURY_HEAL") + " " + c);
                    SYSTEMTIME t;
                    GetLocalTime(&t);
                    char text[160];
                    snprintf(text, sizeof(text), "Травма снята в %02u:%02u:%02u (тип %d, возвращение было бы %d).", t.wHour, t.wMinute, t.wSecond, r.type,
                             r.returnDate);
                    g_lastHeal = text;
                } else if (!r.error.empty()) {
                    g_lastHeal = r.error;
                }
            }
        }
    }
    if (finished.joinable()) finished.join();
}

void InjuryShutdown()
{
    std::thread worker;
    {
        std::lock_guard<std::mutex> guard(g_lock);
        g_shutdown = true;
        worker = std::move(g_worker);
    }
    if (worker.joinable()) worker.join();
    std::lock_guard<std::mutex> guard(g_lock);
    g_fm = 0;   // после повторного включения данные ищутся заново
    g_foundSince = 0;
    g_careerState.clear();
    g_lastHeal.clear();
    g_retry.Reset();
}

void InjuryResume()
{
    std::lock_guard<std::mutex> guard(g_lock);
    g_shutdown = false;
}

void InjuryProcessExit()
{
    if (g_worker.joinable()) g_worker.detach();
}

} // namespace fc::overlay
