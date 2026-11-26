// Поддержка тренеров клуба и сборной в карьере игрока (FC27.exe 27.0.9318658.0).
//
// Блок данных PAP лежит в объекте менеджера карьеры игрока по смещению +0x358. Источник — сериализатор
// 147F21714 (парный загрузчик 147F30A94), вызываемый из 147F39214 (блок сохранения 'mpap') как
// lea rcx,[rdi+0x358]. Поля блока:
//   +0x60 i32[4] шкала поддержки клуба     +0x70 i32[4] шкала сборной
//            (четыре возрастающих порога: поздняя замена, ранняя замена, стартовый состав, предел шкалы)
//   +0x80 i16 поддержка тренера клуба      +0x82 i16 поддержка тренера сборной (-1, пока не вызван)
//   +0x84 u8  статус в клубе               +0x85 i8  статус в сборной (-1, пока не вызван)
//            (по статусу тренер выбирает состав, 3 — стартовый состав)
//   +0x88 mLastFavorUpdateAmount ...       +0xA0 mUserId, +0xA4 i32 mPlayerId (147F1EB00)
// После матча, тренировки или симуляции дня игра пересчитывает поддержку, поэтому максимум нужно удерживать.
#pragma once
#include <cstdint>
#include <string>
#include <vector>

namespace fc::cf {

constexpr size_t kClubScale = 0x60, kNationalScale = 0x70;
constexpr size_t kClubFavor = 0x80, kNationalFavor = 0x82, kClubStatus = 0x84, kNationalStatus = 0x85;
constexpr size_t kPlayerId = 0xA4, kBlockSize = 0xA8;
constexpr size_t kOwnerToBlock = 0x358;
constexpr int kStartingStatus = 3;

struct State {
    int playerId = 0;
    int clubScale[4] = {}, nationalScale[4] = {};
    int club = 0, national = -1;            // очки поддержки
    int clubStatus = 0, nationalStatus = -1;
    int ClubTarget() const { return clubScale[3]; }
    int NationalTarget() const { return nationalScale[3]; }
    bool InNational() const;                // вызван в сборную: своя поддержка >= 0 и шкала распознана
    bool AtMaximum() const;                 // всё уже на пределе шкалы и в стартовом составе
};

// Проверка раскладки блока (kBlockSize байт) для игрока playerId. Не доказывает, что это блок, — отсекает мусор.
bool Parse(const uint8_t* block, int playerId, State& out);

struct Block {
    uintptr_t address = 0, allocationBase = 0;
    State state;
};

// Поиск блока игрока playerId по всей памяти процесса. Пустая строка — найден ровно один блок,
// иначе понятное описание (UTF-8). Перед поиском сверяются версия FC27.exe и фрагменты кода.
std::string Find(int playerId, Block& out);

// Перечитать блок по известному адресу. false — память недоступна или блок больше не похож на блок игрока.
bool Refresh(Block& block);

// Поднять поддержку клуба (и сборной, если игрок в ней) до предела шкалы, статус — до стартового состава.
// Значения выше не понижаются. Запись — по 4 байта с проверкой ожидаемого значения и перечитыванием.
// changes получает строки вида "CLUB=265>300". Возвращает пустую строку или описание ошибки.
std::string Raise(Block& block, std::vector<std::string>& changes);

} // namespace fc::cf
