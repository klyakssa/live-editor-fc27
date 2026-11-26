// Стили игры (PlayStyles) созданного игрока карьеры: маски TRAIT1/TRAIT2 (обычные) и IconTrait1/IconTrait2
// («плюс») в строке таблицы players. Работает внутри игры (сборка 27.0.9318658.0).
#pragma once
#include "gamedb.h"

#include <memory>
#include <string>
#include <vector>

namespace fc::ps {

struct Masks {
    int trait1 = 0, trait2 = 0, icon1 = 0, icon2 = 0;
    bool operator==(const Masks& o) const { return trait1 == o.trait1 && trait2 == o.trait2 && icon1 == o.icon1 && icon2 == o.icon2; }
    bool operator!=(const Masks& o) const { return !(*this == o); }
    std::string Text() const;   // "TRAIT1/TRAIT2 IconTrait1/IconTrait2" для журнала
};

struct Player {
    int id = 0, overall = 0;
    uintptr_t rowAddress = 0, allocationBase = 0;
    Masks masks;
};

class Session {
public:
    // Бросает db::Error (UTF-8 по-русски): не та сборка, база не загружена, таблицы не распознаны.
    static std::unique_ptr<Session> Open();

    int Bits1() const { return bits1_; }   // разрядность TRAIT1/IconTrait1 (30)
    int Bits2() const { return bits2_; }   // разрядность TRAIT2/IconTrait2 (17)

    std::vector<int> CreatedPlayers() const;   // createplayer.create_playerid > 0, без повторов
    Player Read(int id) const;                 // полный поиск строки; бросает db::Error
    // Перечитать строку по известному адресу. false — строка переехала или там другой игрок (нужен Read).
    bool Refresh(Player& p) const;
    // Записать маски: свежая строка -> новые биты -> запись изменившихся 4-байтовых слов с проверкой ожидаемого
    // значения и перечитыванием. Возвращает пустую строку при успехе или описание ошибки; p.masks обновляется.
    std::string Apply(Player& p, const Masks& want) const;

private:
    explicit Session(std::unique_ptr<db::Database> database);
    Masks ReadMasks(const std::vector<uint8_t>& row) const;

    std::unique_ptr<db::Database> db_;
    db::Table players_, created_;
    int bits1_ = 0, bits2_ = 0;
};

// Номер созданного игрока загруженной карьеры (первый из createplayer) или 0: карьера не загружена,
// другая сборка, база не распознана. Не бросает. Дёшево (несколько таблиц базы), без поиска по памяти —
// поэтому годится как проверка «карьера загружена» перед полным поиском.
int CreatedPlayerId();

} // namespace fc::ps
