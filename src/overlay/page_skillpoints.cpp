// Вкладка «Очки навыков»: автопоиск по профилю сборки и ручной поиск с отсевом,
// запись с проверкой ожидаемого значения, отмена и удержание. Всё долгое — в фоновом потоке.
//
// Замки: поток рендера берёт ImGuiMutex + render mutex, затем g_lock (SkillPointsPage) или только g_lock
// (SkillPointsTick, try_lock). Фоновый поток берёт только g_lock. Никто не ждёт фоновый поток (join),
// удерживая g_lock: SkillPointsShutdown и SkillPointsTick забирают std::thread под замком, а join делают без него.
//
// Автовключение: удержание очков, найденных автопоиском, и его значение сохраняются в overlay-settings.ini
// (skillpoints.*); удержание адресов из ручного поиска живёт только до закрытия игры. Если адресов нет (новый
// запуск игры, другая карьера, End и повторное включение), SkillPointsTick сам запускает автопоиск, как только
// загружена карьера с созданным игроком, и снова включает удержание. После «Найти очки» оно тоже включается само.
// Сохранённое удержание снимают только пользователь (галочка, «Не включать автоматически») и «Отменить запись».
// Повторы автопоиска идут с растущей паузой, после 6 неудач подряд автовключение в этом сеансе сдаётся.
#include "overlay.h"
#include "settings.h"
#include "../core/backup.h"
#include "../core/memory.h"
#include "../core/playstyles.h"
#include "../core/scanner.h"
#include "../core/skillpoints.h"

#include "imgui.h"

#include <cinttypes>
#include <cstdio>
#include <mutex>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

namespace fc::overlay {
namespace {

constexpr size_t kMaxListed = 16;          // запись открывается при <= 16 кандидатах
constexpr int kMinChanges = 2;             // ... и после двух изменений числа в игре
constexpr int kMaxValue = 9999;            // предел нового значения в поле ввода
constexpr int kMaxHeldValue = 1000000;     // предел удерживаемого значения (как в проверке записи): игра может начислить больше 9999
constexpr ULONGLONG kHoldPeriodMs = 2000;
constexpr int32_t kHoldMaxSpend = 200;     // удержание возвращает значение, только если игра уменьшила его не больше чем на столько
constexpr ULONGLONG kDisplayRefreshMs = 250;

struct Target {
    uintptr_t address = 0;
    uintptr_t allocationBase = 0;
    int32_t known = 0;                     // последнее подтверждённое значение (ожидаемое при записи)
    std::string role;
    bool selected = false;
    int32_t shown = 0;                     // значение для таблицы, перечитывается раз в kDisplayRefreshMs
    bool shownOk = false;
    ULONGLONG shownAt = 0;                 // 0 — ещё не читалось
};

struct Edit { uintptr_t address, allocationBase; int32_t before, after; };

// --- Состояние. Значения, которые ищутся, лежат в статической памяти DLL (образ исключён из поиска). ---
std::mutex g_lock;                         // защищает всё ниже, что трогает фоновый поток
std::thread g_worker;
bool g_shutdown = false;                   // под g_lock: начата выгрузка, новых задач и записей не будет
std::atomic<bool> g_busy{false};
std::atomic<bool> g_cancel{false};
std::string g_progress;                    // строка прогресса фоновой задачи
std::string g_message;                     // итог последней операции
bool g_messageError = false;

scan::Result g_scan;                       // ручной поиск
bool g_haveScan = false;
std::vector<Target> g_targets;             // текущие адреса (из автопоиска или из отсева)
bool g_targetsFromAuto = false;
std::string g_autoReason;
std::vector<std::vector<Edit>> g_history;  // пакеты записей для «Отменить»
std::wstring g_lastBackup;                 // папка бэкапа для текущего набора адресов
std::string g_backupNote;

int g_searchValue = 0;                     // поле «Текущее число очков»
int g_newValue = 50;                       // поле «Новое значение»
bool g_hold = false;
int g_holdValue = 0;
ULONGLONG g_lastHold = 0;

std::string g_version;
long long g_processStartTicks = 0;

constexpr ULONGLONG kNoCareerWaitMs = 10000;
const char* const kHoldKey = "skillpoints.hold";
const char* const kValueKey = "skillpoints.value";
settings::Retry g_retry;                   // под g_lock: когда снова пробовать автовключение
ULONGLONG g_holdSince = 0;                 // под g_lock: когда включено удержание (счётчик неудач обнуляется через минуту)
constexpr ULONGLONG kHoldStableMs = 60000;

// Уровень архетипа (только для адреса из автопоиска).
sp::Archetype g_arch;
std::string g_archError;
ULONGLONG g_archReadAt = 0;
int g_targetLevel = 0;
bool g_xpOnly = false;

void SetMessage(const std::string& text, bool error)
{
    g_message = text;
    g_messageError = error;
    Log("skillpoints: %s", text.c_str());
}

std::string Hex(uintptr_t address)
{
    char text[32];
    snprintf(text, sizeof(text), "%llX", static_cast<unsigned long long>(address));
    return text;
}

// Выключает удержание (если было включено) и пишет причину в changes.log. Вызывается под g_lock.
void StopHold(const char* reason)
{
    if (!g_hold) return;
    g_hold = false;
    Audit("SKILLPOINTS_HOLD_OFF PID=" + std::to_string(GetCurrentProcessId()) + " REASON=" + reason);
    // Решение пользователя запоминается; остальные причины (другая карьера, выгрузка, новый поиск) — нет.
    if (std::string_view(reason) == "user" || std::string_view(reason) == "undo") settings::SetBool(kHoldKey, false);
}

long long ProcessStartTicks()
{
    FILETIME created{}, exited{}, kernel{}, user{};
    if (!GetProcessTimes(GetCurrentProcess(), &created, &exited, &kernel, &user)) return 0;
    ULARGE_INTEGER v;
    v.LowPart = created.dwLowDateTime;
    v.HighPart = created.dwHighDateTime;
    return static_cast<long long>(v.QuadPart + 504911232000000000ULL);  // .NET DateTime.Ticks (UTC)
}

template <typename Fn>
void RunInBackground(Fn job)
{
    // Вызывается из SkillPointsPage под g_lock, поэтому сам g_lock здесь не берёт.
    if (g_shutdown || g_unloading) return;
    if (g_busy.exchange(true)) return;
    // Прежний поток уже снял g_busy и больше не берёт g_lock, поэтому join под замком не блокирует его.
    // Обычно его уже забрал SkillPointsTick.
    if (g_worker.joinable()) g_worker.join();
    g_cancel = false;                      // g_shutdown == false: выгрузка ещё не начиналась
    g_progress.clear();
    g_worker = std::thread([job]() {
        try {
            job();
        } catch (const std::exception& e) {
            std::lock_guard<std::mutex> guard(g_lock);
            SetMessage(e.what(), true);
        } catch (...) {
            std::lock_guard<std::mutex> guard(g_lock);
            SetMessage("Неизвестная ошибка фоновой операции.", true);
        }
        g_busy = false;                    // последнее обращение потока к общему состоянию
    });
}

void ProgressCallback(const std::string& text)
{
    std::lock_guard<std::mutex> guard(g_lock);
    g_progress = text;
}

// Бэкап сохранений один раз на набор адресов (новый поиск или автопоиск сбрасывают его).
// Вызывается из фонового потока без удержания g_lock.
std::wstring EnsureBackup(const char* reason)
{
    {
        std::lock_guard<std::mutex> guard(g_lock);
        if (!g_lastBackup.empty()) return g_lastBackup;
    }
    std::wstring root = LogDirectory();
    std::wstring folder = backup::Create(backup::DefaultGameRoot(root), root + L"\\Backups", reason);
    std::lock_guard<std::mutex> guard(g_lock);
    g_lastBackup = folder;
    g_backupNote = "Резервная копия: Backups\\" + Narrow(backup::FolderName(folder));
    return folder;
}

void ResetTargets(const char* reason)
{
    StopHold(reason);
    g_targets.clear();
    g_history.clear();
    g_lastBackup.clear();
    g_backupNote.clear();
}

void TargetsFromScan()
{
    g_targets.clear();
    g_targetsFromAuto = false;
    if (g_scan.count > kMaxListed) return;
    for (const auto& c : scan::List(g_scan, kMaxListed)) {
        Target t;
        t.address = c.address;
        t.allocationBase = c.allocationBase;
        t.known = g_scan.value;
        t.role = "кандидат";
        g_targets.push_back(t);
    }
    // Две копии с одинаковым значением — обычная картина для очков: выбираем обе сразу.
    bool all = g_targets.size() <= 2;
    for (auto& t : g_targets) t.selected = all;
}

// Удержание записало held в адрес t: «Отменить» должна вернуть исходное значение, а не прежнее записанное.
// Если адрес уже есть в истории — обновляем 'after' последней записи; иначе добавляем запись в fresh
// (before — значение, которое было в игре перед первой записью удержания).
void RecordHoldWrite(const Target& t, int32_t original, int32_t held, std::vector<Edit>& fresh)
{
    for (auto batch = g_history.rbegin(); batch != g_history.rend(); ++batch)
        for (auto& e : *batch)
            if (e.address == t.address) { e.after = held; return; }
    fresh.push_back({t.address, t.allocationBase, original, held});
}

// --- Фоновые задачи -----------------------------------------------------------------------------

void JobFirst(int32_t value)
{
    mem::Exclusions ex = mem::CollectExclusions(g_module);
    scan::Result result;
    bool done = scan::First(value, ex, result, g_cancel, ProgressCallback);
    std::lock_guard<std::mutex> guard(g_lock);
    if (!done) { SetMessage("Поиск остановлен. Запись не выполнялась.", false); return; }
    g_scan = std::move(result);
    g_haveScan = true;
    ResetTargets("new-search");
    TargetsFromScan();
    char text[256];
    snprintf(text, sizeof(text), "Найдено совпадений: %" PRIu64 ". Измените число очков в игре, введите новое и нажмите «Отсеять».", g_scan.count);
    SetMessage(text, false);
}

void JobRefine(int32_t value)
{
    scan::Result prior;
    {
        std::lock_guard<std::mutex> guard(g_lock);
        prior = g_scan;
    }
    scan::Result result;
    bool done = scan::Refine(prior, value, result, g_cancel, ProgressCallback);
    std::lock_guard<std::mutex> guard(g_lock);
    if (!done) { SetMessage("Отсев остановлен. Прежний список сохранён.", false); return; }
    g_scan = std::move(result);
    g_history.clear();
    StopHold("refine");
    TargetsFromScan();
    char text[320];
    if (g_scan.count == 0)
        snprintf(text, sizeof(text), "Совпадений не осталось. Начните поиск заново с текущим числом очков.");
    else if (g_scan.count <= kMaxListed && g_scan.changes >= kMinChanges)
        snprintf(text, sizeof(text), "Осталось %" PRIu64 ". Выберите адреса и запишите новое значение.", g_scan.count);
    else
        snprintf(text, sizeof(text), "Осталось %" PRIu64 " (изменений числа: %d). Снова измените очки в игре и отсейте.", g_scan.count, g_scan.changes);
    SetMessage(text, false);
}


// automatic — автовключение из SkillPointsTick: пока карьера не загружена, полный поиск не запускается,
// а неудача не показывается как ошибка.
bool JobStartHold(int32_t value, bool fromAuto = false);

// automatic — автовключение из SkillPointsTick: пока карьера не загружена, полный поиск не запускается,
// неудача не показывается как ошибка, а история записей и бэкап этого сеанса сохраняются.
void JobAuto(bool automatic)
{
    if (automatic && ps::CreatedPlayerId() == 0) return;   // карьера не загружена: SkillPointsTick повторит через 10 с
    sp::AutoResult r = sp::AutoFind();
    int32_t holdValue = -1;
    {
        std::lock_guard<std::mutex> guard(g_lock);
        const ULONGLONG now = GetTickCount64();
        if (automatic && (!r.supported || r.locations.empty())) {
            g_retry.Failed(now);
            g_autoReason = (g_retry.GaveUp() ? "Автовключение остановлено до перезапуска: " : "Автовключение: ") + r.reason;
            return;
        }
        g_autoReason = r.reason;
        if (!r.supported || r.locations.empty()) {
            g_retry.Wait(now, kNoCareerWaitMs);   // сразу после ручной неудачи автопоиск не повторяется
            SetMessage(r.reason, !r.supported);
            return;
        }
        if (automatic) {
            StopHold("auto");
            g_targets.clear();
            // История записей относится к прежним данным (другая карьера могла занять тот же адрес): «Отменить» не должна
            // вписать в новые данные чужое исходное значение. Бэкап сохранений этого сеанса остаётся.
            g_history.clear();
        } else {
            ResetTargets("auto");
            g_retry.Reset();
        }
        g_haveScan = false;
        g_targetsFromAuto = true;
        g_archReadAt = 0;
        g_targetLevel = 0;
        for (const auto& loc : r.locations) {
            Target t;
            t.address = loc.address;
            t.allocationBase = loc.allocationBase;
            t.known = r.value;
            t.role = loc.role;
            t.selected = true;
            g_targets.push_back(t);
        }
        char text[200];
        snprintf(text, sizeof(text), "Очки найдены: %d. Введите новое значение и нажмите «Применить».", r.value);
        SetMessage(text, false);
        if (settings::GetBool(kHoldKey) && !g_shutdown) {
            int saved = settings::GetInt(kValueKey, -1);
            if (saved >= 0 && saved <= kMaxHeldValue) {
                // Игра начислила больше, чем держали (уровни после последнего сохранения): держим новое число, не меньшее.
                holdValue = std::max<int32_t>(saved, r.value);
                g_newValue = std::min<int32_t>(holdValue, kMaxValue);
            } else {
                settings::SetBool(kHoldKey, false);
                SetMessage("Сохранённое значение удержания не распознано — автовключение отключено. Включите удержание заново.", true);
            }
        }
    }
    if (holdValue < 0) return;
    Log("skillpoints: автовключение удержания %d", holdValue);
    bool ok = false;
    try {
        ok = JobStartHold(holdValue, true);    // сам берёт g_lock; бэкап перед первой записью
    } catch (const std::exception& e) {
        std::lock_guard<std::mutex> guard(g_lock);
        SetMessage(std::string("Удержание не включено: ") + e.what(), true);
    }
    if (!ok && automatic) {
        // Не удалось (бэкап занят, число изменилось): адреса сбрасываются, автовключение повторит позже.
        std::lock_guard<std::mutex> guard(g_lock);
        if (!g_hold && settings::GetBool(kHoldKey)) {
            g_targets.clear();
            g_targetsFromAuto = false;
            g_retry.Failed(GetTickCount64());
        }
    }
}

// Запись нового значения во все выбранные адреса. Каждая запись: ожидаемое значение -> новое -> перечитывание.
void JobApply(int32_t replacement)
{
    std::wstring folder = EnsureBackup("Перед изменением очков навыков (оверлей)");
    std::string backupName = Narrow(backup::FolderName(folder));

    std::lock_guard<std::mutex> guard(g_lock);
    if (g_shutdown) return;                // выгрузка началась, пока делался бэкап: ничего не пишем
    std::vector<Edit> batch;
    std::string errors;
    for (auto& t : g_targets) {
        if (!t.selected) continue;
        int32_t current = 0;
        if (!mem::ReadInt32Checked(t.address, t.allocationBase, current)) {
            errors += "адрес " + Hex(t.address) + " недоступен; ";
            continue;
        }
        char line[256];
        snprintf(line, sizeof(line), "PREPARE PID=%lu START=%lld ADDRESS=%llX KIND=Int32 BEFORE=%d AFTER=%d BACKUP=%s",
                 GetCurrentProcessId(), g_processStartTicks, static_cast<unsigned long long>(t.address), t.known, replacement, backupName.c_str());
        Audit(line);
        mem::WriteResult w = mem::GuardedWriteInt32(t.address, t.allocationBase, t.known, replacement);
        t.shownAt = 0;                     // таблица перечитает адрес на следующем кадре
        if (w == mem::WriteResult::Ok) {
            snprintf(line, sizeof(line), "VERIFIED_MEMORY ADDRESS=%llX", static_cast<unsigned long long>(t.address));
            Audit(line);
            batch.push_back({t.address, t.allocationBase, t.known, replacement});
            t.known = replacement;
        } else {
            snprintf(line, sizeof(line), "WRITE_REFUSED ADDRESS=%llX REASON=%s CURRENT=%d", static_cast<unsigned long long>(t.address), mem::ToString(w), current);
            Audit(line);
            errors += mem::Describe(w);
            errors += " ";
        }
    }
    if (!batch.empty()) g_history.push_back(batch);
    if (!batch.empty() && g_hold && g_holdValue != replacement) {
        // Удержание включено: дальше держим только что записанное значение, а не прежнее.
        Audit("SKILLPOINTS_HOLD_VALUE PID=" + std::to_string(GetCurrentProcessId()) + " " + std::to_string(g_holdValue) + ">" + std::to_string(replacement));
        g_holdValue = replacement;
        if (g_targetsFromAuto) settings::SetInt(kValueKey, replacement);
    }
    if (g_haveScan) g_scan.value = replacement;   // следующий отсев начинается с записанного числа
    char text[200];
    if (errors.empty()) {
        snprintf(text, sizeof(text), "Записано %zu адрес(а): %d. Переоткройте экран развития в игре и проверьте очки.", batch.size(), replacement);
        SetMessage(text, false);
    } else {
        snprintf(text, sizeof(text), "Записано: %zu. Ошибки: ", batch.size());
        SetMessage(std::string(text) + errors, true);
    }
}

void JobUndo()
{
    std::lock_guard<std::mutex> guard(g_lock);
    if (g_shutdown || g_history.empty()) return;
    // Пакет снимается с истории в любом случае: неудачные записи в неё не возвращаются (повтор отмены
    // упёрся бы в ту же ошибку), а их исходные значения показываются в сообщении для ручного возврата.
    std::vector<Edit> batch = g_history.back();
    g_history.pop_back();
    StopHold("undo");
    settings::SetBool(kHoldKey, false);    // отмена записи — тоже решение пользователя: само удержание не вернётся
    int restored = 0;
    std::string failed;
    for (const auto& e : batch) {
        int32_t current = 0;
        bool readable = mem::ReadInt32Checked(e.address, e.allocationBase, current);
        mem::WriteResult w = mem::WriteResult::Fault;
        if (readable) w = mem::GuardedWriteInt32(e.address, e.allocationBase, e.after, e.before);
        char line[200];
        snprintf(line, sizeof(line), "UNDO ADDRESS=%llX %d>%d RESULT=%s", static_cast<unsigned long long>(e.address), e.after, e.before,
                 readable ? mem::ToString(w) : "UNREADABLE");
        Audit(line);
        for (auto& t : g_targets) if (t.address == e.address) t.shownAt = 0;
        if (w == mem::WriteResult::Ok) {
            ++restored;
            for (auto& t : g_targets) if (t.address == e.address) t.known = e.before;
        } else {
            char item[320];
            if (readable)
                snprintf(item, sizeof(item), "адрес %llX: исходное значение %d, сейчас %d — %s ", static_cast<unsigned long long>(e.address),
                         e.before, current, mem::Describe(w));
            else
                snprintf(item, sizeof(item), "адрес %llX: исходное значение %d — адрес недоступен. ", static_cast<unsigned long long>(e.address),
                         e.before);
            failed += item;
        }
    }
    if (failed.empty()) SetMessage("Запись отменена: восстановлено " + std::to_string(restored) + ".", false);
    else
        SetMessage("Отмена выполнена частично (" + std::to_string(restored) + "). Не восстановлено: " + failed +
                       "Эти записи убраны из истории; при необходимости найдите очки заново и запишите исходное значение вручную.",
                   true);
}

// Удержание: раз в 2 с возвращает значение в выбранные адреса. Вызывается из Present под g_lock.
// Пишет только туда, где лежит удерживаемое значение, уменьшенное игрой (потрачены очки), или
// последнее подтверждённое значение (первая запись после включения). Иное число означает, что данные
// по адресу сменились (перезагрузка карьеры, память отдана другому объекту): удержание выключается.
void HoldTick()
{
    ULONGLONG now = GetTickCount64();
    if (now - g_lastHold < kHoldPeriodMs) return;
    g_lastHold = now;
    std::vector<Edit> fresh;
    for (auto& t : g_targets) {
        if (!t.selected) continue;
        // Адрес из автопоиска: владелец записи должен быть жив, даже если число совпадает (карьеру выгрузили,
        // а освобождённая память ещё хранит то же значение).
        if (g_targetsFromAuto && !sp::RecordAlive(t.address, t.allocationBase)) {
            StopHold("record-gone");
            SetMessage("Удержание остановлено: данные развития больше не на месте (карьера выгружена или загружена другая).", !settings::GetBool(kHoldKey));
            break;
        }
        int32_t current = 0;
        if (!mem::ReadInt32Checked(t.address, t.allocationBase, current)) {
            StopHold("unreadable");
            SetMessage("Удержание остановлено: адрес очков " + Hex(t.address) + " больше недоступен. Найдите очки заново.", true);
            break;
        }
        if (current == g_holdValue) { t.known = current; continue; }
        if (current > t.known && g_targetsFromAuto) {
            // Игра начислила очки (новый уровень): если запись архетипа на месте, держим новое, большее число.
            sp::Archetype a;
            if (sp::ReadArchetype(t.address, t.allocationBase, a).empty() && a.availableAPs == current) {
                Audit("SKILLPOINTS_HOLD_VALUE PID=" + std::to_string(GetCurrentProcessId()) + " " + std::to_string(g_holdValue) + ">" +
                      std::to_string(current) + " REASON=GAME_GRANT");
                g_holdValue = current;
                t.known = current;
                t.shownAt = 0;
                g_archReadAt = 0;
                settings::SetInt(kValueKey, current);
                continue;
            }
        }
        const int64_t low = static_cast<int64_t>(t.known) - kHoldMaxSpend;
        if (current < 0 || current < low || current > t.known) {
            StopHold("mismatch");
            char text[320];
            snprintf(text, sizeof(text), "Удержание остановлено: по адресу %llX теперь %d вместо %d — другие данные (возможно, карьера перезагружена). Найдите очки заново.",
                     static_cast<unsigned long long>(t.address), current, t.known);
            SetMessage(text, true);
            break;
        }
        mem::WriteResult w = mem::GuardedWriteInt32(t.address, t.allocationBase, current, g_holdValue);
        t.shownAt = 0;
        char line[200];
        snprintf(line, sizeof(line), "SKILLPOINTS_HOLD ADDRESS=%llX %d>%d RESULT=%s", static_cast<unsigned long long>(t.address), current, g_holdValue, mem::ToString(w));
        Audit(line);
        if (w == mem::WriteResult::Ok) {
            RecordHoldWrite(t, current, g_holdValue, fresh);
            t.known = g_holdValue;
        } else if (w != mem::WriteResult::ValueChanged && w != mem::WriteResult::ReadbackMismatch) {
            StopHold("write-failed");
            SetMessage(std::string("Удержание остановлено: ") + mem::Describe(w), true);
            break;
        }
    }
    if (!fresh.empty()) g_history.push_back(fresh);
    if (g_hold && g_holdSince != 0 && now - g_holdSince >= kHoldStableMs) {
        g_retry.Succeeded();                   // удержание проработало минуту: прошлые неудачи не в счёт
        g_holdSince = 0;
    }
    // Удержание из автопоиска запомнено, но данные по адресу сменились (другая карьера): адреса сбрасываются,
    // и автовключение найдёт очки заново — с растущей паузой, чтобы повторяющаяся потеря не крутилась без конца.
    if (!g_hold && g_targetsFromAuto && settings::GetBool(kHoldKey)) {
        g_targets.clear();
        g_targetsFromAuto = false;
        g_retry.Failed(now);
        g_autoReason = g_retry.GaveUp() ? "Автовключение остановлено до перезапуска: данные несколько раз подряд сменились."
                                        : "Автовключение: данные карьеры сменились, ищу очки заново.";
    }
}

bool JobStartHold(int32_t value, bool fromAuto)
{
    std::wstring folder = EnsureBackup("Перед удержанием очков навыков (оверлей)");
    std::string backupName = Narrow(backup::FolderName(folder));
    std::lock_guard<std::mutex> guard(g_lock);
    if (g_shutdown) return false;
    // Автовключение могли отменить («Не включать автоматически»), пока делался бэкап: не включаем и ключ не трогаем.
    if (fromAuto && !settings::GetBool(kHoldKey)) return true;
    // Каждый выбранный адрес должен сейчас содержать последнее подтверждённое значение.
    size_t selected = 0;
    for (auto& t : g_targets) {
        if (!t.selected) continue;
        ++selected;
        int32_t current = 0;
        t.shownAt = 0;
        if (!mem::ReadInt32Checked(t.address, t.allocationBase, current)) {
            SetMessage("Удержание не включено: адрес " + Hex(t.address) + " недоступен. Найдите очки заново.", true);
            return false;
        }
        if (current != t.known) {
            char text[320];
            snprintf(text, sizeof(text), "Удержание не включено: по адресу %llX сейчас %d, ожидалось %d. Введите актуальное число и выполните отсев или автопоиск заново.",
                     static_cast<unsigned long long>(t.address), current, t.known);
            SetMessage(text, true);
            return false;
        }
    }
    if (selected == 0) { SetMessage("Удержание не включено: не выбран ни один адрес.", true); return false; }
    for (const auto& t : g_targets) {
        if (!t.selected) continue;
        char line[256];
        snprintf(line, sizeof(line), "PREPARE PID=%lu START=%lld ADDRESS=%llX KIND=Int32 BEFORE=%d AFTER=%d BACKUP=%s",
                 GetCurrentProcessId(), g_processStartTicks, static_cast<unsigned long long>(t.address), t.known, value, backupName.c_str());
        Audit(line);
    }
    g_holdValue = value;
    g_lastHold = 0;
    g_hold = true;
    g_holdSince = GetTickCount64();
    // Запоминается только удержание из автопоиска: адреса ручного поиска после перезапуска не найти.
    if (g_targetsFromAuto) settings::SetMany({{kValueKey, std::to_string(value)}, {kHoldKey, "1"}});
    else settings::SetBool(kHoldKey, false);
    char line[120];
    snprintf(line, sizeof(line), "SKILLPOINTS_HOLD_ON PID=%lu VALUE=%d", GetCurrentProcessId(), value);
    Audit(line);
    SetMessage("Удержание включено: значение " + std::to_string(value) + " возвращается каждые 2 секунды.", false);
    return true;
}

// Подъём уровня архетипа. Бэкап — до замка; запись — под g_lock, чтобы удержание очков видело её сразу.
void JobRaiseLevel(int target, bool xpOnly)
{
    std::wstring folder = EnsureBackup("Перед изменением уровня архетипа (оверлей)");
    std::string backupName = Narrow(backup::FolderName(folder));
    std::lock_guard<std::mutex> guard(g_lock);
    if (g_shutdown || g_targets.empty() || !g_targetsFromAuto) return;
    Target& t = g_targets.front();
    sp::Archetype a;
    std::string error = sp::ReadArchetype(t.address, t.allocationBase, a);
    std::vector<std::string> changes;
    const int levelBefore = a.level, apsBefore = a.availableAPs;
    int gained = 0;
    if (error.empty()) error = sp::RaiseLevel(a, target, xpOnly, true, changes, gained);
    std::string line = "ARCHETYPE_LEVEL PID=" + std::to_string(GetCurrentProcessId()) + " ADDRESS=" + Hex(a.record ? a.record : t.address) +
                       " TARGET=" + std::to_string(target) + (xpOnly ? " XP_ONLY=1" : "");
    for (const auto& c : changes) line += " " + c;
    line += " BACKUP=" + backupName + (error.empty() ? " RESULT=OK" : " RESULT=ERROR");
    if (!changes.empty() || !error.empty()) Audit(line);
    g_archReadAt = 0;
    t.shownAt = 0;
    if (!error.empty()) { SetMessage("Уровень не изменён: " + error, true); return; }
    g_arch = a;
    // Начисленные очки: адрес и удержание должны ждать новое число, иначе удержание примет его за чужие данные.
    if (gained > 0) {
        if (t.known == apsBefore) t.known = apsBefore + gained;
        if (g_hold) {
            Audit("SKILLPOINTS_HOLD_VALUE PID=" + std::to_string(GetCurrentProcessId()) + " " + std::to_string(g_holdValue) + ">" +
                  std::to_string(g_holdValue + gained) + " REASON=LEVEL");
            g_holdValue += gained;
            settings::SetInt(kValueKey, g_holdValue);
        }
    }
    if (xpOnly)
        SetMessage("XP поднят до порога уровня " + std::to_string(target) + ". Уровень и очки игра начислит сама после следующего матча.", false);
    else
        SetMessage("Уровень " + std::to_string(levelBefore) + " → " + std::to_string(target) + ", начислено очков: " + std::to_string(gained) +
                       ". Переоткройте экран развития.", false);
}

// --- Отрисовка -----------------------------------------------------------------------------------

void HelpText(const char* text)
{
    ImGui::PushStyleColor(ImGuiCol_Text, ImGui::GetStyleColorVec4(ImGuiCol_TextDisabled));
    ImGui::TextWrapped("%s", text);
    ImGui::PopStyleColor();
}

void DrawTargets(bool busy)
{
    if (g_targets.empty()) return;
    const ULONGLONG now = GetTickCount64();
    for (auto& t : g_targets) {
        if (t.shownAt != 0 && now - t.shownAt < kDisplayRefreshMs) continue;
        t.shownOk = mem::ReadInt32Checked(t.address, t.allocationBase, t.shown);
        t.shownAt = now;
    }
    if (ImGui::BeginTable("targets", 4, ImGuiTableFlags_Borders | ImGuiTableFlags_RowBg | ImGuiTableFlags_SizingFixedFit)) {
        ImGui::TableSetupColumn("");
        ImGui::TableSetupColumn("Адрес");
        ImGui::TableSetupColumn("Сейчас");
        ImGui::TableSetupColumn("Роль", ImGuiTableColumnFlags_WidthStretch);
        ImGui::TableHeadersRow();
        for (size_t i = 0; i < g_targets.size(); ++i) {
            Target& t = g_targets[i];
            ImGui::TableNextRow();
            ImGui::TableNextColumn();
            ImGui::PushID(static_cast<int>(i));
            ImGui::BeginDisabled(busy || g_hold);   // во время удержания набор адресов не меняется
            ImGui::Checkbox("##sel", &t.selected);
            ImGui::EndDisabled();
            ImGui::PopID();
            ImGui::TableNextColumn();
            ImGui::Text("%llX", static_cast<unsigned long long>(t.address));
            ImGui::TableNextColumn();
            if (t.shownOk) {
                if (t.shown == t.known) ImGui::Text("%d", t.shown);
                else ImGui::TextColored(ImVec4(1.0f, 0.75f, 0.3f, 1.0f), "%d (было %d)", t.shown, t.known);
            } else {
                ImGui::TextDisabled("недоступен");
            }
            ImGui::TableNextColumn();
            ImGui::TextUnformatted(t.role.c_str());
        }
        ImGui::EndTable();
    }
}

// Блок «Уровень архетипа»: текущий уровень и XP по кривой из памяти игры, подъём до выбранного уровня.
void DrawLevel(bool busy)
{
    ImGui::SeparatorText("Уровень архетипа");
    const ULONGLONG now = GetTickCount64();
    if (g_archReadAt == 0 || now - g_archReadAt >= kDisplayRefreshMs) {
        g_archReadAt = now;
        const Target& t = g_targets.front();
        sp::Archetype a;
        g_archError = sp::ReadArchetype(t.address, t.allocationBase, a);
        if (g_archError.empty()) g_arch = std::move(a);
    }
    if (!g_archError.empty()) { HelpText(g_archError.c_str()); return; }
    const sp::Archetype& a = g_arch;
    const int maxLevel = a.MaxLevel();
    const sp::LevelEntry* next = a.Entry(a.level + 1);
    if (next)
        ImGui::Text("Уровень %d из %d · XP %d · до уровня %d: %d XP", a.level, maxLevel, a.xp, next->level, std::max(0, next->xpRequired - a.xp));
    else
        ImGui::TextColored(ImVec4(0.4f, 0.9f, 0.5f, 1.0f), "Уровень %d — максимальный · XP %d", a.level, a.xp);
    if (a.level >= maxLevel) return;
    if (g_targetLevel <= a.level || g_targetLevel > maxLevel) g_targetLevel = std::min(a.level + 1, maxLevel);
    ImGui::SetNextItemWidth(ImGui::GetFontSize() * 7.5f);
    ImGui::InputInt("Новый уровень", &g_targetLevel);
    if (g_targetLevel <= a.level) g_targetLevel = a.level + 1;
    if (g_targetLevel > maxLevel) g_targetLevel = maxLevel;
    ImGui::SameLine();
    if (ImGui::SmallButton("Макс.")) g_targetLevel = maxLevel;
    const int gain = a.APsTo(g_targetLevel);
    ImGui::BeginDisabled(busy);
    if (ImGui::Button("Поднять уровень")) {
        const int target = g_targetLevel;
        const bool xpOnly = g_xpOnly;
        RunInBackground([target, xpOnly] { JobRaiseLevel(target, xpOnly); });
    }
    ImGui::EndDisabled();
    ImGui::SameLine();
    ImGui::Checkbox("Только XP", &g_xpOnly);
    if (g_xpOnly)
        HelpText("Пишется только XP до порога уровня. После следующего матча игра сама поднимет уровень, начислит очки за "
                 "уровни и обновит атрибуты (матч может добавить ещё XP сверху).");
    else
        HelpText(("Сразу: XP до порога, +" + std::to_string(gain) + " очков навыков за пройденные уровни (столько же, сколько дала бы игра), "
                  "затем уровень. Пересчёт атрибутов, который игра делает при обычном повышении, при этом не запускается; "
                  "если важна полная точность, выберите «Только XP».").c_str());
}

bool CanWrite()
{
    if (g_targets.empty()) return false;
    bool any = false;
    for (const auto& t : g_targets) any = any || t.selected;
    if (!any) return false;
    if (g_targetsFromAuto) return true;
    return g_haveScan && g_scan.count <= kMaxListed && g_scan.changes >= kMinChanges;
}

} // namespace

void SkillPointsPage()
{
    if (g_unloading) return;
    if (g_version.empty()) {
        g_version = sp::GameVersion();
        g_processStartTicks = ProcessStartTicks();
    }
    bool busy = g_busy.load();
    std::lock_guard<std::mutex> guard(g_lock);
    if (g_shutdown) return;

    ImGui::TextWrapped("Загрузите карьеру игрока и откройте экран развития, где видно число свободных очков.");
    ImGui::Spacing();

    // Автопоиск
    ImGui::SeparatorText("Автопоиск");
    ImGui::BeginDisabled(busy);
    if (ImGui::Button("Найти очки")) RunInBackground([] { JobAuto(false); });
    ImGui::EndDisabled();
    if (!g_autoReason.empty()) { ImGui::SameLine(); HelpText(g_autoReason.c_str()); }
    if (settings::GetBool(kHoldKey)) {
        char text[240];
        if (g_hold)
            snprintf(text, sizeof(text), "Запомнено: удержание %d включится само при следующем запуске после загрузки карьеры.", g_holdValue);
        else if (g_retry.GaveUp())
            snprintf(text, sizeof(text), "Автовключение удержания %d остановлено до перезапуска игры (см. причину выше). «Найти очки» включит его снова.",
                     settings::GetInt(kValueKey, 0));
        else if (g_targets.empty() && !g_haveScan)
            snprintf(text, sizeof(text), "Автовключение: жду загрузки карьеры игрока, затем очки найдутся и удержание %d включится само.",
                     settings::GetInt(kValueKey, 0));
        else
            snprintf(text, sizeof(text), "Запомнено удержание %d: включится само при следующем запуске после загрузки карьеры.", settings::GetInt(kValueKey, 0));
        HelpText(text);
        if (!g_hold) {
            ImGui::SameLine();
            if (ImGui::SmallButton("Не включать автоматически")) {
                settings::SetBool(kHoldKey, false);
                g_autoReason.clear();
                SetMessage("Автовключение удержания очков отменено.", false);
            }
        }
    }

    // Ручной поиск
    ImGui::SeparatorText("Ручной поиск");
    ImGui::SetNextItemWidth(ImGui::GetFontSize() * 7.5f);
    ImGui::InputInt("Текущее число очков", &g_searchValue);
    if (g_searchValue < 0) g_searchValue = 0;
    if (g_searchValue > 1000000) g_searchValue = 1000000;
    ImGui::BeginDisabled(busy);
    if (ImGui::Button("Начать поиск")) {
        int32_t v = g_searchValue;
        RunInBackground([v] { JobFirst(v); });
    }
    ImGui::SameLine();
    ImGui::BeginDisabled(!g_haveScan);
    if (ImGui::Button("Отсеять")) {
        int32_t v = g_searchValue;
        RunInBackground([v] { JobRefine(v); });
    }
    ImGui::SameLine();
    if (ImGui::Button("Сбросить поиск")) {
        g_scan = scan::Result{};
        g_haveScan = false;
        ResetTargets("reset");
        SetMessage("Поиск сброшен.", false);
    }
    ImGui::EndDisabled();
    ImGui::EndDisabled();
    if (busy) {
        ImGui::SameLine();
        if (ImGui::Button("Остановить")) g_cancel = true;
    }
    if (g_haveScan)
        ImGui::Text("Совпадений: %" PRIu64 " · изменений числа: %d · последнее число: %d", g_scan.count, g_scan.changes, g_scan.value);
    else
        HelpText("Введите число очков и начните поиск. Потом потратьте или верните очки в игре, введите новое число и отсейте. Повторите ещё раз.");

    // Адреса и запись
    if (!g_targets.empty()) {
        ImGui::SeparatorText(g_targetsFromAuto ? "Найденные очки" : "Кандидаты");
        DrawTargets(busy);
        if (!g_targetsFromAuto && g_scan.changes < kMinChanges)
            HelpText("Запись откроется после двух изменений числа в игре и отсева до 16 совпадений.");
        ImGui::SetNextItemWidth(ImGui::GetFontSize() * 7.5f);
        ImGui::InputInt("Новое значение", &g_newValue);
        if (g_newValue < 0) g_newValue = 0;
        if (g_newValue > kMaxValue) g_newValue = kMaxValue;
        bool writable = CanWrite();
        ImGui::BeginDisabled(busy || !writable);
        if (ImGui::Button("Применить")) {
            int32_t v = g_newValue;
            RunInBackground([v] { JobApply(v); });
        }
        ImGui::SameLine();
        ImGui::BeginDisabled(g_history.empty());
        if (ImGui::Button("Отменить запись")) RunInBackground([] { JobUndo(); });
        ImGui::EndDisabled();
        ImGui::SameLine();
        bool hold = g_hold;
        if (ImGui::Checkbox("Держать значение", &hold)) {
            if (hold) {
                int32_t v = g_newValue;
                RunInBackground([v] { JobStartHold(v); });
            } else {
                StopHold("user");
                SetMessage("Удержание выключено.", false);
            }
        }
        ImGui::EndDisabled();
        if (g_hold) { ImGui::SameLine(); ImGui::TextColored(ImVec4(0.4f, 0.9f, 0.5f, 1.0f), "держится %d", g_holdValue); }
        if (g_targetsFromAuto) DrawLevel(busy);
    }

    // Состояние
    ImGui::Spacing();
    ImGui::Separator();
    if (busy) ImGui::TextUnformatted(g_progress.empty() ? "Выполняется..." : g_progress.c_str());
    if (!g_message.empty()) {
        if (g_messageError) ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(1.0f, 0.45f, 0.4f, 1.0f));
        ImGui::TextWrapped("%s", g_message.c_str());
        if (g_messageError) ImGui::PopStyleColor();
    }
    if (!g_backupNote.empty()) HelpText(g_backupNote.c_str());
    HelpText("Перед первой записью копируются сохранения карьеры. Изменения пишутся в changes.log. "
             "После проверки в игре сохраните карьеру в отдельный слот.");
}

void SkillPointsTick()
{
    if (g_unloading) return;
    if (g_busy.load()) return;              // фоновая задача держит g_lock недолго, но не ждём её в Present
    std::thread finished;
    {
        std::unique_lock<std::mutex> guard(g_lock, std::try_to_lock);
        if (!guard.owns_lock() || g_shutdown) return;
        // Завершившийся поток забираем под замком (RunInBackground и Shutdown трогают g_worker тоже под ним),
        // а ждём его выхода уже без замка: так std::thread почти всегда не joinable.
        if (g_worker.joinable() && !g_busy.load()) finished = std::move(g_worker);
        if (g_hold) HoldTick();
        // Автовключение: адресов нет (новый запуск, другая карьера), а удержание запомнено.
        // Пауза ставится заранее: если задача упадёт с исключением, повтор будет не раньше чем через 10 с.
        const ULONGLONG now = GetTickCount64();
        if (!g_hold && g_targets.empty() && !g_haveScan && g_retry.Due(now) && settings::GetBool(kHoldKey)) {
            g_retry.Wait(now, kNoCareerWaitMs);
            RunInBackground([] { JobAuto(true); });
        }
    }
    if (finished.joinable()) finished.join();
}

void SkillPointsShutdown()
{
    std::thread worker;
    {
        std::lock_guard<std::mutex> guard(g_lock);
        g_shutdown = true;                  // RunInBackground больше не запустит задачу и не сбросит g_cancel
        g_cancel = true;
        worker = std::move(g_worker);
    }
    if (worker.joinable()) worker.join();   // поток сам берёт g_lock, поэтому ждём без него
    std::lock_guard<std::mutex> guard(g_lock);
    StopHold("unload");
    // После повторного включения (End, затем лаунчер) запомненное удержание должно найтись и включиться само.
    if (g_targetsFromAuto && settings::GetBool(kHoldKey)) {
        g_targets.clear();
        g_targetsFromAuto = false;
    }
    g_retry.Reset();
}

void SkillPointsResume()
{
    // Повторное включение после End: прежний поток уже присоединён в SkillPointsShutdown.
    std::lock_guard<std::mutex> guard(g_lock);
    g_shutdown = false;
    g_cancel = false;
}

void SkillPointsProcessExit()
{
    // DLL_PROCESS_DETACH при выходе процесса: loader lock, остальные потоки уже убиты. Без замков и join:
    // только отпустить std::thread, чтобы его деструктор не вызвал std::terminate.
    if (g_worker.joinable()) g_worker.detach();
}

} // namespace fc::overlay
