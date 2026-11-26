// Поиск int32 по значению с отсевом. Порт Scanner.First/Refine и CandidateBlock.Match (Core.cs).
#pragma once
#include "memory.h"

#include <atomic>
#include <functional>
#include <stdexcept>
#include <string>

namespace fc::scan {

constexpr size_t kChunk = 65536;          // размер блока чтения, как в C#
constexpr size_t kStep = 4;               // int32, выравнивание 4

// Маска совпадений хранится в одной из трёх форм:
//  - bits и offsets пусты — совпали все slots;
//  - offsets — отсортированные номера позиций (мало совпадений, не больше байт, чем битовая карта);
//  - bits — битовая карта на slots бит (много совпадений).
struct Block {
    uintptr_t address = 0;
    uintptr_t allocationBase = 0;
    uint32_t slots = 0;                    // число позиций int32 в блоке
    uint32_t count = 0;                    // число совпадений
    std::vector<uint64_t> bits;            // плотная форма
    std::vector<uint16_t> offsets;         // разреженная форма
    bool Contains(uint32_t slot) const;
    size_t Footprint() const;              // байт памяти на блок вместе с маской
};

// Пределы результата. При превышении поиск/отсев бросает std::runtime_error «слишком большой объём».
struct Limits {
    uint64_t maxFootprint = 192ull * 1024 * 1024;   // блоки + маски одного результата
    uint64_t maxCount = 50'000'000;                  // совпадений всего
};

struct Result {
    std::vector<Block> blocks;
    uint64_t count = 0, bytesRead = 0, bytesSkipped = 0;
    int32_t value = 0;
    int changes = 0;                       // сколько раз значение менялось между отсевами
};

struct Candidate { uintptr_t address; uintptr_t allocationBase; };

using Progress = std::function<void(const std::string& utf8)>;

// Полный проход по памяти процесса. Пропускает регионы, не прошедшие IsScannable, и диапазоны exclusions.
// Возвращает false, если cancel стал true. Бросает std::runtime_error (сообщение UTF-8 по-русски)
// при превышении пределов (64 ГБ прочитано+пропущено, > 500000 блоков или Limits) или если ничего не прочитано.
// При исключении out очищается.
bool First(int32_t value, const mem::Exclusions& exclusions, Result& out, const std::atomic<bool>& cancel, const Progress& progress,
           const Limits& limits = {});

// Отсев: перечитывает только блоки prior, учитывая только позиции из маски. Блок отбрасывается,
// если регион больше не IsScannable или AllocationBase изменился.
bool Refine(const Result& prior, int32_t value, Result& out, const std::atomic<bool>& cancel, const Progress& progress,
            const Limits& limits = {});

// Первые limit адресов кандидатов (по возрастанию адреса внутри блока, блоки в порядке результата).
std::vector<Candidate> List(const Result& result, size_t limit);

} // namespace fc::scan
