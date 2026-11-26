// Профиль автопоиска очков навыков игрока для конкретной сборки FC27.exe.
// До подтверждения структуры на живой игре AutoFind сообщает "не поддерживается", и оверлей
// работает в ручном режиме (поиск + отсев).
#pragma once
#include <cstdint>
#include <string>
#include <vector>

namespace fc::sp {

struct Location {
    uintptr_t address = 0;
    uintptr_t allocationBase = 0;
    std::string role;          // "основное значение", "копия интерфейса" и т. п.
};

struct AutoResult {
    bool supported = false;    // профиль для этой сборки существует и все проверки прошли
    std::string reason;        // UTF-8: почему не найдено / что найдено
    std::vector<Location> locations;
    int32_t value = 0;         // текущее значение (одинаковое во всех locations)
};

// ProductVersion главного модуля процесса ("27.0.9318658.0"), прочитанная из ресурса RT_VERSION
// без version.dll (в папке игры version.dll — чужой прокси).
std::string GameVersion();

AutoResult AutoFind();

// --- Уровень и XP архетипа ------------------------------------------------------------------------
struct LevelEntry { int level = 0, xpRequired = 0, apEarned = 0; };

struct Archetype {
    uintptr_t record = 0, allocationBase = 0;   // запись ArchetypeData (владелец + 0x7D0)
    int id = 0, level = 0, xp = 0, availableAPs = 0, totalGainedAPs = 0;
    std::vector<LevelEntry> curve;              // проверенная кривая: уровни подряд, пороги не убывают
    int MaxLevel() const { return curve.empty() ? 0 : curve.back().level; }
    const LevelEntry* Entry(int lvl) const;     // nullptr, если такого уровня в кривой нет
    // Очки, которые игра начислила бы при переходе с текущего уровня на target (сумма apearned).
    int APsTo(int target) const;
};

// Прочитать и проверить запись по адресу mAvailableAPs из AutoFind: обе vtable владельца, правдоподобие полей,
// тот же AllocationBase, кривая уровней. Пустая строка — успех, иначе причина (UTF-8).
std::string ReadArchetype(uintptr_t availableAPsAddress, uintptr_t allocationBase, Archetype& out);

// Быстрая проверка, что по адресу mAvailableAPs всё ещё живая запись архетипа (обе vtable владельца, поля
// правдоподобны, тот же AllocationBase). Без кривой уровней — для удержания каждые 2 секунды.
bool RecordAlive(uintptr_t availableAPsAddress, uintptr_t allocationBase);

// Поднять уровень до target так же, как это делает игра (SetLevel): XP = порог target, очки за пройденные уровни
// прибавляются к свободным и ко всем полученным (если grantAPs), затем байт уровня. Только вверх, только до уровня
// из кривой. xpOnly — записать только XP: уровень и очки игра начислит сама после следующего матча.
// Каждая запись — 4 байта с проверкой ожидаемого значения. Если запись очков или уровня не удалась, уже записанные
// очки возвращаются назад (XP остаётся: игра сама поднимет уровень и начислит очки после матча).
// changes: "XP=1>2" и т. п.; granted — сколько очков реально добавлено к свободным. Возвращает "" или ошибку;
// a перечитывается.
std::string RaiseLevel(Archetype& a, int target, bool xpOnly, bool grantAPs, std::vector<std::string>& changes, int& granted);

} // namespace fc::sp
