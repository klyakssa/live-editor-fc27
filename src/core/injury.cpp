#include "injury.h"
#include "log.h"
#include "memory.h"
#include "skillpoints.h"

#include <algorithm>
#include <cstdio>
#include <cstring>

namespace fc::inj {
namespace {

constexpr const char* kSupportedVersion = "27.0.9318658.0";
constexpr uintptr_t kFitnessVtableRva = 0xB086D08, kUserVtableRva = 0xB060038;
constexpr uintptr_t kFmHub = 0x08, kFmMaxEnergy = 0x10, kFmBegin = 0x6C30, kFmEnd = 0x6C38, kFmCapacity = 0x6C40;
constexpr uintptr_t kHubManagerCount = 0x5B0, kHubManagers = 0x5B8, kHubUser = 0x1038, kUserPlayer = 0x34;
constexpr size_t kRecordSize = 0x14, kMaxRecords = 0x1130;
constexpr int32_t kNoDate = 20080101;   // 0x013265E5

struct CodeGuard { uintptr_t rva; const char* hex; };

const CodeGuard kGuards[] = {
    {0x7CE4D2E, "48 8D 05 D3 1F 3A 03"},       // конструктор FitnessManager: vtable image+0xB086D08
    {0x7CE4D78, "C7 43 10 64 00 00 00"},       // FM+0x10 максимум энергии = 100
    {0x7F59967, "BA F0 6C 00 00"},             // размер FitnessManager 0x6CF0
    {0x7F599AB, "48 8B 83 B8 05 00 00"},       // FM в массиве хаба +0x5B8
    {0x7E939B1, "49 8B 88 B8 05 00 00"},       // [[хаб+0x5B8]]
    {0x7E939BC, "41 8B 52 34"},                // игрок пользователя = UserManager+0x34
    {0x7B04301, "48 8D 05 30 BD 55 03"},       // vtable UserManager image+0xB060038
    {0x7CEBC5E, "48 8B 97 30 6C 00 00"},       // begin вектора +0x6C30
    {0x7CEBC6B, "48 3B 97 38 6C 00 00"},       // end вектора +0x6C38
    {0x7CEBC83, "48 83 C2 14"},                // шаг записи 0x14
    {0x7CF92D4, "81 FA 30 11 00 00"},          // не больше 0x1130 записей
    {0x7CF8C1F, "C7 43 0F 00 00 00 00"},       // выздоровление в игре: +0x0F..+0x12 = 0
    {0x7CF8C26, "C7 43 08 E5 65 32 01"},       // дата = 20080101
    {0x7CF8C2D, "40 88 6B 0C"},                // смещение +0x0C = 0
};

size_t ParseHex(const char* hex, uint8_t* out, size_t cap)
{
    size_t n = 0;
    while (*hex && n < cap) {
        while (*hex == ' ') ++hex;
        if (!hex[0] || !hex[1]) break;
        unsigned v = 0;
        if (sscanf_s(hex, "%2x", &v) != 1) break;
        out[n++] = static_cast<uint8_t>(v);
        hex += 2;
    }
    return n;
}

std::string CheckBuildNow()
{
    const std::string version = sp::GameVersion();
    if (version != kSupportedVersion) return "Защита от травм рассчитана на FC27.exe " + std::string(kSupportedVersion) + ", запущена " + version + ".";
    const uintptr_t image = reinterpret_cast<uintptr_t>(GetModuleHandleW(nullptr));
    for (const auto& g : kGuards) {
        uint8_t want[32], got[32];
        size_t n = ParseHex(g.hex, want, sizeof(want));
        if (n == 0 || mem::SafeRead(image + g.rva, got, n) != n || std::memcmp(want, got, n) != 0) {
            char text[96];
            snprintf(text, sizeof(text), "код игры не совпал с профилем (RVA %llX)", static_cast<unsigned long long>(g.rva));
            Log("injury: %s", text);
            return std::string("Защита от травм отключена: ") + text + ".";
        }
    }
    return {};
}

bool Q(uintptr_t at, uint64_t& v) { return at >= 0x10000 && mem::SafeRead(at, &v, 8) == 8; }
bool D(uintptr_t at, int32_t& v) { return at >= 0x10000 && mem::SafeRead(at, &v, 4) == 4; }
bool UserPtr(uint64_t p) { return p >= 0x10000 && p < 0x00007FFFFFFF0000ULL && (p & 7) == 0; }

bool PlausibleDate(int32_t d) { return d == kNoDate || (d >= 19000101 && d <= 21991231); }

// Три поля begin/end/capacity читаются не атомарно: пока игра перестраивает вектор, снимок может быть
// несогласованным. Это не потеря менеджера — проверка повторяется на следующем тике.
const char* const kVectorChanging = "Список формы игроков меняется, повтор.";

// Цепочка FM -> хаб -> пользователь. Пустая строка — FM живой и принадлежит карьере игрока playerId.
std::string CheckChain(uintptr_t image, uintptr_t fm, int playerId, uint64_t& begin, uint64_t& end)
{
    uint64_t vt = 0, hub = 0, managers = 0, first = 0, user = 0, userVt = 0, capacity = 0;
    int32_t count = 0, maxEnergy = 0, player = 0;
    if (!Q(fm, vt) || vt != image + kFitnessVtableRva) return "Менеджер формы больше не на месте.";
    if (!Q(fm + kFmHub, hub) || !UserPtr(hub)) return "Менеджер формы больше не на месте.";
    if (!D(hub + kHubManagerCount, count) || count < 1 || count > 64 || !Q(hub + kHubManagers, managers) || !UserPtr(managers) ||
        !Q(managers, first) || first != fm)
        return "Хаб карьеры не распознан.";
    if (!D(fm + kFmMaxEnergy, maxEnergy) || maxEnergy < 1 || maxEnergy > 127) return "Менеджер формы не распознан.";
    if (!Q(hub + kHubUser, user) || !UserPtr(user) || !Q(user, user) || !UserPtr(user) || !Q(user, userVt) || userVt != image + kUserVtableRva)
        return "Пользователь карьеры не распознан.";
    if (!D(user + kUserPlayer, player)) return "Пользователь карьеры не распознан.";
    if (player != playerId) {
        char text[160];
        snprintf(text, sizeof(text), "Игрок пользователя в карьере (%d) не совпадает с созданным игроком (%d).", player, playerId);
        return text;
    }
    if (!Q(fm + kFmBegin, begin) || !Q(fm + kFmEnd, end) || !Q(fm + kFmCapacity, capacity) || end < begin || capacity < end ||
        (begin & 3) != 0 || (end - begin) % kRecordSize != 0 || (end - begin) / kRecordSize > kMaxRecords ||
        (begin != 0 && !UserPtr(begin & ~uint64_t(7))))
        return kVectorChanging;
    return {};
}

} // namespace

const std::string& CheckBuild()
{
    static const std::string result = CheckBuildNow();
    return result;
}

std::string FindManager(int playerId, uintptr_t& fm)
{
    const std::string& build = CheckBuild();
    if (!build.empty()) return build;
    if (playerId <= 0) return "Созданный игрок не найден. Загрузите карьеру игрока.";
    const uintptr_t image = reinterpret_cast<uintptr_t>(GetModuleHandleW(nullptr));
    const uint64_t vtable = image + kFitnessVtableRva;
    std::vector<uintptr_t> hits;
    std::string lastWhy;
    std::vector<uint8_t> buffer(1 << 20);
    const mem::Exclusions exclusions = mem::WithCurrentThreadStack(mem::CollectExclusions(nullptr));
    MEMORY_BASIC_INFORMATION info;
    for (uintptr_t address = 0; VirtualQuery(reinterpret_cast<void*>(address), &info, sizeof(info)) == sizeof(info);) {
        uintptr_t base = reinterpret_cast<uintptr_t>(info.BaseAddress), endRegion = base + info.RegionSize;
        if (endRegion <= address) break;
        if (mem::IsScannable(info)) {
            for (uintptr_t at = base; at < endRegion;) {
                size_t want = static_cast<size_t>(std::min<uintptr_t>(buffer.size(), endRegion - at));
                size_t got = mem::SafeRead(at, buffer.data(), want) & ~size_t(7);
                for (size_t i = 0; i + 8 <= got; i += 8) {
                    uint64_t q;
                    std::memcpy(&q, buffer.data() + i, 8);
                    if (q != vtable) continue;
                    const uintptr_t candidate = at + i;
                    if (exclusions.Overlaps(candidate, candidate + 0x6CF0)) continue;
                    uint64_t b = 0, e = 0;
                    std::string why = CheckChain(image, candidate, playerId, b, e);
                    if (why.empty()) hits.push_back(candidate);
                    else lastWhy = why;
                }
                at += got == want ? want : std::max<size_t>(4096, (got + 4095) & ~size_t(4095));
            }
        }
        address = endRegion;
    }
    Log("injury: менеджеров формы %zu%s%s", hits.size(), lastWhy.empty() ? "" : ", последний отказ: ", lastWhy.c_str());
    if (hits.empty()) return lastWhy.empty() ? "Менеджер формы не найден. Загрузите карьеру игрока." : lastWhy;
    if (hits.size() > 1) return "Найдено несколько менеджеров формы (" + std::to_string(hits.size()) + "). Запись отменена.";
    fm = hits.front();
    return {};
}

HealResult Heal(uintptr_t fm, int playerId)
{
    HealResult r;
    r.error = CheckBuild();
    if (!r.error.empty()) return r;
    const uintptr_t image = reinterpret_cast<uintptr_t>(GetModuleHandleW(nullptr));
    uint64_t begin = 0, end = 0;
    r.error = CheckChain(image, fm, playerId, begin, end);
    if (r.error == kVectorChanging) { r.alive = r.transient = true; return r; }
    if (!r.error.empty()) return r;
    r.alive = true;
    const size_t count = static_cast<size_t>((end - begin) / kRecordSize);
    if (count == 0) return r;
    std::vector<uint8_t> records(count * kRecordSize);
    if (mem::SafeRead(static_cast<uintptr_t>(begin), records.data(), records.size()) != records.size()) {
        r.error = "Список формы игроков недоступен.";
        return r;
    }
    for (size_t i = 0; i < count; ++i) {
        const uint8_t* rec = records.data() + i * kRecordSize;
        int32_t id, date, w0C, w10;
        std::memcpy(&id, rec, 4);
        if (id != playerId) continue;
        const int8_t type = static_cast<int8_t>(rec[0x0F]);
        std::memcpy(&date, rec + 0x08, 4);
        std::memcpy(&w0C, rec + 0x0C, 4);
        std::memcpy(&w10, rec + 0x10, 4);
        // Запись здорового игрока: тип 0, часть/вид/стадия 0, даты нет. Иначе — травма или недолеченная запись
        // (прошлый тик снял тип, но следующая запись не прошла): дописываем оставшиеся поля.
        const bool leftovers = (static_cast<uint32_t>(w10) & 0x00FFFFFFu) != 0 || date != kNoDate;
        if (type == 0 && !leftovers) continue;
        if (type < 0) continue;
        // Только правдоподобная запись травмы: тип 1..3, вид 0..82, стадия 0..6, дата YYYYMMDD.
        if (type > 3 || rec[0x11] > 82 || rec[0x12] > 6 || !PlausibleDate(date)) {
            r.error = "Запись травмы не распознана — не трогаю.";
            continue;
        }
        r.injured = type > 0;
        r.type = type;
        r.returnDate = date;
        const uintptr_t at = static_cast<uintptr_t>(begin + i * kRecordSize);
        MEMORY_BASIC_INFORMATION info;
        if (VirtualQuery(reinterpret_cast<void*>(at), &info, sizeof(info)) != sizeof(info) || !mem::IsScannable(info)) {
            r.error = "Память записи формы недоступна.";
            continue;
        }
        const uintptr_t alloc = reinterpret_cast<uintptr_t>(info.AllocationBase);
        // Порядок как в выздоровлении игры, но тип — первым: это главный признак травмы для всех проверок.
        //  +0x0C: тип (+0x0F) и смещение частичного восстановления (+0x0C) = 0, дни без игры и энергия остаются.
        //  +0x10: часть, вид, стадия = 0 (байт +0x13 — выравнивание, не трогается).
        //  +0x08: дата возвращения = 20080101 («нет даты»).
        const int32_t n0C = w0C & 0x00FFFF00, n10 = static_cast<int32_t>(static_cast<uint32_t>(w10) & 0xFF000000u);
        auto cas = [&](uintptr_t a, int32_t before, int32_t after) {
            return before == after ? mem::WriteResult::Ok : mem::GuardedWriteInt32(a, alloc, before, after);
        };
        mem::WriteResult w1 = cas(at + 0x0C, w0C, n0C);
        if (w1 != mem::WriteResult::Ok) { r.error = std::string("Запись травмы не прошла (") + mem::ToString(w1) + "), повтор."; continue; }
        mem::WriteResult w2 = cas(at + 0x10, w10, n10);
        mem::WriteResult w3 = cas(at + 0x08, date, kNoDate);
        // Перечитать номер игрока: если игра в этот момент удалила или переставила запись, это видно в журнале,
        // а недописанные поля доделает следующий тик (адрес не кэшируется).
        int32_t idAfter = 0;
        const bool moved = !D(at, idAfter) || idAfter != playerId;
        char line[220];
        snprintf(line, sizeof(line), "RECORD=%llX TYPE=%d PART=%u NAME=%u STAGE=%u RETURN=%d RESULT=%s/%s/%s%s", static_cast<unsigned long long>(at), type,
                 rec[0x10], rec[0x11], rec[0x12], date, mem::ToString(w1), mem::ToString(w2), mem::ToString(w3), moved ? " RECORD_MOVED" : "");
        r.changes.push_back(line);
        if (w2 != mem::WriteResult::Ok || w3 != mem::WriteResult::Ok) r.error = "Травма снята не полностью, дописываю на следующем тике.";
    }
    // Вектор мог переехать или сдвинуться во время записи: в следующий раз всё читается заново (адреса не кэшируются).
    return r;
}

} // namespace fc::inj
