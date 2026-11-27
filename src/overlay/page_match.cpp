// Вкладка «Матч»: оценка созданного игрока в текущем матче и удержание 10.0.
//
// Поиск без сканирования памяти (src/core/matchrating.h): несколько десятков чтений по цепочке указателей
// от менеджера матча, поэтому MatchTick проверяет матч каждый кадр и при включённом удержании пишет 10.0
// в каждом матче сам, без кнопок. Галочка хранится в overlay-settings.ini (match.hold). Перед первой записью
// за сеанс игры копируются сохранения (фоновый поток); до конца копирования оценка только читается.
#include "overlay.h"
#include "settings.h"
#include "../core/backup.h"
#include "../core/matchrating.h"
#include "../core/playstyles.h"

#include "imgui.h"

#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace fc::overlay {
namespace {

constexpr ULONGLONG kStatusPeriodMs = 250;    // без удержания: обновлять состояние 4 раза в секунду
constexpr ULONGLONG kPlayerRefreshMs = 10000; // номер созданного игрока перечитывается не чаще раза в 10 с
const char* const kHoldKey = "match.hold";

std::mutex g_lock;                            // поток рендера и поток бэкапа
mr::Holder g_holder;
mr::Status g_status;
int g_dbid = 0;
ULONGLONG g_lastStatus = 0, g_lastPlayer = 0;
bool g_stopped = false;
std::thread g_backupThread;
bool g_backupRunning = false, g_backupDone = false;
std::wstring g_backupFolder;
std::string g_backupError;

// Проценты усиления из настроек; вне допустимого диапазона — значения по умолчанию (как на вкладке).
int SpeedPct()
{
    const int v = settings::GetInt("boost.speed.pct", 110);
    return v < 100 || v > 160 ? 110 : v;
}

int ShotPct()
{
    const int v = settings::GetInt("boost.shot.pct", 130);
    return v < 100 || v > 150 ? 130 : v;
}

void StartBackup()
{
    if (g_backupRunning || g_backupDone) return;
    if (g_backupThread.joinable()) g_backupThread.join();
    g_backupRunning = true;
    g_backupError.clear();
    g_backupThread = std::thread([] {
        std::wstring folder;
        std::string error;
        try {
            std::wstring root = LogDirectory();
            folder = backup::Create(backup::DefaultGameRoot(root), root + L"\\Backups", "Перед удержанием оценки за матч (оверлей)");
        } catch (const std::exception& e) {
            error = e.what();
        }
        std::lock_guard<std::mutex> guard(g_lock);
        g_backupRunning = false;
        if (error.empty()) { g_backupDone = true; g_backupFolder = folder; }
        else { g_backupError = error; Log("match: бэкап не создан: %s", error.c_str()); }
    });
}

} // namespace

void MatchPage()
{
    std::lock_guard<std::mutex> guard(g_lock);
    if (g_stopped) return;
    ImGui::TextWrapped("Во время матча карьеры оценка вашего игрока держится на 10.0. Включите галочку один раз: "
                       "дальше удержание работает в каждом матче само, даже при закрытом меню.");
    bool hold = settings::GetBool(kHoldKey);
    if (ImGui::Checkbox("Держать оценку 10.0 в каждом матче", &hold)) {
        settings::SetBool(kHoldKey, hold);
        Audit(std::string(hold ? "MATCH_RATING_HOLD_ON" : "MATCH_RATING_HOLD_OFF") + " PID=" + std::to_string(GetCurrentProcessId()) +
              " ID=" + std::to_string(g_dbid));
    }
    ImGui::Spacing();
    const mr::Status& s = g_status;
    if (!s.supported) {
        ImGui::TextColored(ImVec4(1.0f, 0.45f, 0.4f, 1.0f), "%s", s.reason.c_str());
    } else if (!s.match || !s.found) {
        ImGui::TextDisabled("%s", s.reason.empty() ? "Матч не идёт." : s.reason.c_str());
    } else {
        ImGui::Text("Матч идёт · %s", s.name.empty() ? "ваш игрок" : s.name.c_str());
        ImGui::SameLine();
        if (s.rating >= 9.95f) ImGui::TextColored(ImVec4(0.4f, 0.9f, 0.5f, 1.0f), "оценка %.1f", s.rating);
        else ImGui::Text("оценка %.1f", s.rating);
        if (!s.reason.empty()) ImGui::TextColored(ImVec4(1.0f, 0.75f, 0.35f, 1.0f), "%s", s.reason.c_str());
    }
    if (hold && g_backupRunning) ImGui::TextDisabled("Копирую сохранения перед первой записью...");
    if (hold && !g_backupError.empty())
        ImGui::TextColored(ImVec4(1.0f, 0.45f, 0.4f, 1.0f), "Резервная копия не создана, оценка не пишется: %s", g_backupError.c_str());
    if (!g_backupFolder.empty()) ImGui::TextDisabled("Резервная копия: Backups\\%s", Narrow(backup::FolderName(g_backupFolder)).c_str());
    ImGui::Spacing();
    ImGui::PushStyleColor(ImGuiCol_Text, ImGui::GetStyleColorVec4(ImGuiCol_TextDisabled));
    ImGui::TextWrapped("В конце тайма и матча игра пересчитывает оценку сама. Проверьте после матча, какая оценка "
                       "осталась в итогах; во время игры табло показывает 10.0.");
    ImGui::PopStyleColor();
}

void BoostPage()
{
    std::lock_guard<std::mutex> guard(g_lock);
    if (g_stopped) return;
    ImGui::TextWrapped("Усиление действует только в матчах и только на вашего игрока. Атрибуты выше 99 игра обрезает до 100, "
                       "поэтому здесь меняются множители, которые игра применяет поверх атрибутов.");
    ImGui::SeparatorText("Скорость");
    bool speedOn = settings::GetBool("boost.speed.on");
    int speedPct = SpeedPct();
    if (ImGui::Checkbox("Ускорить моего игрока", &speedOn)) {
        settings::SetBool("boost.speed.on", speedOn);
        Audit(std::string(speedOn ? "SPEED_BOOST_ON" : "SPEED_BOOST_SET_OFF") + " PID=" + std::to_string(GetCurrentProcessId()) + " PCT=" + std::to_string(speedPct));
    }
    ImGui::SetNextItemWidth(ImGui::GetFontSize() * 12.0f);
    if (ImGui::SliderInt("Множитель скорости, %", &speedPct, 100, 160)) settings::SetInt("boost.speed.pct", speedPct);
    const mr::Status& s = g_status;
    if (speedOn) {
        if (s.speedHeld) {
            // Предел скорости = чистый предел (без ползунков) * множитель. До усиления множитель = исходный (ползунок).
            const float before = s.speedBase * s.speedOrig, gain = before > 0.0f ? (s.speedNow / before - 1.0f) * 100.0f : 0.0f;
            ImGui::TextColored(ImVec4(0.4f, 0.9f, 0.5f, 1.0f), "Держится: множитель скорости ×%.2f (был ×%.2f).", s.speedMod, s.speedOrig);
            if (s.speedBase > 0.0f && before > 0.0f) {
                ImGui::TextDisabled("Предел скорости игрока: до усиления %.3f, сейчас %.3f (%+.0f%%).", before, s.speedNow, gain);
                if (s.speedOrig < 0.999f)
                    ImGui::TextDisabled("Ползунок скорости в настройках матча понижает её до ×%.2f; чтобы бегать быстрее обычного, нужен множитель больше %.0f%%.",
                                        s.speedOrig, 100.0f / s.speedOrig);
                if (s.speedMod > s.speedOrig * 1.001f && s.speedNow <= before * 1.001f)
                    ImGui::TextColored(ImVec4(1.0f, 0.75f, 0.35f, 1.0f),
                                       "Игра пока не применила множитель (обновляет раз в несколько кадров). Если так и останется, пока вы "
                                       "управляете игроком, значит настройки усталости отключают его для управляемого игрока.");
            }
        } else {
            ImGui::TextDisabled("%s", s.speedReason.empty() ? "Включится в матче." : s.speedReason.c_str());
        }
    }
    ImGui::SeparatorText("Мощный удар (L1 + R1)");
    bool shotOn = settings::GetBool("boost.shot.on");
    int shotPct = ShotPct();
    if (ImGui::Checkbox("Усилить мощный удар", &shotOn)) {
        settings::SetBool("boost.shot.on", shotOn);
        Audit(std::string(shotOn ? "SHOT_POWER_ON" : "SHOT_POWER_SET_OFF") + " PID=" + std::to_string(GetCurrentProcessId()) + " PCT=" + std::to_string(shotPct));
    }
    ImGui::SetNextItemWidth(ImGui::GetFontSize() * 12.0f);
    if (ImGui::SliderInt("Множитель мощного удара, %", &shotPct, 100, 150)) settings::SetInt("boost.shot.pct", shotPct);
    if (shotOn) {
        if (s.shotHeld) ImGui::TextColored(ImVec4(0.4f, 0.9f, 0.5f, 1.0f), "Держится: множитель скорости мяча при мощном ударе ×%.2f.", shotPct / 100.0);
        else ImGui::TextDisabled("%s", s.shotReason.empty() ? "Включится в матче." : s.shotReason.c_str());
    }
    ImGui::PushStyleColor(ImGuiCol_Text, ImGui::GetStyleColorVec4(ImGuiCol_TextDisabled));
    ImGui::TextWrapped("Скорость меняет личный множитель вашего игрока, другие игроки не затрагиваются. Множитель мощного удара в игре общий "
                       "для всех владельцев «Пушечного удара+», поэтому он поднимается, только пока этот стиль в матче есть у вас одного, "
                       "и возвращается после матча. Обычный и плассированный удары так поднять нельзя: их множитель у всех игроков общий.");
    ImGui::PopStyleColor();
}

void MatchTick()
{
    std::unique_lock<std::mutex> guard(g_lock, std::try_to_lock);
    if (!guard.owns_lock() || g_stopped || g_unloading) return;
    const ULONGLONG now = GetTickCount64();
    const bool hold = settings::GetBool(kHoldKey);
    if (!hold && (settings::GetBool("boost.speed.on") || settings::GetBool("boost.shot.on")) && now - g_lastStatus >= 100) g_lastStatus = 0;
    if (!hold && now - g_lastStatus < kStatusPeriodMs) return;   // защите от травм хватает 4 проверок в секунду
    g_lastStatus = now;
    if ((g_dbid == 0 || !g_status.found) && now - g_lastPlayer >= kPlayerRefreshMs) {
        g_lastPlayer = now;
        g_dbid = ps::CreatedPlayerId();
    }
    std::vector<std::string> events;
    // Защита от травм и усиление пишут только данные текущего матча (пересоздаются на каждый матч) и общий
    // множитель удара (возвращается после матча), бэкап сохранений им не нужен.
    mr::Options options;
    options.holdRating = hold && g_backupDone;
    options.preventInjury = settings::GetBool("injury.hold");
    if (settings::GetBool("boost.speed.on")) options.speedFactor = SpeedPct() / 100.0f;
    if (settings::GetBool("boost.shot.on")) options.shotFactor = ShotPct() / 100.0f;
    g_status = g_holder.Tick(g_dbid, options, events);
    if (!g_status.diag.empty()) Log("%s", g_status.diag.c_str());
    // Копия сохранений — только когда есть что держать: матч идёт и игрок найден (не в меню и не без карьеры).
    if (hold && !g_backupDone && g_backupError.empty() && g_status.found) StartBackup();
    for (const auto& e : events) {
        std::string line = e;
        if (!g_backupFolder.empty()) line += " BACKUP=" + Narrow(backup::FolderName(g_backupFolder));
        Audit(line);
    }
}

bool MatchInjuryGuard(std::string& reason)
{
    std::lock_guard<std::mutex> guard(g_lock);
    reason = g_status.injuryReason;
    if (reason.empty() && !g_status.injuryGuard) reason = g_status.reason;
    return g_status.injuryGuard;
}

void MatchShutdown()
{
    std::thread backupThread;
    {
        std::lock_guard<std::mutex> guard(g_lock);
        g_stopped = true;
        backupThread = std::move(g_backupThread);
    }
    if (backupThread.joinable()) backupThread.join();   // поток бэкапа берёт g_lock в конце — ждём без него
    std::lock_guard<std::mutex> guard(g_lock);
    std::vector<std::string> events;
    // Вернуть множитель скорости (под секцией игры, если матч ещё идёт) и общий множитель удара.
    mr::Options off;
    g_holder.Tick(g_dbid, off, events);
    g_holder.RestoreShared(events);   // общий множитель удара не остаётся поднятым после выключения оверлея
    for (const auto& e : events) Audit(e);
    g_holder.Reset();
    g_status = mr::Status();
}

void MatchResume()
{
    std::lock_guard<std::mutex> guard(g_lock);
    g_stopped = false;
    g_backupError.clear();
}

void MatchProcessExit()
{
    if (g_backupThread.joinable()) g_backupThread.detach();
}

} // namespace fc::overlay
