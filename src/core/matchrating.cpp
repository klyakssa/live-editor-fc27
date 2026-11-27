#include "matchrating.h"
#include "log.h"
#include "memory.h"
#include "skillpoints.h"

#include <cctype>
#include <cmath>
#include <cstdio>
#include <cstring>

namespace fc::mr {
namespace {

constexpr const char* kSupportedVersion = "27.0.9318658.0";

constexpr uintptr_t kHostRva = 0xD7A90F0, kSnapRva = 0xC30BD68, kEngineRva = 0xC30BD20;
constexpr uintptr_t kStatsVtableRva = 0xAF07448, kWorldARva = 0xAEFA348, kWorldBRva = 0xAEFA1E8;

constexpr uintptr_t kHostWorld = 0x30, kHostLock = 0x38;
constexpr uintptr_t kWorldEngine = 0x10;
constexpr uintptr_t kEngineOwner = 0xAF0, kEngineOwnerBack = 0xF68, kEngineRoster = 0xA10;
constexpr uintptr_t kOwnerEngine = 0x08, kOwnerRoster = 0x50, kOwnerContainer = 0xB0, kOwnerRosterCopy = 0xB8, kOwnerReady = 0xC0;
constexpr uintptr_t kOwnerRows = 0xE0, kRowStride = 0x1238, kRowCount = 50;
constexpr uintptr_t kRowStamp = 0x08, kRowSlot = 0x120C, kRowLive = 0x5C4, kRowExport = 0x5B4;
constexpr uintptr_t kCalcBase = 0x824, kCalcStride = 0x2FC;
constexpr uintptr_t kOwnerTeams = 0x38FE0, kTeamStride = 0x238F8;
constexpr uintptr_t kPsRating = 0x5D4;
constexpr uintptr_t kSnapCounter = 0x2C2540, kSlotStride = 0x46A20, kSlotLock = 0x469D8, kSlotValid = 0x46A10;
constexpr uintptr_t kSlotRowsBegin = 0x15E70, kSlotRowsEnd = 0x15E78, kSlotInline = 0x15E90, kSnapRowStride = 0xB10;
constexpr uint32_t kTen = 0x41200000;   // 10.0f

struct CodeGuard { uintptr_t rva; const char* hex; };

// Фрагменты кода, на которых держится раскладка (байты из файла текущей сборки). Любое несовпадение — функция выключена.
const CodeGuard kGuards[] = {
    {0x138B8B5, "48 8d 91 1c 06 00 00 48 8b f1 48 63 82 f0 0b 00 00 4c 69 d0 fc 02 00 00"},   // calc = row+0x61C+slot*0x2FC
    {0x138B8DC, "49 8d 9a 08 02 00 00"},                                                     // исходная оценка calc+0x208
    {0x138B8FA, "4c 8d 99 c4 05 00 00"},                                                     // живая оценка row+0x5C4
    {0x138B97A, "c4 c1 7a 10 82 08 02 00 00 c5 a2 5f c0 c5 fa 5d 0d 95 13 32 08 c4 c1 7a 11 0b"}, // обрезка до 10.0
    {0x138B994, "c4 41 7a 10 82 08 02 00 00 8b 86 c4 05 00 00 89 86 b4 05 00 00"},          // копия в row+0x5B4
    {0x21F1498, "83 fa 31 77 12 48 63 c2 48 69 c0 38 12 00 00 48 83 c0 30 48 03 c1 c3"},    // строка = O+0xE0+i*0x1238
    {0x138A0AC, "4c 69 ca 38 12 00 00 49 81 c1 e0 00 00 00 4c 03 cb"},
    {0x138A0BF, "41 8b 42 0c 4c 8b 93 e0 8f 03 00 45 8a 99 b8 05 00 00 48 69 c0 f8 38 02 00 42 2b 54 10 34"}, // команды
    {0x138A112, "42 3b 54 10 30 7d c6 4a 8b 44 10 10 c4 c1 7c 10 81 c4 05 00 00 48 8b 14 d0 c5 fc 11 82 d4 05 00 00"}, // PS+0x5D4
    {0xBA0030, "4c 8b 15 31 bd 76 0b"},                                                      // корень снимков
    {0xBA0048, "45 8b 8a 40 25 2c 00"},                                                      // счётчик +0x2C2540
    {0xBA006F, "48 69 f8 20 6a 04 00"},                                                      // шаг слота 0x46A20
    {0xBA0079, "4c 8d 8f d8 69 04 00"},                                                      // замок слота
    {0xBA00B4, "80 bf 10 6a 04 00 00"},                                                      // признак готовности слота
    {0xBA012F, "48 8b 97 70 5e 01 00 48 8b 8f 78 5e 01 00"},                                // строки снимка
    {0xBA0145, "39 68 08 75 06 44 39 70 04 74 08 48 05 10 0b 00 00"},                       // +8 номер, +4 сторона
    {0xFEC188, "48 8d 83 90 5e 01 00 48 89 83 78 5e 01 00 48 89 83 70 5e 01 00 48 05 20 29 02 00 48 89 83 80 5e 01 00"},
    {0xB006EC, "49 8b 83 40 ff ff ff 8b 08 41 89 0a 49 8b 83 40 ff ff ff 8b 48 04 41 89 4a 08 49 8b 83 40 ff ff ff 8b 48 0c 41 89 4a 04"},
    {0xC4D29C, "83 fa 38 73 09 48 63 c2 48 8b 44 c1 58 c3"},                                // состав [R+0x58+i*8]
    {0x6C316A5, "48 8b 82 10 0a 00 00 48 89 41 50"},
    {0x6C31641, "48 89 51 08 48 8d 05 fc 5d 2d 04 48 89 01"},                               // vtable StatsEngine
    {0x6C33EC6, "48 8d 05 7b 3e 2d 04 48 89 06"},
    {0x6C4B430, "8b 44 24 28 89 11 8a 54 24 38 44 89 41 04 45 33 c0 c7 41 08 ff ff ff ff"}, // строка: +0 сторона, +4 индекс, +8 = -1
    {0x6C4B4D0, "48 8b 09 48 8b 81 10 0a 00 00 49 89 46 08 48 8b 81 68 0f 00 00 49 89 46 10"}, // признак [O+0xC0]
    {0x6A63C7D, "48 89 b7 68 0f 00 00 49 8b 47 10 48 89 b0 f0 0a 00 00"},                   // [E+0xF68]/[E+0xAF0] = O
    {0x6A56906, "48 89 5e 10 48 8d 0d 2f 1f 34 05 48 89 1d 08 54 8b 05"},                   // [W+0x10] = E
    {0x6A54B77, "48 8d 05 ca 57 4a 04"},                                                     // vtable мира A
    {0x6A5B649, "48 8d 05 98 eb 49 04"},                                                     // vtable мира B
    {0xB9E1B0, "48 8b 05 39 af c0 0c 48 8b 48 30 48 85 c9"},                                // H, [H+0x30]
    {0x42ED903, "48 8d 4f 38 ff 15 63 58 e1 0a 48 8b 55 67 48 8d 4f 30 48 c7 45 67 00 00 00 00 e8 7a 0d 00 00 48 8d 4f 38 ff 15 34 58 e1 0a"},
    {0x42EDAC5, "48 8b 47 30 48 8d 4f 38 48 89 44 24 30 48 c7 47 30 00 00 00 00 ff 15 80 56 e1 0a"},
};

// Фрагменты кода защиты от травм в матче. Отдельный список: если не совпали, отключается только защита.
const CodeGuard kInjuryGuards[] = {
    {0x100E5CC, "48 81 C1 B0 FE 00 00"},       // копия настроек матча GDB+0xFEB0
    {0x100EE5E, "41 8A 84 24 6B 01 00 00"},    // настройка +0x16B: травмы зафиксированного игрока
    {0x100E8DC, "48 8B 71 18"},                // запись игрока у броска травмы
    {0x100EA98, "8B 86 68 04 00 00"},          // предел тяжести травмы rec+0x468
    {0x42E7898, "4C 8D AB 88 0D 00 00"},       // блок команды GDB+0xD88
    {0x42E78B5, "49 63 85 48 71 00 00"},       // число записей +0x7148
    {0x42E78BC, "48 69 F8 88 04 00 00"},       // шаг записи 0x488
    {0x6A61F88, "49 89 47 18"},                // мир+0x18 = GDB
};
// Фрагменты кода усиления (байты из файла текущей сборки). Если не совпали, отключается только усиление.
const CodeGuard kBoostGuards[] = {
    {0x1543536, "83 fd 32 0f 8d d2 00 00 00 4d 8b 85 d0 07 00 00 49 8d 0c 6e 48 69 c1 9c 00 00 00 41 f7 de c4 a1 7a 10 bc 00 78 1a 00 00"},
    {0x1543564, "48 05 42 16 00 00 80 bc 24 88 00 00 00 00 74 09 48 03 c5 c4 c1 7a 10 3c 80"},   // «уставший» множитель
    {0x15435BB, "c5 ca 59 c7"},                                                               // скорость * множитель
    {0x19705C4, "41 83 f9 32 7c 09"},
    {0x19705D3, "48 8b 91 d0 07 00 00 48 8b 89 c8 07 00 00"},
    {0x6A7CA9B, "48 89 9f c0 07 00 00"},                                                      // P+0x7C0 = E
    {0x6A7CAA9, "48 8b 83 10 0a 00 00 48 89 87 c8 07 00 00 48 8b 83 c8 0f 00 00 48 89 87 d0 07 00 00"}, // P+0x7C8 = K, P+0x7D0 = GC
    {0x6A7CBC5, "c6 87 b0 0c 00 00 01"},
    {0x38A3BAE, "4c 8b 90 60 0a 00 00"},                                                      // MS = [E+0xA60]
    {0x38A3BC0, "4c 69 c0 f8 7e 00 00 41 8b c1 4d 03 c2 4d 63 90 d0 7e 00 00 49 8d 90 8c 0d 00 00"}, // блок команды, число, +4
    {0x38A3BEA, "48 81 c2 88 04 00 00"},                                                      // шаг записи 0x488
};
const CodeGuard kShotGuards[] = {
    {0x109D640, "48 8b 0d d1 a6 25 0b"},                    // корень настроек [image+0xC2F7D18]
    {0x1A8F998, "4c 8b 88 a0 00 00 00 49 83 e1 fb"},        // группа gp_kickshot = [root+0xA0] & ~4
    {0x1F83DEA, "4c 8b 87 58 01 00 00"},                    // SHOT_SpeedTraitScalar по +0x158
    {0x1F83E02, "48 81 c2 c4 01 00 00 41 8b 40 fc 0f ba f0 1f 83 f8 03"},   // уровни стилей записи+0x1C4, 3 элемента
    {0x9284B44, "48 8d 05 25 8f 79 01 48 89 01"},           // vtable настроек удара image+0xAA1DA70
};
constexpr uintptr_t kEngineMs = 0xA60, kEngineK = 0xA10, kEngineGc = 0xFC8;
constexpr uintptr_t kMsCount = 0x7ED0, kMsRecords = 0xD88, kMsTeamStride = 0x7EF8, kMsRecStride = 0x488;
constexpr uintptr_t kGcSpeed = 0x1A78, kGcRecStride = 0x9C, kGcFatigued0 = 0x5908, kGcFatigued1 = 0x59D0;
constexpr uintptr_t kPlayerTopSpeed = 0xCB4, kPlayerBaseSpeed = 0xCB8;
constexpr uintptr_t kAttribRootRva = 0xC2F7D18, kKickVtableRva = 0xAA1DA70, kRecLevels = 0x1C4;
constexpr int kPowerShotStyle = 2;

constexpr uintptr_t kWorldGdb = 0x18, kGdbFixedInjuries = 0x1001B, kGdbTeams = 0xD88, kGdbTeamStride = 0x7EF8;
constexpr uintptr_t kTeamCount = 0x7148, kGdbRecStride = 0x488, kRecMaxInjury = 0x468, kGdbInjurySanity = 0x114E0;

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
    if (version != kSupportedVersion) return "Оценка за матч рассчитана на FC27.exe " + std::string(kSupportedVersion) + ", запущена " + version + ".";
    const uintptr_t image = reinterpret_cast<uintptr_t>(GetModuleHandleW(nullptr));
    for (const auto& g : kGuards) {
        uint8_t want[64], got[64];
        size_t n = ParseHex(g.hex, want, sizeof(want));
        if (n == 0 || mem::SafeRead(image + g.rva, got, n) != n || std::memcmp(want, got, n) != 0) {
            char text[96];
            snprintf(text, sizeof(text), "код игры не совпал с профилем (RVA %llX)", static_cast<unsigned long long>(g.rva));
            Log("matchrating: %s", text);
            return std::string("Оценка за матч отключена: ") + text + ".";
        }
    }
    return {};
}

bool Q(uintptr_t at, uint64_t& v) { return at >= 0x10000 && mem::SafeRead(at, &v, 8) == 8; }
bool D(uintptr_t at, int32_t& v) { return at >= 0x10000 && mem::SafeRead(at, &v, 4) == 4; }
bool F(uintptr_t at, float& v) { return at >= 0x10000 && mem::SafeRead(at, &v, 4) == 4; }
bool UserPtr(uint64_t p) { return p >= 0x10000 && p < 0x00007FFFFFFF0000ULL && (p & 7) == 0; }

// TryEnterCriticalSection на секции игры. SEH на случай, если память секции недоступна (не должно случаться
// после проверки сборки, но вызов идёт в чужую структуру).
bool TryLock(CRITICAL_SECTION* cs)
{
    __try {
        return TryEnterCriticalSection(cs) != FALSE;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

void Unlock(CRITICAL_SECTION* cs)
{
    __try {
        LeaveCriticalSection(cs);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
    }
}

// Текущее число по адресу конечное и в [0, 10] (или уже 10.0). raw — прочитанные 4 байта (ожидаемое значение).
bool RatingSane(uintptr_t at, int32_t& raw)
{
    if (!D(at, raw)) return false;
    if (static_cast<uint32_t>(raw) == kTen) return true;
    float value;
    std::memcpy(&value, &raw, 4);
    return std::isfinite(value) && value >= 0.0f && value <= 10.0f;
}

// Записать 10.0 вместо raw с проверкой ожидаемого значения. true — записано, уже 10.0 или игра успела
// пересчитать значение (следующий кадр запишет снова); false — запись не прошла.
bool HoldTen(uintptr_t at, int32_t raw, bool& wrote)
{
    wrote = false;
    if (static_cast<uint32_t>(raw) == kTen) return true;
    MEMORY_BASIC_INFORMATION info;
    if (VirtualQuery(reinterpret_cast<void*>(at), &info, sizeof(info)) != sizeof(info)) return false;
    mem::WriteResult w = mem::GuardedWriteInt32(at, reinterpret_cast<uintptr_t>(info.AllocationBase), raw, static_cast<int32_t>(kTen));
    wrote = w == mem::WriteResult::Ok;
    // Игра могла пересчитать значение между чтением и записью — это не ошибка, следующий кадр запишет снова.
    return wrote || w == mem::WriteResult::ValueChanged || w == mem::WriteResult::ReadbackMismatch;
}

std::string CheckList(const CodeGuard* list, size_t count, const char* what)
{
    const uintptr_t image = reinterpret_cast<uintptr_t>(GetModuleHandleW(nullptr));
    for (size_t i = 0; i < count; ++i) {
        uint8_t want[64], got[64];
        size_t n = ParseHex(list[i].hex, want, sizeof(want));
        if (n == 0 || mem::SafeRead(image + list[i].rva, got, n) != n || std::memcmp(want, got, n) != 0) {
            char text[128];
            snprintf(text, sizeof(text), "%s отключено: код игры не совпал с профилем (RVA %llX).", what, static_cast<unsigned long long>(list[i].rva));
            Log("matchrating: %s", text);
            return text;
        }
    }
    return {};
}

const std::string& CheckBoostGuards()
{
    static const std::string result = CheckList(kBoostGuards, sizeof(kBoostGuards) / sizeof(kBoostGuards[0]), "Ускорение");
    return result;
}

const std::string& CheckShotGuards()
{
    static const std::string result = CheckList(kShotGuards, sizeof(kShotGuards) / sizeof(kShotGuards[0]), "Усиление удара");
    return result;
}

bool FloatSane(uint32_t bits, float lo, float hi)
{
    float v;
    std::memcpy(&v, &bits, 4);
    return std::isfinite(v) && v >= lo && v <= hi;
}

uint32_t Bits(float v)
{
    uint32_t b;
    std::memcpy(&b, &v, 4);
    return b;
}

float FromBits(uint32_t b)
{
    float v;
    std::memcpy(&v, &b, 4);
    return v;
}

// Запись игрока по номеру в данных матча MS. 0 — нет или несколько.
uintptr_t FindRecord(uintptr_t ms, int dbid, int& idx, int& side)
{
    uintptr_t found = 0;
    int hits = 0;
    for (int t = 0; t < 2; ++t) {
        const uintptr_t blk = ms + static_cast<uintptr_t>(t) * kMsTeamStride;
        int32_t n = 0;
        if (!D(blk + kMsCount, n) || n < 1 || n > 25) return 0;
        for (int i = 0; i < n; ++i) {
            const uintptr_t rec = blk + kMsRecords + static_cast<uintptr_t>(i) * kMsRecStride;
            int32_t id = 0, key = 0, recSide = 0;
            if (!D(rec + 4, id) || !D(rec, key) || !D(rec + 0xC, recSide)) return 0;
            if (static_cast<uint32_t>(id) != static_cast<uint32_t>(dbid)) continue;
            if (key < 0 || key >= 50 || key / 25 != t || recSide != t) return 0;
            ++hits;
            found = rec;
            idx = key;
            side = t;
        }
    }
    return hits == 1 ? found : 0;
}

std::string CheckInjuryGuardsNow()
{
    const uintptr_t image = reinterpret_cast<uintptr_t>(GetModuleHandleW(nullptr));
    for (const auto& g : kInjuryGuards) {
        uint8_t want[32], got[32];
        size_t n = ParseHex(g.hex, want, sizeof(want));
        if (n == 0 || mem::SafeRead(image + g.rva, got, n) != n || std::memcmp(want, got, n) != 0) {
            char text[96];
            snprintf(text, sizeof(text), "код игры не совпал с профилем (RVA %llX)", static_cast<unsigned long long>(g.rva));
            Log("matchrating: защита от травм: %s", text);
            return std::string("Защита от травм в матче отключена: ") + text + ".";
        }
    }
    return {};
}

const std::string& CheckInjuryGuards()
{
    static const std::string result = CheckInjuryGuardsNow();
    return result;
}

// 4-байтовая запись с проверкой ожидаемого значения (адрес выровнен).
bool Cas(uintptr_t at, int32_t before, int32_t after)
{
    MEMORY_BASIC_INFORMATION info;
    if (VirtualQuery(reinterpret_cast<void*>(at), &info, sizeof(info)) != sizeof(info)) return false;
    return mem::GuardedWriteInt32(at, reinterpret_cast<uintptr_t>(info.AllocationBase), before, after) == mem::WriteResult::Ok;
}

// Под секцией игры, мир проверен. Держит 0 в настройке травм зафиксированного игрока и в пределе тяжести
// травмы записи игрока. Пустая строка — держится; changes — что записано в этот раз.
std::string HoldNoInjury(uintptr_t world, int dbid, std::string& changes)
{
    if (const std::string& g = CheckInjuryGuards(); !g.empty()) return g;
    uint64_t gdb = 0;
    if (!Q(world + kWorldGdb, gdb) || !UserPtr(gdb)) return "Данные матча не найдены.";
    int32_t sanity = 0;
    if (!D(static_cast<uintptr_t>(gdb + kGdbInjurySanity), sanity) || sanity < 0 || sanity > 3) return "Данные матча не распознаны.";
    uintptr_t rec = 0;
    int found = 0;
    for (int side = 0; side < 2; ++side) {
        const uintptr_t team = static_cast<uintptr_t>(gdb + kGdbTeams + side * kGdbTeamStride);
        int32_t count = 0;
        if (!D(team + kTeamCount, count) || count < 1 || count > 25) return "Составы в данных матча не распознаны.";
        for (int i = 0; i < count; ++i) {
            const uintptr_t r = team + static_cast<uintptr_t>(i) * kGdbRecStride;
            int32_t id = 0, recSide = 0, pos = 0;
            if (!D(r + 4, id) || !D(r + 0xC, recSide) || !D(r + 0x10, pos)) return "Составы в данных матча недоступны.";
            if (static_cast<uint32_t>(id) == static_cast<uint32_t>(dbid) && recSide == side && pos >= 0 && pos <= 0x1D) {
                ++found;
                rec = r;
            }
        }
    }
    if (found != 1) return found == 0 ? "Вашего игрока нет в составах этого матча." : "Игрок найден в данных матча несколько раз — не трогаю.";

    // Байт настройки: выровненное слово GDB+0x10018, байт 3.
    const uintptr_t flagWord = static_cast<uintptr_t>(gdb + (kGdbFixedInjuries & ~uintptr_t(3)));
    const int flagShift = static_cast<int>((kGdbFixedInjuries & 3) * 8);
    int32_t word = 0, maxType = 0;
    if (!D(flagWord, word) || !D(rec + kRecMaxInjury, maxType)) return "Данные матча недоступны.";
    const uint32_t flag = (static_cast<uint32_t>(word) >> flagShift) & 0xFF;
    if (flag > 1 || maxType < 0 || maxType > 3) return "Значения травм в данных матча вне ожидаемых пределов — не трогаю.";
    bool failed = false;
    if (flag != 0) {
        const int32_t cleared = static_cast<int32_t>(static_cast<uint32_t>(word) & ~(0xFFu << flagShift));
        if (Cas(flagWord, word, cleared)) changes += " FIXED_INJURIES=1>0";
        else failed = true;
    }
    if (maxType != 0) {
        if (Cas(rec + kRecMaxInjury, maxType, 0)) changes += " MAX_INJURY=" + std::to_string(maxType) + ">0";
        else failed = true;
    }
    if (failed) return "Значения травм в данных матча не записались, повтор.";
    return {};
}

} // namespace

const std::string& CheckBuild()
{
    static const std::string result = CheckBuildNow();
    return result;
}

Status Holder::Tick(int dbid, const Options& options, std::vector<std::string>& events)
{
    const bool hold = options.holdRating, preventInjury = options.preventInjury;
    Status st;
    st.reason = CheckBuild();
    if (!st.reason.empty()) return st;
    st.supported = true;
    if (dbid <= 0) {
        RestoreShared(events);   // без номера игрока проверка «плюс только у вас» невозможна
        st.reason = "Созданный игрок не найден. Загрузите карьеру игрока.";
        return st;
    }
    const uintptr_t image = reinterpret_cast<uintptr_t>(GetModuleHandleW(nullptr));

    uint64_t host = 0, worldPeek = 0;
    if (!Q(image + kHostRva, host) || !UserPtr(host) || !Q(host + kHostWorld, worldPeek) || worldPeek == 0) {
        Reset();
        injuryWorld_ = 0;
        speed_ = Speed();                // данные матча пересоздаются: возвращать множители скорости некуда
        RestoreShared(events);           // общий множитель удара — вернуть после матча
        st.supported = true;
        st.reason = "Матч не идёт.";
        return st;
    }
    if (preventInjury) CheckInjuryGuards();   // первые проверки (с записью в журнал) — до секции игры
    if (options.speedFactor > 0 || speed_.captured) CheckBoostGuards();
    if (options.shotFactor > 0 || shot_.active) CheckShotGuards();
    auto* cs = reinterpret_cast<CRITICAL_SECTION*>(host + kHostLock);
    if (!TryLock(cs)) { last_.supported = true; return last_; }   // игра сейчас создаёт или удаляет мир: пропуск кадра
    // Секция освобождается на любом выходе, в том числе при исключении (нехватка памяти при работе со строками).
    struct Release {
        CRITICAL_SECTION* cs;
        ~Release() { Unlock(cs); }
    } release{cs};
    // Если секцией уже владеет этот же поток (повторный вход), она ничего не защищает: кадр пропускается.
    if (cs->RecursionCount != 1) { last_.supported = true; return last_; }

    auto done = [&](Status s) {
        last_ = s;
        last_.diag.clear();   // кэш для пропущенных кадров не повторяет диагностику
        return s;
    };
    uint64_t world = 0, worldVt = 0, engine = 0, owner = 0, v = 0, roster = 0;
    if (!Q(host + kHostWorld, world) || !UserPtr(world) || !Q(world, worldVt) ||
        (worldVt != image + kWorldARva && worldVt != image + kWorldBRva)) {
        Reset();
        RestoreShared(events);
        st.reason = "Матч не идёт.";
        return done(st);
    }
    if (preventInjury) {
        // Защита от травм не зависит от StatsEngine: достаточно проверенного мира под секцией игры.
        std::string changes;
        st.injuryReason = HoldNoInjury(static_cast<uintptr_t>(world), dbid, changes);
        st.injuryGuard = st.injuryReason.empty();
        if (!changes.empty() || (st.injuryGuard && injuryWorld_ != world)) {
            if (st.injuryGuard) injuryWorld_ = static_cast<uintptr_t>(world);
            char head[96];
            snprintf(head, sizeof(head), "MATCH_INJURY_GUARD PID=%lu ID=%d WORLD=%llX", GetCurrentProcessId(), dbid, static_cast<unsigned long long>(world));
            events.push_back(head + (changes.empty() ? std::string(" ALREADY=0") : changes));
        }
    }
    if (!Q(world + kWorldEngine, engine) || !UserPtr(engine) || !Q(engine + kEngineOwner, owner) || !UserPtr(owner)) {
        Reset();
        RestoreShared(events);
        st.reason = "Матч не идёт.";
        return done(st);
    }
    uint64_t global = 0;
    if (Q(image + kEngineRva, global) && global != 0 && global != engine) {
        Reset();
        st.reason = "Матч меняется, жду.";
        return done(st);
    }
    TickBoost(static_cast<uintptr_t>(engine), dbid, options, st, events);
    bool ok = Q(owner, v) && v == image + kStatsVtableRva && Q(owner + kOwnerEngine, v) && v == engine &&
              Q(engine + kEngineOwnerBack, v) && v == owner && Q(owner + kOwnerContainer, v) && v == engine;
    if (!ok) { Reset(); st.reason = "Матч не идёт."; return done(st); }
    if (!Q(owner + kOwnerReady, v) || v != owner) { Reset(); st.reason = "Матч загружается."; return done(st); }
    uint64_t rosterE = 0, rosterCopy = 0;
    if (!Q(owner + kOwnerRoster, roster) || !UserPtr(roster) || !Q(engine + kEngineRoster, rosterE) || rosterE != roster ||
        !Q(owner + kOwnerRosterCopy, rosterCopy) || rosterCopy != roster) {
        Reset();
        st.reason = "Состав матча не распознан.";
        return done(st);
    }
    st.match = true;

    // Новый матч или другой игрок — привязка заново через кольцо снимков.
    if (world != world_ || engine != engine_ || owner != owner_ || dbid != dbid_ || index_ < 0) {
        const int keepDbid = dbid;
        Reset();
        uint64_t snap = 0;
        int32_t counter = 0;
        if (!Q(image + kSnapRva, snap) || !UserPtr(snap) || !D(snap + kSnapCounter, counter) || counter == 0) {
            st.reason = "Состав матча ещё не готов.";
            return done(st);
        }
        const uintptr_t slot = snap + (static_cast<uint32_t>(counter) % 10) * kSlotStride;
        int32_t lock = 0;
        uint8_t valid = 0;
        uint64_t begin = 0, end = 0;
        if (!D(slot + kSlotLock, lock) || static_cast<int32_t>((static_cast<uint32_t>(lock) & 0xFFF00000u) << 2) > 0 ||
            mem::SafeRead(slot + kSlotValid, &valid, 1) != 1 || valid == 0 || !Q(slot + kSlotRowsBegin, begin) ||
            !Q(slot + kSlotRowsEnd, end) || begin != slot + kSlotInline || end < begin || (end - begin) % kSnapRowStride != 0 ||
            (end - begin) / kSnapRowStride == 0 || (end - begin) / kSnapRowStride > kRowCount) {
            st.reason = "Состав матча ещё не готов.";
            return done(st);
        }
        int found = 0, idx = -1, side = -1;
        for (uint64_t r = begin; r < end; r += kSnapRowStride) {
            int32_t head[3];
            if (mem::SafeRead(static_cast<uintptr_t>(r), head, sizeof(head)) != sizeof(head)) { found = -1; break; }
            if (head[0] == -1 || static_cast<uint32_t>(head[2]) != static_cast<uint32_t>(dbid)) continue;
            ++found;
            idx = head[0];
            side = head[1];
        }
        int32_t counter2 = 0;
        if (found != 1 || !D(snap + kSnapCounter, counter2) || counter2 != counter || idx < 0 || idx >= static_cast<int>(kRowCount) ||
            (side != 0 && side != 1)) {
            st.reason = found == 0 ? "Вашего игрока нет на поле в этом матче (или он ещё не вышел)." : "Состав матча меняется, повтор...";
            return done(st);
        }
        world_ = world;
        engine_ = engine;
        owner_ = owner;
        dbid_ = keepDbid;
        index_ = idx;
        side_ = side;
    }

    // Сверка с составом и строкой расчёта — каждый кадр.
    uint64_t p = 0, info = 0;
    int32_t infoIdx = 0, infoId = 0, infoSide = 0;
    if (!Q(roster + 0x58 + 8 * static_cast<uint64_t>(index_), p) || !UserPtr(p) || !Q(p + 0x20, info) || !UserPtr(info) ||
        !D(info, infoIdx) || !D(info + 4, infoId) || !D(info + 0xC, infoSide) || infoIdx != index_ ||
        static_cast<uint32_t>(infoId) != static_cast<uint32_t>(dbid_) || infoSide != side_) {
        Reset();
        st.reason = "Состав матча изменился, ищу игрока заново.";
        return done(st);
    }
    if (name_.empty()) {
        char name[0x80] = {};
        mem::SafeRead(static_cast<uintptr_t>(info + 0x48), name, sizeof(name) - 1);
        name_ = name;
    }
    const uintptr_t row = static_cast<uintptr_t>(owner + kOwnerRows + static_cast<uint64_t>(index_) * kRowStride);
    int32_t rowSide = 0, rowIdx = 0, stamp = 0, slot = 0;
    if (!D(row, rowSide) || !D(row + 4, rowIdx) || !D(row + kRowStamp, stamp) || !D(row + kRowSlot, slot) || rowSide != side_ ||
        rowIdx != index_ || slot < 0 || slot > 3 || (stamp_ != -1 && (stamp == -1 || stamp < stamp_))) {
        Reset();
        st.reason = "Строка игрока изменилась, ищу заново.";
        return done(st);
    }
    stamp_ = stamp;
    st.found = true;
    st.index = index_;
    st.side = side_;
    st.name = name_;
    F(row + kRowLive, st.rating);

    if (hold) {
        // Сначала все адреса и значения проверяются, потом пишутся по порядку: исходная оценка расчёта, живая,
        // копия для экспорта, источник табло. Если хоть одно значение вне [0, 10], в этом кадре ничего не пишется.
        const uintptr_t calc = row + kCalcBase + static_cast<uintptr_t>(slot) * kCalcStride;
        uintptr_t targets[4] = {calc, row + kRowLive, row + kRowExport, 0};
        uint64_t teams = 0, list = 0, ps = 0;
        int32_t first = 0, count = 0, psIdx = 0;
        if (Q(owner + kOwnerTeams, teams) && UserPtr(teams)) {
            const uintptr_t t = static_cast<uintptr_t>(teams + static_cast<uint64_t>(side_) * kTeamStride);
            if (D(t + 0x34, first) && D(t + 0x30, count) && count > 0 && count <= 64) {
                const int64_t k = static_cast<int64_t>(index_) - first;
                if (k >= 0 && k < count && Q(t + 0x10, list) && UserPtr(list) && Q(static_cast<uintptr_t>(list + 8 * static_cast<uint64_t>(k)), ps) &&
                    UserPtr(ps) && D(static_cast<uintptr_t>(ps), psIdx) && psIdx == index_)
                    targets[3] = static_cast<uintptr_t>(ps + kPsRating);
            }
        }
        int32_t raw[4] = {};
        bool sane = true;
        for (int i = 0; i < 4 && sane; ++i)
            if (targets[i] && !RatingSane(targets[i], raw[i])) sane = false;
        if (!sane) {
            st.reason = "Значения оценки вне ожидаемых пределов — в этом кадре не пишу.";
        } else {
            const float before = st.rating;
            bool any = false, failed = false;
            for (int i = 0; i < 4; ++i) {
                if (!targets[i]) continue;
                bool wrote = false;
                if (!HoldTen(targets[i], raw[i], wrote)) failed = true;
                any |= wrote;
            }
            if (any && !wroteThisMatch_) {
                wroteThisMatch_ = true;
                char line[200];
                snprintf(line, sizeof(line), "MATCH_RATING_HOLD PID=%lu ID=%d INDEX=%d SIDE=%d ROW=%llX SLOT=%d BEFORE=%.3f AFTER=10.0",
                         GetCurrentProcessId(), dbid_, index_, side_, static_cast<unsigned long long>(row), slot, before);
                events.push_back(line);
            }
            if (failed) st.reason = "Часть полей оценки не записана (память недоступна).";
        }
        F(row + kRowLive, st.rating);
    }
    return done(st);
}

// Вернуть общий множитель мощного удара (только если там всё ещё наше значение и массив тот же).
void Holder::RestoreShared(std::vector<std::string>& events)
{
    if (!shot_.active) return;
    for (int i = 0; i < 2; ++i) {
        if (!shot_.arr[i]) continue;
        int32_t cur = 0;
        const uintptr_t at = shot_.arr[i] + 8;
        if (D(at, cur) && static_cast<uint32_t>(cur) == shot_.wrote[i] && Cas(at, cur, static_cast<int32_t>(shot_.orig[i]))) {
            char line[160];
            snprintf(line, sizeof(line), "SHOT_POWER_RESTORE PID=%lu ARRAY=%llX %.3f>%.3f", GetCurrentProcessId(),
                     static_cast<unsigned long long>(shot_.arr[i]), FromBits(shot_.wrote[i]), FromBits(shot_.orig[i]));
            events.push_back(line);
        }
    }
    shot_ = Shot();
}

// Под секцией игры, мир и движок проверены.
void Holder::TickBoost(uintptr_t engine, int dbid, const Options& o, Status& st, std::vector<std::string>& events)
{
    const bool wantSpeed = o.speedFactor > 0, wantShot = o.shotFactor > 0;
    if (!wantSpeed && !speed_.captured && !wantShot && !shot_.active) return;
    const uintptr_t image = reinterpret_cast<uintptr_t>(GetModuleHandleW(nullptr));
    if (speed_.captured && speed_.engine != engine) speed_ = Speed();   // новый матч: значения пересозданы игрой

    uint64_t ms = 0, k = 0, gc = 0;
    int idx = -1, side = -1;
    uintptr_t rec = 0, player = 0;
    std::string where;
    if (!Q(engine + kEngineMs, ms) || !UserPtr(ms) || !Q(engine + kEngineK, k) || !UserPtr(k) || !Q(engine + kEngineGc, gc) || !UserPtr(gc)) {
        where = "Данные матча не готовы.";
    } else if (!(rec = FindRecord(static_cast<uintptr_t>(ms), dbid, idx, side))) {
        where = "Вашего игрока нет в составах этого матча.";
    } else {
        uint64_t v = 0, pi = 0, p = 0, x = 0;
        uint8_t ready = 0;
        if (!Q(static_cast<uintptr_t>(k + 0x58 + 8 * static_cast<uint64_t>(idx)), v) || !UserPtr(v) || !Q(v + 0x20, pi) || pi != rec ||
            !Q(v + 0x28, p) || !UserPtr(p) || !Q(p, x) || x != engine || !Q(p + 0x18, x) || x != rec || !Q(p + 0x7C0, x) || x != engine ||
            !Q(p + 0x7C8, x) || x != k || !Q(p + 0x7D0, x) || x != gc || mem::SafeRead(static_cast<uintptr_t>(p + 0xCB0), &ready, 1) != 1 || ready != 1)
            where = "Объект игрока в матче не распознан.";
        else
            player = static_cast<uintptr_t>(p);
    }

    // --- Скорость ---
    if (wantSpeed || speed_.captured) {
        if (const std::string& g = CheckBoostGuards(); !g.empty()) {
            st.speedReason = g;
        } else if (!player) {
            st.speedReason = where;
        } else {
            uintptr_t at[4] = {static_cast<uintptr_t>(gc + kGcSpeed + (idx * 2 + 0) * kGcRecStride), static_cast<uintptr_t>(gc + kGcSpeed + (idx * 2 + 1) * kGcRecStride),
                               static_cast<uintptr_t>(gc + kGcFatigued0 + idx * 4), static_cast<uintptr_t>(gc + kGcFatigued1 + idx * 4)};
            if (speed_.captured && (speed_.gc != gc || speed_.idx != idx)) {
                // Другой ключ игрока в том же матче: вернуть множители по старым адресам (если там всё ещё наши).
                for (int i = 0; i < 4; ++i) {
                    int32_t old = 0;
                    if (speed_.gc == gc && D(speed_.at[i], old) && static_cast<uint32_t>(old) == speed_.wrote[i])
                        Cas(speed_.at[i], old, static_cast<int32_t>(speed_.orig[i]));
                }
                speed_ = Speed();
            }
            int32_t cur[4];
            bool readable = true;
            for (int i = 0; i < 4; ++i) readable = readable && D(at[i], cur[i]);
            if (!readable) {
                st.speedReason = "Множители скорости недоступны.";
            } else if (!wantSpeed) {
                // Выключено: вернуть исходные значения, если там всё ещё наши.
                for (int i = 0; i < 4; ++i)
                    if (static_cast<uint32_t>(cur[i]) == speed_.wrote[i]) Cas(at[i], cur[i], static_cast<int32_t>(speed_.orig[i]));
                char line[160];
                snprintf(line, sizeof(line), "SPEED_BOOST_OFF PID=%lu ID=%d KEY=%d BACK=%.3f", GetCurrentProcessId(), dbid, idx, FromBits(speed_.orig[0]));
                events.push_back(line);
                speed_ = Speed();
            } else {
                bool sane = true, any = false;
                for (int i = 0; i < 4; ++i) {
                    const uint32_t c = static_cast<uint32_t>(cur[i]);
                    if (speed_.captured && c == speed_.wrote[i]) continue;   // держится
                    // Первое включение или игра заново применила настройки: текущее значение — новое исходное.
                    if (!FloatSane(c, 0.5f, 1.5f)) { sane = false; break; }
                    speed_.orig[i] = c;
                }
                if (!sane) {
                    st.speedReason = "Множитель скорости вне ожидаемых пределов — не трогаю.";
                } else {
                    // Выбранный множитель (до 1.6 — чтобы перекрыть понижающий ползунок скорости), но итоговое значение
                    // не выше 1.35: дальше анимация бега может не успевать (оценка исследования).
                    const float f = o.speedFactor < 1.0f ? 1.0f : (o.speedFactor > 1.6f ? 1.6f : o.speedFactor);
                    constexpr float kMaxSpeedMod = 1.35f;
                    bool allHeld = true;
                    for (int i = 0; i < 4; ++i) {
                        const float origF = FromBits(speed_.orig[i]);
                        const float want = origF * f;
                        const uint32_t target = Bits(want > kMaxSpeedMod ? (origF > kMaxSpeedMod ? origF : kMaxSpeedMod) : want);
                        speed_.wrote[i] = target;
                        if (static_cast<uint32_t>(cur[i]) == target) continue;
                        if (Cas(at[i], cur[i], static_cast<int32_t>(target))) any = true;
                        else allHeld = false;
                    }
                    st.speedMod = FromBits(speed_.wrote[0]);
                    st.speedOrig = FromBits(speed_.orig[0]);
                    if (!allHeld) st.speedReason = "Часть множителей скорости не записалась, повтор.";
                    if (any) {
                        char line[200];
                        snprintf(line, sizeof(line), "SPEED_BOOST PID=%lu ID=%d KEY=%d GC=%llX MOD=%.3f>%.3f FATIGUED=%.3f>%.3f", GetCurrentProcessId(), dbid, idx,
                                 static_cast<unsigned long long>(gc), FromBits(speed_.orig[0]), FromBits(speed_.orig[0]) * f, FromBits(speed_.orig[2]),
                                 FromBits(speed_.orig[2]) * f);
                        events.push_back(line);
                    }
                    speed_.engine = engine;
                    speed_.gc = static_cast<uintptr_t>(gc);
                    speed_.idx = idx;
                    for (int i = 0; i < 4; ++i) speed_.at[i] = at[i];
                    speed_.captured = true;
                    st.speedHeld = allHeld;
                }
            }
            F(player + kPlayerBaseSpeed, st.speedBase);
            F(player + kPlayerTopSpeed, st.speedNow);
            {
                float m[4] = {}, fatigue = 0, base678 = 0, cur120 = 0, accel = 0;
                for (int i = 0; i < 4; ++i) {
                    const uintptr_t a = i < 2 ? static_cast<uintptr_t>(gc + kGcSpeed + (idx * 2 + i) * kGcRecStride)
                                              : static_cast<uintptr_t>(gc + (i == 2 ? kGcFatigued0 : kGcFatigued1) + idx * 4);
                    F(a, m[i]);
                }
                uint8_t flag = 0xFF;
                mem::SafeRead(static_cast<uintptr_t>(k + side + 0x35A1), &flag, 1);
                F(player + 0x68, fatigue);
                F(player + 0x678 + 1 * 4, base678);
                F(player + 0x120 + 1 * 4, cur120);
                F(player + 0xCBC, accel);
                char line[400];
                snprintf(line, sizeof(line),
                         "boost: key=%d side=%d flag=%u mod[f0]=%.4f mod[f1]=%.4f fatigued0=%.4f fatigued1=%.4f cb4=%.4f cb8=%.4f cbc=%.4f sprintBase=%.4f P=%llX GC=%llX",
                         idx, side, flag, m[0], m[1], m[2], m[3], st.speedNow, st.speedBase, accel, base678, static_cast<unsigned long long>(player),
                         static_cast<unsigned long long>(gc));
                (void)fatigue;
                (void)cur120;
                // В журнал — только когда значения изменились (новый матч, игра пересчитала предел, другой множитель).
                if (speedDiag_ != line) {
                    speedDiag_ = line;
                    st.diag = line;
                }
            }
        }
    }

    // --- Мощный удар (общие данные, держится только пока «Пушечный удар+» в матче есть у вас одного) ---
    if (!wantShot && !shot_.active) return;
    std::string why, shotDiag;
    uintptr_t arr[2] = {};
    if (const std::string& g = CheckShotGuards(); !g.empty()) {
        why = g;
    } else if (!rec) {
        why = where;
    } else {
        uint64_t g0 = 0, p0 = 0, rootAttr = 0, kick = 0;
        if (!Q(image + kAttribRootRva, g0) || !UserPtr(g0) || !Q(g0, p0) || !UserPtr(p0) || !Q(p0 + 8, rootAttr) || !UserPtr(rootAttr) ||
            !Q(rootAttr + 0xA0, kick) || !UserPtr(kick & ~uint64_t(4))) {
            why = "Настройки удара не найдены.";
        } else {
            kick &= ~uint64_t(4);
            const uintptr_t slots[2] = {0x38, 0x18};   // shootingpowershot, powershot_semi
            for (int i = 0; i < 2 && why.empty(); ++i) {
                uint64_t inst = 0, vt = 0, a = 0, name = 0;
                int32_t count = 0;
                char text[256] = {};   // полное имя настроек длинное: .../gp_kickshot/gp_kickshot_shootingpowershot...
                char d[300];
                if (!Q(static_cast<uintptr_t>(kick + slots[i]), inst) || !UserPtr(inst & ~uint64_t(4))) {
                    snprintf(d, sizeof(d), "boost: удар: слот +0x%llX: указатель %llX", static_cast<unsigned long long>(slots[i]), static_cast<unsigned long long>(inst));
                    shotDiag = d;
                    why = "Настройки мощного удара не найдены.";
                    break;
                }
                inst &= ~uint64_t(4);
                if (!Q(static_cast<uintptr_t>(inst), vt) || vt != image + kKickVtableRva || !Q(static_cast<uintptr_t>(inst + 0x18), name) ||
                    mem::SafeRead(static_cast<uintptr_t>(name), text, sizeof(text) - 1) == 0) {
                    snprintf(d, sizeof(d), "boost: удар: слот +0x%llX inst=%llX vtable RVA %llX (ожидалась %llX) name=%llX", static_cast<unsigned long long>(slots[i]),
                             static_cast<unsigned long long>(inst), static_cast<unsigned long long>(vt - image), static_cast<unsigned long long>(kKickVtableRva),
                             static_cast<unsigned long long>(name));
                    shotDiag = d;
                    why = "Настройки мощного удара не распознаны.";
                    break;
                }
                std::string lower(text);
                for (auto& ch : lower) ch = static_cast<char>(tolower(static_cast<unsigned char>(ch)));
                const bool qa = Q(static_cast<uintptr_t>(inst + 0x158), a);
                const bool qc = qa && a >= 0x10000 && D(static_cast<uintptr_t>(a - 4), count);
                if (lower.find("powershot") == std::string::npos || !qa || (a & 3) != 0 || a < 0x10000 || !qc ||
                    (static_cast<uint32_t>(count) & 0x7FFFFFFFu) != 3) {
                    float first[3] = {};
                    if (qc) mem::SafeRead(static_cast<uintptr_t>(a), first, sizeof(first));
                    snprintf(d, sizeof(d), "boost: удар: слот +0x%llX name='%s' arr=%llX count=0x%X values=%.3f/%.3f/%.3f (sentinel RVA 0x9EA4670: %s)",
                             static_cast<unsigned long long>(slots[i]), text, static_cast<unsigned long long>(a), static_cast<unsigned>(count), first[0], first[1],
                             first[2], (a - image) == 0x9EA4670 ? "да" : "нет");
                    shotDiag = d;
                    why = "Массив множителей мощного удара не распознан.";
                    break;
                }
                arr[i] = static_cast<uintptr_t>(a);
            }
            if (why.empty() && arr[1] == arr[0]) arr[1] = 0;   // обе настройки ссылаются на один массив: держим один раз
        }
        if (why.empty()) {
            // Уровень «Пушечного удара» у всех игроков обеих команд: «плюс» (2) должен быть только у вас.
            uint8_t mine = 0;
            int others = 0;
            if (mem::SafeRead(rec + kRecLevels + kPowerShotStyle, &mine, 1) != 1) why = "Уровни стилей вашего игрока недоступны.";
            for (int t = 0; t < 2 && why.empty(); ++t) {
                const uintptr_t blk = static_cast<uintptr_t>(ms + t * kMsTeamStride);
                int32_t n = 0;
                if (!D(blk + kMsCount, n) || n < 1 || n > 25) { why = "Составы не распознаны."; break; }
                for (int i = 0; i < n; ++i) {
                    const uintptr_t r = blk + kMsRecords + static_cast<uintptr_t>(i) * kMsRecStride;
                    uint8_t lvl = 0;
                    if (r == rec) continue;
                    if (mem::SafeRead(r + kRecLevels + kPowerShotStyle, &lvl, 1) != 1) { why = "Уровни стилей игроков недоступны."; break; }
                    if (lvl == 2) ++others;
                }
            }
            if (why.empty() && mine != 2) why = "У вашего игрока нет «Пушечного удара+»: включите «плюс» на вкладке «Стили игры».";
            else if (why.empty() && others > 0) why = "«Пушечный удар+» есть ещё у " + std::to_string(others) + " игрок(ов) в матче — множитель не поднимаю.";
        }
    }
    if (!shotDiag.empty() && shotDiag != shotDiag_) {
        shotDiag_ = shotDiag;
        st.diag += (st.diag.empty() ? "" : "\n") + shotDiag;
    }
    if (shot_.active && (shot_.arr[0] != arr[0] || shot_.arr[1] != arr[1])) RestoreShared(events);   // массивы сменились
    if (!wantShot || !why.empty()) {
        RestoreShared(events);
        st.shotReason = wantShot ? why : std::string();
        return;
    }
    const float f = o.shotFactor < 1.0f ? 1.0f : (o.shotFactor > 1.5f ? 1.5f : o.shotFactor);
    // Сначала оба значения читаются и проверяются, потом пишутся: частичная запись без учёта невозможна.
    int32_t cur[2] = {};
    uint32_t orig[2] = {};
    for (int i = 0; i < 2; ++i) {
        if (!arr[i]) continue;
        if (!D(arr[i] + 8, cur[i])) { RestoreShared(events); st.shotReason = "Массив множителей недоступен."; return; }
        const uint32_t c = static_cast<uint32_t>(cur[i]);
        const bool ours = shot_.active && shot_.arr[i] == arr[i] && c == shot_.wrote[i];
        if (!ours && !FloatSane(c, 0.5f, 2.0f)) {
            RestoreShared(events);
            st.shotReason = "Множитель мощного удара вне ожидаемых пределов — не трогаю.";
            return;
        }
        orig[i] = ours ? shot_.orig[i] : c;
    }
    bool any = false, allHeld = true;
    for (int i = 0; i < 2; ++i) {
        if (!arr[i]) { shot_.arr[i] = 0; continue; }
        const uint32_t target = Bits(FromBits(orig[i]) * f);
        shot_.arr[i] = arr[i];
        shot_.orig[i] = orig[i];
        shot_.wrote[i] = target;
        shot_.active = true;                     // с этого момента RestoreShared вернёт всё, что записано
        if (static_cast<uint32_t>(cur[i]) == target) continue;
        if (Cas(arr[i] + 8, cur[i], static_cast<int32_t>(target))) any = true;
        else allHeld = false;
    }
    st.shotHeld = allHeld;
    if (!allHeld) st.shotReason = "Множитель мощного удара не записался, повтор.";
    if (any) {
        char line[160];
        snprintf(line, sizeof(line), "SHOT_POWER_BOOST PID=%lu ID=%d SCALAR=%.3f>%.3f", GetCurrentProcessId(), dbid, FromBits(shot_.orig[0]), FromBits(shot_.orig[0]) * f);
        events.push_back(line);
    }
}

} // namespace fc::mr
