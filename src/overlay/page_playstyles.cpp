// Вкладка «Стили игры»: обычные и «плюс»-стили созданного игрока карьеры, применение, возврат исходных
// и удержание после матчей (игра пересобирает маски после каждого матча и дня).
//
// Автовключение: включённое удержание и выбранные маски сохраняются в overlay-settings.ini (playstyles.*).
// После следующего запуска PlaystylesTick сам находит того же созданного игрока, как только карьера загружена,
// и снова держит сохранённые маски; после «Найти игрока» — тоже. Сохранённое удержание снимает только пользователь
// (галочка, «Вернуть исходные», «Не включать автоматически»). Если в загруженной карьере другой созданный игрок,
// сохранённые маски не пишутся. Неудачные попытки повторяются с растущей паузой, после 6 подряд — до перезапуска.
#include "overlay.h"
#include "settings.h"
#include "../core/backup.h"
#include "../core/memory.h"
#include "../core/playstyles.h"

#include "imgui.h"

#include <algorithm>
#include <cstdio>
#include <fstream>
#include <mutex>
#include <string>
#include <thread>

namespace fc::overlay {
namespace {

constexpr int kMaxBits = 32;
constexpr ULONGLONG kHoldPeriodMs = 3000;
constexpr ULONGLONG kAutoWaitMs = 10000;   // автовключение: проверка «карьера загружена» раз в 10 с

// Подписи битов в FC 27 (русский интерфейс игры), подтверждены в игре.
// TRAIT2: биты 4 и 5 («Широкий охват», «Отражение») подтверждены в игре; остальные — по таблице черт в FC27.exe
// (147B753D8: черта 30+n = бит n TRAIT2), русские названия — пояснения.
const char* const kHint1[30] = {
    "Прицельный удар", "Парашют", "Пушечный удар", "Стандарты", "Точные удары головой",
    "Акробатика", "Мощный удар низом", "Новаторство", "Разрезающий пас", "Выверенный пас",
    "Длинный пас", "Тики-така", "Резаный пас", "Изобретательность", "Активная оборона",
    "Блок", "Перехват", "Предчувствие", "Подкат", "Верховой бастион",
    "Техничность", "Резвость", "Первое касание", "Трюкачество", "Неподступность",
    "Скороход", "Упорство", "Дальний вброс", "Борьба", "Напор"};
const char* const kHint2[17] = {
    "вратарь: дальний ввод рукой", "вратарь: сейвы ногами", "вратарь: выходы на навесы", "вратарь: выходы из ворот",
    "Широкий охват", "Отражение", "ИИ: удары издали", "ИИ: ранние навесы", "скрытая: надёжный игрок",
    "скрытая: командный игрок", "скрытая: игрок одного клуба", "скрытая: склонность к травмам (вредная!)",
    "скрытая: лидер", "скрытая: суперзамена", "бит 14", "бит 15", "бит 16"};

std::mutex g_lock;                          // render-поток и поток бэкапа
std::unique_ptr<ps::Session> g_session;
ps::Player g_player;
bool g_havePlayer = false;
ps::Masks g_original, g_want;               // исходные (при первом «Найти») и выбранные
bool g_hold = false;
ULONGLONG g_lastHold = 0;
std::string g_message;
bool g_messageError = false;
char g_names[2][kMaxBits][96] = {};         // редактируемые подписи
bool g_namesLoaded = false;

std::thread g_backupThread;
bool g_backupRunning = false, g_backupDone = false, g_applyAfterBackup = false;
std::wstring g_backupFolder;
bool g_stopped = false;
settings::Retry g_retry;
bool g_autoApply = false;                   // отложенное применение запланировано автовключением, а не кнопкой

void SetMessage(const std::string& text, bool error)
{
    g_message = text;
    g_messageError = error;
    Log("playstyles: %s", text.c_str());
}

std::wstring NamesPath() { return LogDirectory() + L"\\playstyle-names.txt"; }

void LoadNames()
{
    g_namesLoaded = true;
    for (int i = 0; i < 30; ++i) snprintf(g_names[0][i], sizeof(g_names[0][i]), "%s", kHint1[i]);
    for (int i = 0; i < 17; ++i) snprintf(g_names[1][i], sizeof(g_names[1][i]), "%s", kHint2[i]);
    std::ifstream in(NamesPath());
    std::string line;
    while (std::getline(in, line)) {   // "1:17=Скороход"
        int group = 0, bit = 0, used = 0;
        if (sscanf_s(line.c_str(), "%d:%d=%n", &group, &bit, &used) < 2 || used == 0) continue;
        if (group < 1 || group > 2 || bit < 0 || bit >= kMaxBits) continue;
        std::string name = line.substr(static_cast<size_t>(used));
        if (!name.empty() && name.back() == '\r') name.pop_back();
        // Подписи TRAIT2 из прежних версий (со сдвигом битов, с «?») не перекрывают исправленные.
        if (group == 2 && (name.rfind("? ", 0) == 0 || name == "бит 11" || name == "бит 12" || name == "бит 13")) continue;
        snprintf(g_names[group - 1][bit], sizeof(g_names[0][0]), "%s", name.c_str());
    }
}

void SaveNames()
{
    std::ofstream out(NamesPath(), std::ios::trunc);
    for (int g = 0; g < 2; ++g)
        for (int b = 0; b < (g == 0 ? 30 : 17); ++b) out << (g + 1) << ':' << b << '=' << g_names[g][b] << '\n';
}

void AuditMasks(const char* event, const ps::Masks& before, const ps::Masks& after, const std::string& extra = {})
{
    Audit(std::string(event) + " PID=" + std::to_string(GetCurrentProcessId()) + " ID=" + std::to_string(g_player.id) +
          " MASKS=" + before.Text() + ">" + after.Text() + extra);
}

void ApplyNow(const ps::Masks& wanted, const char* event)
{
    ps::Masks want = wanted;
    EnforceInjuryTraits(want);   // при включённой защите от травм вредная черта не возвращается
    ps::Masks before = g_player.masks;
    std::string extra = g_backupFolder.empty() ? std::string() : " BACKUP=" + Narrow(backup::FolderName(g_backupFolder));
    std::string error = g_session->Apply(g_player, want);
    AuditMasks(event, before, g_player.masks, error.empty() ? extra + " RESULT=OK" : extra + " RESULT=ERROR");
    if (error.empty()) SetMessage("Стили записаны. Откройте экран игрока, чтобы увидеть их в игре.", false);
    else SetMessage(error, true);
}

// Бэкап сохранений один раз за сеанс; применение ждёт его завершения.
void RequestApply()
{
    if (g_backupDone) { ApplyNow(g_want, "PLAYSTYLES_APPLY"); return; }
    g_applyAfterBackup = true;
    if (g_backupRunning) return;
    if (g_backupThread.joinable()) g_backupThread.join();
    g_backupRunning = true;
    SetMessage("Копирую сохранения перед первой записью...", false);
    g_backupThread = std::thread([] {
        std::wstring folder;
        std::string error;
        try {
            std::wstring root = LogDirectory();
            folder = backup::Create(backup::DefaultGameRoot(root), root + L"\\Backups", "Перед изменением стилей игры (оверлей)");
        } catch (const std::exception& e) {
            error = e.what();
        }
        std::lock_guard<std::mutex> guard(g_lock);
        g_backupRunning = false;
        if (error.empty()) { g_backupDone = true; g_backupFolder = folder; }
        else { g_applyAfterBackup = false; SetMessage("Резервная копия не создана, запись отменена: " + error, true); }
    });
}

// Игрок только что прочитан (g_player): если удержание запомнено для него же, держим сохранённые маски. Под g_lock.
bool ResumeSavedHold()
{
    if (g_hold || !settings::GetBool("playstyles.hold")) return false;
    const int saved = settings::GetInt("playstyles.player", 0);
    if (saved != 0 && saved != g_player.id) return false;
    g_want.trait1 = settings::GetInt("playstyles.trait1", g_player.masks.trait1);
    g_want.trait2 = settings::GetInt("playstyles.trait2", g_player.masks.trait2);
    g_want.icon1 = settings::GetInt("playstyles.icon1", g_player.masks.icon1);
    g_want.icon2 = settings::GetInt("playstyles.icon2", g_player.masks.icon2);
    g_hold = true;
    g_lastHold = 0;
    AuditMasks("PLAYSTYLES_HOLD_ON", g_player.masks, g_want, " AUTO=1");
    SetMessage("Удержание стилей включено само (запомнено с прошлого раза).", false);
    if (!g_backupDone) { RequestApply(); g_autoApply = true; }
    return true;
}

void FindPlayer()
{
    try {
        if (!g_session) g_session = ps::Session::Open();
        std::vector<int> ids = g_session->CreatedPlayers();
        if (ids.empty()) { SetMessage("Созданный игрок не найден. Загрузите карьеру игрока.", true); return; }
        if (ids.size() > 1) Log("playstyles: созданных игроков %zu, берётся первый (%d)", ids.size(), ids.front());
        g_player = g_session->Read(ids.front());
        g_havePlayer = true;
        g_original = g_player.masks;
        if (!g_hold) g_want = g_player.masks;   // при включённом удержании выбранные стили не сбрасываются
        g_retry.Reset();
        SetMessage("Игрок найден. Отметьте стили и нажмите «Применить».", false);
        ResumeSavedHold();
    } catch (const std::exception& e) {
        g_session.reset();
        g_havePlayer = false;
        SetMessage(e.what(), true);
    }
}

void StopHold(const char* reason)
{
    if (!g_hold) return;
    g_hold = false;
    Audit("PLAYSTYLES_HOLD_OFF PID=" + std::to_string(GetCurrentProcessId()) + " REASON=" + reason);
}

// Пользователь выключил удержание: при следующем запуске оно само не включится.
void ForgetHold() { settings::SetBool("playstyles.hold", false); }

// Удержание включено: запомнить игрока и маски, которые держим.
void RememberHold()
{
    settings::SetMany({{"playstyles.player", std::to_string(g_player.id)},
                       {"playstyles.trait1", std::to_string(g_want.trait1)},
                       {"playstyles.trait2", std::to_string(g_want.trait2)},
                       {"playstyles.icon1", std::to_string(g_want.icon1)},
                       {"playstyles.icon2", std::to_string(g_want.icon2)},
                       {"playstyles.hold", "1"}});
}

// Автовключение из PlaystylesTick: тихий поиск того же игрока и удержание сохранённых масок.
void AutoResume()
{
    const ULONGLONG now = GetTickCount64();
    g_retry.Wait(now, kAutoWaitMs);
    const int saved = settings::GetInt("playstyles.player", 0);
    std::vector<int> ids;
    try {
        if (!g_session) g_session = ps::Session::Open();
        ids = g_session->CreatedPlayers();
    } catch (const std::exception&) {
        g_session.reset();                     // база ещё не загружена: проверим через 10 с
        return;
    }
    if (ids.empty()) return;                   // карьера не загружена
    if (saved != 0 && std::find(ids.begin(), ids.end(), saved) == ids.end()) {
        // Загружена карьера с другим созданным игроком: чужие маски не пишем (проверка дешёвая — без увеличения паузы).
        SetMessage("Сохранённые стили относятся к игроку " + std::to_string(saved) + ", а в этой карьере игрок " + std::to_string(ids.front()) +
                       ". Автовключение пропущено: нажмите «Найти игрока» и включите удержание вручную.", false);
        return;
    }
    try {
        g_player = g_session->Read(saved != 0 ? saved : ids.front());
    } catch (const std::exception& e) {
        g_session.reset();
        g_retry.Failed(now);                   // строка не читается: пауза растёт, чтобы не копировать таблицу каждые 10 с
        static std::string last;               // под g_lock; одна и та же причина не пишется в журнал каждый раз
        if (last != e.what()) { last = e.what(); Log("playstyles: автовключение: %s", e.what()); }
        return;
    }
    g_havePlayer = true;
    g_original = g_player.masks;
    g_want = g_player.masks;
    ResumeSavedHold();
}

bool BitRow(int group, int bit, int& normal, int& plus, int liveNormal, int livePlus)
{
    bool changed = false;
    ImGui::TableNextRow();
    ImGui::PushID(group * 100 + bit);
    ImGui::TableNextColumn();
    bool n = (normal >> bit) & 1, p = (plus >> bit) & 1;
    if (ImGui::Checkbox("##n", &n)) { normal ^= 1 << bit; changed = true; }
    ImGui::TableNextColumn();
    if (ImGui::Checkbox("##p", &p)) { plus ^= 1 << bit; changed = true; }
    ImGui::TableNextColumn();
    ImGui::SetNextItemWidth(-FLT_MIN);
    ImGui::InputText("##name", g_names[group][bit], sizeof(g_names[group][bit]));
    if (ImGui::IsItemDeactivatedAfterEdit()) SaveNames();
    ImGui::TableNextColumn();
    bool ln = (liveNormal >> bit) & 1, lp = (livePlus >> bit) & 1;
    if (lp) ImGui::TextColored(ImVec4(1.0f, 0.8f, 0.3f, 1.0f), "плюс");
    else if (ln) ImGui::TextColored(ImVec4(0.4f, 0.9f, 0.5f, 1.0f), "есть");
    else ImGui::TextDisabled("—");
    ImGui::TableNextColumn();
    ImGui::TextDisabled("%d:%d", group + 1, bit);
    ImGui::PopID();
    return changed;
}

} // namespace

void PlaystylesPage()
{
    std::lock_guard<std::mutex> guard(g_lock);
    if (g_stopped) return;
    if (!g_namesLoaded) LoadNames();

    ImGui::TextWrapped("Загрузите карьеру игрока. Игра пересобирает стили после матчей, поэтому для постоянного "
                       "эффекта включите «Держать после матчей».");
    if (ImGui::Button("Найти игрока")) FindPlayer();
    if (g_havePlayer) {
        ImGui::SameLine();
        ImGui::Text("Игрок %d · рейтинг %d", g_player.id, g_player.overall);
    }
    if (!g_havePlayer) {
        if (settings::GetBool("playstyles.hold")) {
            ImGui::TextDisabled(g_retry.GaveUp() ? "Автовключение остановлено до перезапуска игры. «Найти игрока» включит его снова."
                                                 : "Автовключение: жду загрузки карьеры игрока, затем сохранённые стили снова будут удерживаться.");
            ImGui::SameLine();
            if (ImGui::SmallButton("Не включать автоматически")) {
                ForgetHold();
                SetMessage("Автовключение удержания стилей отменено.", false);
            }
        }
        if (!g_message.empty()) ImGui::TextColored(g_messageError ? ImVec4(1.0f, 0.45f, 0.4f, 1.0f) : ImVec4(0.8f, 0.8f, 0.8f, 1.0f), "%s", g_message.c_str());
        return;
    }

    const int bits1 = g_session->Bits1(), bits2 = g_session->Bits2();
    const int all1 = static_cast<int>((1u << bits1) - 1);
    // «Все» трогают только TRAIT1: биты TRAIT2 в FC 27 не подтверждены, среди них могут быть вредные скрытые черты.
    if (ImGui::Button("Все стили")) g_want.trait1 = all1;
    ImGui::SameLine();
    if (ImGui::Button("Все «плюс»")) { g_want.trait1 = all1; g_want.icon1 = all1; }
    ImGui::SameLine();
    if (ImGui::Button("Как сейчас в игре")) g_want = g_player.masks;
    ImGui::SameLine();
    if (ImGui::Button("Снять все")) g_want.trait1 = g_want.icon1 = 0;

    const float tableHeight = ImGui::GetContentRegionAvail().y - ImGui::GetFrameHeightWithSpacing() * 3.2f;
    if (ImGui::BeginTable("styles", 5, ImGuiTableFlags_Borders | ImGuiTableFlags_RowBg | ImGuiTableFlags_ScrollY | ImGuiTableFlags_SizingFixedFit,
                          ImVec2(0, tableHeight > 120 ? tableHeight : 120))) {
        ImGui::TableSetupScrollFreeze(0, 1);
        ImGui::TableSetupColumn("Обычн.");
        ImGui::TableSetupColumn("Плюс");
        ImGui::TableSetupColumn("Стиль (подпись можно изменить)", ImGuiTableColumnFlags_WidthStretch);
        ImGui::TableSetupColumn("В игре");
        ImGui::TableSetupColumn("Бит");
        ImGui::TableHeadersRow();
        for (int b = 0; b < bits1 && b < 30; ++b) BitRow(0, b, g_want.trait1, g_want.icon1, g_player.masks.trait1, g_player.masks.icon1);
        ImGui::TableNextRow();
        ImGui::TableNextColumn();
        ImGui::TableNextColumn();
        ImGui::TableNextColumn();
        ImGui::TextDisabled("TRAIT2: вратарские и скрытые черты — меняйте осторожно");
        for (int b = 0; b < bits2 && b < 17; ++b) BitRow(1, b, g_want.trait2, g_want.icon2, g_player.masks.trait2, g_player.masks.icon2);
        ImGui::EndTable();
    }

    ImGui::BeginDisabled(g_backupRunning);
    if (ImGui::Button("Применить")) { g_autoApply = false; RequestApply(); }
    ImGui::SameLine();
    if (ImGui::Button("Вернуть исходные")) { StopHold("restore"); ForgetHold(); g_want = g_original; RequestApply(); }
    ImGui::EndDisabled();
    ImGui::SameLine();
    bool hold = g_hold;
    if (ImGui::Checkbox("Держать после матчей", &hold)) {
        if (hold) {
            g_hold = true;
            g_lastHold = 0;
            AuditMasks("PLAYSTYLES_HOLD_ON", g_player.masks, g_want);
            RememberHold();
            if (!g_backupDone) RequestApply();
        } else {
            StopHold("user");
            ForgetHold();
            // Применение, которое запланировало само автовключение (ждёт бэкапа), тоже отменяется.
            if (g_autoApply && g_applyAfterBackup) { g_applyAfterBackup = false; SetMessage("Удержание выключено, стили не записаны.", false); }
            g_autoApply = false;
        }
    }
    if (g_hold) {
        ImGui::SameLine();
        ImGui::TextDisabled("(запомнено: включится само при следующем запуске)");
    }
    if (!g_message.empty())
        ImGui::TextColored(g_messageError ? ImVec4(1.0f, 0.45f, 0.4f, 1.0f) : ImVec4(0.8f, 0.8f, 0.8f, 1.0f), "%s", g_message.c_str());
}

void PlaystylesTick()
{
    std::unique_lock<std::mutex> guard(g_lock, std::try_to_lock);
    if (!guard.owns_lock() || g_stopped) return;
    if (!g_havePlayer && !g_backupRunning && settings::GetBool("playstyles.hold") && g_retry.Due(GetTickCount64())) AutoResume();
    if (!g_havePlayer || !g_session) return;
    if (g_applyAfterBackup && g_backupDone) {
        g_applyAfterBackup = false;
        ApplyNow(g_want, "PLAYSTYLES_APPLY");
    }
    ULONGLONG now = GetTickCount64();
    if (now - g_lastHold < kHoldPeriodMs) return;
    g_lastHold = now;
    if (!g_session->Refresh(g_player)) {
        // Строка переехала (смена сезона, загрузка): ищем игрока заново, иначе останавливаем удержание.
        try {
            g_player = g_session->Read(g_player.id);
        } catch (const std::exception& e) {
            StopHold("player-lost");
            g_havePlayer = false;
            g_session.reset();
            if (settings::GetBool("playstyles.hold"))
                SetMessage(std::string("Игрок больше не найден: ") + e.what() + " Ищу заново, удержание включится само.", false);
            else
                SetMessage(std::string("Игрок больше не найден: ") + e.what() + " Нажмите «Найти игрока».", true);
            return;
        }
    }
    EnforceInjuryTraits(g_want);
    if (g_hold) RememberHold();   // маски можно менять и при включённом удержании; файл пишется, только если они изменились
    if (g_hold && g_backupDone && g_player.masks != g_want) ApplyNow(g_want, "PLAYSTYLES_HOLD");
}

void PlaystylesShutdown()
{
    std::thread backupThread;
    {
        std::lock_guard<std::mutex> guard(g_lock);
        g_stopped = true;
        StopHold("unload");
        backupThread = std::move(g_backupThread);
    }
    if (backupThread.joinable()) backupThread.join();   // поток бэкапа берёт g_lock в конце — ждём без него
    std::lock_guard<std::mutex> guard(g_lock);
    g_session.reset();
    g_havePlayer = false;
    g_retry.Reset();
}

void PlaystylesResume()
{
    std::lock_guard<std::mutex> guard(g_lock);
    g_stopped = false;
}

void PlaystylesProcessExit()
{
    if (g_backupThread.joinable()) g_backupThread.detach();
}

} // namespace fc::overlay
