// Доступ к базе данных игры (таблицы players, createplayer и т. д.). Порт GameDatabase из C#-редактора
// (Database.cs) на сборку 27.0.9318658.0. Чтение памяти идёт через Reader, поэтому тот же код работает
// и внутри игры (SafeRead), и во внешней исследовательской утилите (ReadProcessMemory).
#pragma once
#include <cstdint>
#include <functional>
#include <map>
#include <stdexcept>
#include <string>
#include <vector>

namespace fc::db {

// Сколько байт удалось прочитать (0 при ошибке).
using Reader = std::function<size_t(uintptr_t address, void* out, size_t size)>;

constexpr uintptr_t kRootRva = 0xD2D9230;      // корень базы, 27.0.9318658.0 (найден по [[root]+8] == root)

struct Error : std::runtime_error { using std::runtime_error::runtime_error; };   // сообщение UTF-8 по-русски

struct Field { int type = 0, offset = 0, depth = 0, bias = 0, max = 0; };   // offset/depth в битах

struct Table {
    std::string name;
    uintptr_t address = 0, raw = 0, data = 0, meta = 0;
    int stride = 0, count = 0, fieldCount = 0;
    std::map<std::string, Field> fields;
    const Field& At(const std::string& field) const;
};

struct Row { uintptr_t address = 0; std::vector<uint8_t> bytes; };

uint32_t Hash(const std::string& name);   // CRC32 (0xEDB88320) по байтам & 0xDF — хеш имён таблиц и полей

// Упакованное поле строки: depth бит начиная с бита offset, плюс bias.
int ReadPacked(const std::vector<uint8_t>& row, const Field& f);
void WritePacked(std::vector<uint8_t>& row, const Field& f, int value);   // бросает Error при выходе за разрядность

class Database {
public:
    Database(Reader reader, uintptr_t image);
    void Validate() const;                                       // база не переехала
    Table Load(const std::string& name, const std::vector<std::string>& wanted) const;
    void Check(const Table& t) const;                            // таблица не переехала
    std::vector<Row> Rows(const Table& t) const;                 // живые строки (без флага удаления)
    bool FindRow(const Table& t, const std::string& key, int id, Row& out) const;   // ровно одна строка или Error
    std::vector<uint8_t> ReadRow(const Table& t, uintptr_t address) const;
    int Value(const Table& t, const std::vector<uint8_t>& row, const std::string& field) const;

private:
    uintptr_t Ptr(uintptr_t at) const;
    int32_t Int(uintptr_t at) const;
    uint16_t Short(uintptr_t at) const;
    void Bytes(uintptr_t at, void* out, size_t size) const;

    Reader read_;
    uintptr_t image_ = 0, root_ = 0, tableArray_ = 0;
    int tableCount_ = 0;
};

} // namespace fc::db
