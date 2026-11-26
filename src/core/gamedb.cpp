#include "gamedb.h"

#include <array>
#include <cstring>

namespace fc::db {
namespace {

const std::array<uint32_t, 256>& CrcTable()
{
    static const std::array<uint32_t, 256> table = [] {
        std::array<uint32_t, 256> t{};
        for (uint32_t i = 0; i < 256; ++i) {
            uint32_t v = i;
            for (int k = 0; k < 8; ++k) v = (v & 1) ? (v >> 1) ^ 0xEDB88320u : v >> 1;
            t[i] = v;
        }
        return t;
    }();
    return table;
}

void Require(bool ok, const std::string& message)
{
    if (!ok) throw Error(message);
}

constexpr size_t kTableEntry = 0x68;   // элемент массива таблиц (imul rax, rax, 0x68 в 140ACFBA6)

} // namespace

uint32_t Hash(const std::string& name)
{
    uint32_t v = 0;
    for (unsigned char b : name) v = (v >> 8) ^ CrcTable()[(v ^ (b & 0xDF)) & 0xFF];
    return v;
}

const Field& Table::At(const std::string& field) const
{
    auto it = fields.find(field);
    if (it == fields.end()) throw Error("Поле \"" + field + "\" таблицы \"" + name + "\" не загружено.");
    return it->second;
}

int ReadPacked(const std::vector<uint8_t>& row, const Field& f)
{
    Require(f.depth >= 1 && f.depth <= 31 && f.offset >= 0 && static_cast<size_t>(f.offset + f.depth) <= row.size() * 8, "Некорректное поле базы.");
    uint32_t v = 0;
    for (int i = 0; i < f.depth; ++i) {
        int bit = f.offset + i;
        v |= static_cast<uint32_t>((row[bit / 8] >> (bit % 8)) & 1) << i;
    }
    return static_cast<int>(v) + f.bias;
}

void WritePacked(std::vector<uint8_t>& row, const Field& f, int value)
{
    ReadPacked(row, f);
    long long raw = static_cast<long long>(value) - f.bias;
    Require(raw >= 0 && raw < (1LL << f.depth), "Значение вне разрядности поля.");
    for (int i = 0; i < f.depth; ++i) {
        int bit = f.offset + i;
        uint8_t mask = static_cast<uint8_t>(1u << (bit % 8));
        row[bit / 8] = static_cast<uint8_t>(((raw >> i) & 1) ? (row[bit / 8] | mask) : (row[bit / 8] & ~mask));
    }
}

void Database::Bytes(uintptr_t at, void* out, size_t size) const
{
    Require(read_(at, out, size) == size, "Память базы данных игры недоступна. Загрузите карьеру и повторите.");
}

uintptr_t Database::Ptr(uintptr_t at) const
{
    uint64_t p = 0;
    Bytes(at, &p, 8);
    Require(p >= 0x10000 && p < 0x7FFFFFFFFFFFull, "Указатель базы данных игры недоступен.");
    return static_cast<uintptr_t>(p);
}

int32_t Database::Int(uintptr_t at) const { int32_t v = 0; Bytes(at, &v, 4); return v; }
uint16_t Database::Short(uintptr_t at) const { uint16_t v = 0; Bytes(at, &v, 2); return v; }

Database::Database(Reader reader, uintptr_t image) : read_(std::move(reader)), image_(image)
{
    root_ = image_ + kRootRva;
    uintptr_t native = Ptr(root_);
    Require(Ptr(native + 8) == root_, "База данных игры не найдена. Загрузите карьеру и повторите.");
    tableArray_ = Ptr(root_ + 0x30);
    tableCount_ = Int(root_ + 0x38);
    Require(tableCount_ > 0 && tableCount_ < 1000, "Число таблиц базы не распознано.");
}

void Database::Validate() const
{
    Require(Ptr(root_ + 0x30) == tableArray_ && Int(root_ + 0x38) == tableCount_, "База данных игры изменилась. Прочитайте данные заново.");
}

Table Database::Load(const std::string& name, const std::vector<std::string>& wanted) const
{
    Validate();
    const uint32_t hash = Hash(name);
    std::vector<uint8_t> all(static_cast<size_t>(tableCount_) * kTableEntry);
    Bytes(tableArray_, all.data(), all.size());
    uintptr_t address = 0;
    int matches = 0;
    for (int i = 0; i < tableCount_; ++i) {
        uint32_t h;
        std::memcpy(&h, all.data() + i * kTableEntry + 16, 4);
        if (h == hash) { address = tableArray_ + i * kTableEntry; ++matches; }
    }
    Require(matches == 1, "Таблица \"" + name + "\" в базе игры не найдена.");

    Table t;
    t.name = name;
    t.address = address;
    t.raw = Ptr(address + 40);
    t.meta = Ptr(address + 48);
    t.fieldCount = Int(address + 56);
    Require(t.fieldCount > 0 && t.fieldCount < 300, "Число полей таблицы \"" + name + "\" не распознано.");
    t.data = Ptr(t.raw + 48);
    t.stride = Int(t.raw + 68);
    t.count = Short(t.raw + 124);
    uint8_t fieldsByte = 0;
    Bytes(t.raw + 130, &fieldsByte, 1);
    Require(t.stride > 0 && t.stride < 4096 && t.count <= Short(t.raw + 120) && fieldsByte == t.fieldCount,
            "Структура таблицы \"" + name + "\" не распознана.");

    std::vector<uint8_t> meta(static_cast<size_t>(t.fieldCount) * 80), defs(static_cast<size_t>(t.fieldCount) * 16);
    Bytes(t.meta, meta.data(), meta.size());
    Bytes(t.raw + 132, defs.data(), defs.size());
    auto i32 = [](const std::vector<uint8_t>& b, size_t at) { int32_t v; std::memcpy(&v, b.data() + at, 4); return v; };
    for (const auto& fieldName : wanted) {
        const uint32_t fieldHash = Hash(fieldName);
        bool found = false;
        Field f;
        for (int j = 0; j < t.fieldCount; ++j) {
            if (static_cast<uint32_t>(i32(meta, j * 80 + 16)) != fieldHash) continue;
            for (int n = 0; n < t.fieldCount; ++n) {
                if (i32(meta, j * 80 + 20) != i32(defs, n * 16 + 8)) continue;
                Require(!found, "Поле \"" + fieldName + "\" в таблице \"" + name + "\" неоднозначно.");
                f.type = i32(defs, n * 16);
                f.offset = i32(defs, n * 16 + 4);
                f.depth = i32(defs, n * 16 + 12);
                f.bias = i32(meta, j * 80 + 32);
                f.max = i32(meta, j * 80 + 36);
                Require(f.offset >= 0 && f.depth > 0 && f.offset + f.depth <= t.stride * 8, "Поле \"" + fieldName + "\" выходит за границы строки.");
                found = true;
            }
        }
        Require(found, "Поле \"" + fieldName + "\" в таблице \"" + name + "\" не найдено.");
        t.fields[fieldName] = f;
    }
    return t;
}

void Database::Check(const Table& t) const
{
    Require(Ptr(t.address + 40) == t.raw && Ptr(t.address + 48) == t.meta && Ptr(t.raw + 48) == t.data &&
                Int(t.raw + 68) == t.stride && Short(t.raw + 124) == t.count,
            "Таблица \"" + t.name + "\" переехала. Прочитайте данные заново.");
}

std::vector<Row> Database::Rows(const Table& t) const
{
    std::vector<uint8_t> all(static_cast<size_t>(t.stride) * t.count);
    if (!all.empty()) Bytes(t.data, all.data(), all.size());
    std::vector<Row> rows;
    for (int i = 0; i < t.count; ++i) {
        if (all[static_cast<size_t>(i + 1) * t.stride - 1] & 0x80) continue;   // строка удалена
        Row r;
        r.address = t.data + static_cast<uintptr_t>(i) * t.stride;
        r.bytes.assign(all.begin() + static_cast<ptrdiff_t>(i) * t.stride, all.begin() + static_cast<ptrdiff_t>(i + 1) * t.stride);
        rows.push_back(std::move(r));
    }
    return rows;
}

bool Database::FindRow(const Table& t, const std::string& key, int id, Row& out) const
{
    const Field& f = t.At(key);
    bool found = false;
    for (auto& r : Rows(t)) {
        if (ReadPacked(r.bytes, f) != id) continue;
        Require(!found, "В таблице \"" + t.name + "\" несколько строк для номера " + std::to_string(id) + ".");
        out = std::move(r);
        found = true;
    }
    return found;
}

std::vector<uint8_t> Database::ReadRow(const Table& t, uintptr_t address) const
{
    std::vector<uint8_t> row(static_cast<size_t>(t.stride));
    Bytes(address, row.data(), row.size());
    return row;
}

int Database::Value(const Table& t, const std::vector<uint8_t>& row, const std::string& field) const
{
    const Field& f = t.At(field);
    Require(f.type == 3, "Поле \"" + field + "\" не является числовым.");
    return ReadPacked(row, f);
}

} // namespace fc::db
