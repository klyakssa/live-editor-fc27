// Раскладка записи прогресса архетипа (ArchetypeData) в FC27.exe 27.0.9318658.0.
// Источник: сериализатор 147F20EEC (и парный 147F300A8), блок сохранения 'arch' (0x61726368),
// вызываемый из 147F378D0 с записью по адресу owner + 0x7D0.
//   +0x00 u8  mArchetypeId          +0x01 u8  mArchetypeLevel
//   +0x02 u8  mArchetypeResetLevel  +0x03 u8  mEquipedSpecializationId
//   +0x04 i32 mRivalryXPBoostRemainingDuration
//   +0x08 f32 mRivalryXPBoostPercent
//   +0x0C i32 mArchetypeXP
//   +0x10 i32 mAvailableAPs   <- свободные очки навыков на экране развития
//   +0x14 i32 mTotalGainedAPs
//   +0x18     mPlayedDrills: eastl rbtree, якорь = right, left, parent (пустое дерево: right == left == &якорь, parent == 0)
// Владелец (запись - 0x7D0) в сборке 27.0.9318658.0: vtable RVA 0xB09B2D0 по +0, вторая vtable RVA 0xB09B440 по +0x10
// (подтверждено на живой игре 26.11.2026: очки 889 -> 885 после траты 4 очков, архетип 11, уровень 17).
#pragma once
#include <cmath>
#include <cstdint>
#include <cstring>

namespace fc::sp {

// Кривая уровней архетипа во владельце (загрузчик 147BC1CE8: таблицы cm_level_curve / cm_level_curve_progress):
// eastl::vector по +0x2E8 (begin) и +0x2F0 (end), элементы по 0x20 байт: +0x00 i8 level, +0x04 i32 xprequired
// (накопительный порог), +0x08 i32 apearned (очки за достижение уровня). Последний элемент — максимальный уровень.
// AddXP 147E95E64 прибавляет XP к +0x7DC (запись +0x0C) и обрезает по последнему порогу, затем CheckLevelUp 147E7EF44
// выбирает самый высокий уровень с xprequired <= XP и вызывает SetLevel 147E7F268: сумма apearned за пройденные
// уровни идёт и в mAvailableAPs, и в mTotalGainedAPs, затем пишется байт уровня. Уровня, которого нет в кривой,
// быть не должно: GetProgress 147E86600 индексирует кривую результатом поиска уровня без проверки на -1.
constexpr uintptr_t kOwnerCurveBegin = 0x2E8, kOwnerCurveEnd = 0x2F0;
constexpr size_t kCurveEntrySize = 0x20;
constexpr uintptr_t kRecordLevel = 0x01, kRecordXP = 0x0C, kRecordTotalAPs = 0x14;

constexpr uintptr_t kOwnerToRecord = 0x7D0;
constexpr uintptr_t kRecordAvailableAPs = 0x10;
constexpr size_t kRecordSize = 0x30;
constexpr uintptr_t kOwnerVtableRva = 0xB09B2D0;      // только для 27.0.9318658.0
constexpr uintptr_t kOwnerSecondVtableRva = 0xB09B440;

struct ArchetypeRecord {
    uint8_t id, level, resetLevel, specialization;
    int32_t boostDuration;
    float boostPercent;
    int32_t xp, availableAPs, totalGainedAPs;
    uint64_t drillsRight, drillsLeft, drillsParent;
};
static_assert(sizeof(ArchetypeRecord) == kRecordSize);

inline bool UserPointer(uint64_t p) { return p >= 0x10000 && p < 0x00007FFFFFFF0000ULL; }

// Проверка правдоподобия полей. Не доказывает, что это запись, — только отсекает мусор.
inline bool PlausibleRecord(const ArchetypeRecord& r, uintptr_t recordAddress)
{
    // Уровень — знаковый байт (игра читает его movsx); кривая уровней может быть длиннее 100.
    if (r.id > 63 || r.level < 1 || r.level > 127) return false;
    if (r.boostDuration < 0 || r.boostDuration > 10000000) return false;
    if (!std::isfinite(r.boostPercent) || r.boostPercent < 0.0f || r.boostPercent > 1000.0f) return false;
    if (r.xp < 0 || r.xp > 1000000000) return false;
    if (r.availableAPs < 0 || r.availableAPs > 1000000) return false;
    if (r.totalGainedAPs < 0 || r.totalGainedAPs > 10000000) return false;
    const uint64_t anchor = recordAddress + 0x18;
    bool empty = r.drillsRight == anchor && r.drillsLeft == anchor && r.drillsParent == 0;
    if (!empty && (!UserPointer(r.drillsRight) || !UserPointer(r.drillsLeft) || !UserPointer(r.drillsParent))) return false;
    if ((r.drillsRight | r.drillsLeft | r.drillsParent) & 7) return false;
    return true;
}

inline ArchetypeRecord ReadRecord(const uint8_t* p)
{
    ArchetypeRecord r;
    std::memcpy(&r, p, sizeof(r));
    return r;
}

} // namespace fc::sp
