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

} // namespace fc::sp
