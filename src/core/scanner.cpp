#include "scanner.h"

#include <algorithm>
#include <bit>
#include <cstring>

namespace fc::scan {
namespace {
using Range = std::pair<uintptr_t, uintptr_t>;

constexpr uintptr_t kPage = 4096;
constexpr uint64_t kMaxBytes = 64ull * 1024 * 1024 * 1024;
constexpr size_t kMaxBlocks = 500000;
constexpr ULONGLONG kReportMs = 250;

uintptr_t AlignUp(uintptr_t v, uintptr_t a) { return (v + a - 1) & ~(a - 1); }
uintptr_t AlignDown(uintptr_t v, uintptr_t a) { return v & ~(a - 1); }

constexpr uint32_t kMaxSlots = static_cast<uint32_t>(kChunk / kStep);   // 16384: номер позиции помещается в uint16_t
static_assert(kMaxSlots <= 65536);

[[noreturn]] void TooLarge(Result& out)
{
    out = Result{};   // не держим память частичного результата
    throw std::runtime_error("Слишком большой объём памяти для поиска. Поиск отменён без записи. "
                             "Попробуйте начать с ненулевого количества очков после сброса развития.");
}

// Обход совпавших позиций блока по возрастанию; f возвращает false, чтобы остановиться.
template <class F>
void ForEachSlot(const Block& block, F&& f)
{
    if (!block.offsets.empty()) {
        for (uint16_t slot : block.offsets)
            if (!f(static_cast<uint32_t>(slot))) return;
    } else if (!block.bits.empty()) {
        for (size_t w = 0; w < block.bits.size(); ++w) {
            for (uint64_t word = block.bits[w]; word != 0; word &= word - 1) {
                uint32_t slot = static_cast<uint32_t>(w * 64 + std::countr_zero(word));
                if (slot < block.slots && !f(slot)) return;
            }
        }
    } else {
        for (uint32_t i = 0; i < block.slots; ++i)
            if (!f(i)) return;
    }
}

// Записывает в блок маску по отсортированным позициям hits[0..count): выбирает самую компактную форму.
void SetMask(Block& block, const uint16_t* hits, uint32_t count)
{
    block.count = count;
    block.bits = {};
    block.offsets = {};
    if (count == block.slots) return;
    size_t words = (static_cast<size_t>(block.slots) + 63) / 64;
    if (static_cast<size_t>(count) * sizeof(uint16_t) <= words * sizeof(uint64_t)) {
        block.offsets.assign(hits, hits + count);
        return;
    }
    block.bits.assign(words, 0);
    for (uint32_t i = 0; i < count; ++i) block.bits[hits[i] >> 6] |= 1ull << (hits[i] & 63);
}

// Учёт памяти результата: блоки (по ёмкости вектора) + маски, и общего числа совпадений.
class Budget {
public:
    Budget(Result& out, const Limits& limits) : out_(out), limits_(limits) {}
    void Add(Block&& block)
    {
        masks_ += block.Footprint() - sizeof(Block);
        out_.count += block.count;
        out_.blocks.push_back(std::move(block));
        uint64_t footprint = masks_ + static_cast<uint64_t>(out_.blocks.capacity()) * sizeof(Block);
        if (footprint > limits_.maxFootprint || out_.count > limits_.maxCount) TooLarge(out_);
    }
private:
    Result& out_;
    const Limits& limits_;
    uint64_t masks_ = 0;
};

// "12 345 678", как формат N0 в C#.
std::string Group(uint64_t value)
{
    std::string digits = std::to_string(value), out;
    for (size_t i = 0; i < digits.size(); ++i) {
        if (i > 0 && (digits.size() - i) % 3 == 0) out += ' ';
        out += digits[i];
    }
    return out;
}

// Порт CandidateBlock.Match: previous != nullptr — проверяются только его позиции.
// scratch — буфер на kMaxSlots позиций, переиспользуется между блоками.
bool Match(uintptr_t address, uintptr_t allocationBase, const uint8_t* data, size_t length, int32_t value,
           const Block* previous, std::vector<uint16_t>& scratch, Block& out)
{
    uint32_t slots = static_cast<uint32_t>(std::min<size_t>(length / kStep, kMaxSlots)), count = 0;
    auto test = [&](uint32_t i) {
        if (i >= slots) return false;   // позиции идут по возрастанию: дальше только непрочитанное
        int32_t v;
        memcpy(&v, data + static_cast<size_t>(i) * kStep, sizeof(v));
        if (v == value) scratch[count++] = static_cast<uint16_t>(i);
        return true;
    };
    if (previous) {
        ForEachSlot(*previous, test);
    } else {
        for (uint32_t i = 0; i < slots; ++i) test(i);
    }
    if (count == 0) return false;
    out.address = address;
    out.allocationBase = allocationBase;
    out.slots = slots;
    SetMask(out, scratch.data(), count);
    return true;
}

// Свежий снимок приватной кучи и зарегистрированных диапазонов: убирает совпадения в памяти,
// которую оверлей выделил уже во время прохода (рост вектора блоков, новые сегменты кучи).
void DropOwnMemory(Result& result, std::vector<uint16_t>& scratch)
{
    mem::Exclusions fresh = mem::WithCurrentThreadStack(mem::CollectExclusions(nullptr));
    uint64_t total = 0;
    for (Block& block : result.blocks) {
        uintptr_t end = block.address + static_cast<uintptr_t>(block.slots) * kStep;
        if (fresh.Overlaps(block.address, end)) {
            uint32_t count = 0;
            ForEachSlot(block, [&](uint32_t i) {
                uintptr_t at = block.address + static_cast<uintptr_t>(i) * kStep;
                if (!fresh.Overlaps(at, at + kStep)) scratch[count++] = static_cast<uint16_t>(i);
                return true;
            });
            SetMask(block, scratch.data(), count);   // совпадений меньше или столько же: маска не растёт
        }
        total += block.count;
    }
    std::erase_if(result.blocks, [](const Block& b) { return b.count == 0; });
    result.count = total;
}

class Reporter {
public:
    explicit Reporter(const Progress& progress) : progress_(progress), start_(GetTickCount64()) {}
    bool Due()
    {
        ULONGLONG elapsed = GetTickCount64() - start_;
        if (elapsed - last_ <= kReportMs) return false;
        last_ = elapsed;
        return true;
    }
    void Send(const std::string& text) const { if (progress_) progress_(text); }
private:
    const Progress& progress_;
    ULONGLONG start_, last_ = 0;
};
} // namespace

bool Block::Contains(uint32_t slot) const
{
    if (slot >= slots) return false;
    if (!offsets.empty()) return std::binary_search(offsets.begin(), offsets.end(), static_cast<uint16_t>(slot));
    if (!bits.empty()) return ((bits[slot >> 6] >> (slot & 63)) & 1) != 0;
    return true;
}

size_t Block::Footprint() const
{
    return sizeof(Block) + bits.capacity() * sizeof(uint64_t) + offsets.capacity() * sizeof(uint16_t);
}

bool First(int32_t value, const mem::Exclusions& exclusions, Result& out, const std::atomic<bool>& cancel, const Progress& progress,
           const Limits& limits)
{
    out = Result{};
    out.value = value;
    const mem::Exclusions ex = mem::WithCurrentThreadStack(exclusions);
    const auto& ranges = ex.ranges;
    std::vector<uint8_t> buffer(kChunk);
    std::vector<uint16_t> scratch(kMaxSlots);
    Reporter reporter(progress);
    Budget budget(out, limits);

    uintptr_t address = 0;
    MEMORY_BASIC_INFORMATION info{};
    while (VirtualQuery(reinterpret_cast<LPCVOID>(address), &info, sizeof(info)) != 0) {
        if (cancel.load(std::memory_order_relaxed)) return false;
        uintptr_t base = reinterpret_cast<uintptr_t>(info.BaseAddress), end = base + info.RegionSize;
        if (end <= address) break;
        if (mem::IsScannable(info)) {
            uintptr_t allocationBase = reinterpret_cast<uintptr_t>(info.AllocationBase);
            for (uintptr_t at = base; at < end;) {
                if (cancel.load(std::memory_order_relaxed)) return false;
                if (out.bytesRead + out.bytesSkipped > kMaxBytes || out.blocks.size() > kMaxBlocks) TooLarge(out);
                // Первое исключение, заканчивающееся после at; если оно задевает позицию at — перепрыгиваем.
                auto next = std::lower_bound(ranges.begin(), ranges.end(), at, [](const Range& r, uintptr_t v) { return r.second <= v; });
                if (next != ranges.end() && next->first < at + kStep) {
                    uintptr_t resume = std::min(AlignUp(next->second, kStep), end);
                    out.bytesSkipped += resume - at;
                    at = resume;
                    continue;
                }
                uintptr_t stop = std::min(end, at + kChunk);
                if (next != ranges.end()) stop = std::min(stop, AlignDown(next->first, kStep));
                size_t wanted = stop - at, got = mem::SafeRead(at, buffer.data(), wanted);
                if (got > 0) {
                    Block block;
                    if (Match(at, allocationBase, buffer.data(), got, value, nullptr, scratch, block)) budget.Add(std::move(block));
                    out.bytesRead += got;
                }
                // Страница сменила защиту посреди прохода: продолжаем со следующей страницы, а не региона.
                size_t advance = got == wanted ? wanted : std::min(wanted, static_cast<size_t>(AlignDown(at + got, kPage) + kPage - at));
                out.bytesSkipped += advance - got;
                at += advance;
                if (reporter.Due())
                    reporter.Send("Прочитано " + Group(out.bytesRead / 1048576) + " МБ · совпадений " + Group(out.count));
            }
        }
        address = end;
    }
    if (out.bytesRead == 0) {
        out = Result{};
        throw std::runtime_error("Не удалось прочитать память игры. Поддержка этой сборки не подтверждена.");
    }
    DropOwnMemory(out, scratch);
    return true;
}

bool Refine(const Result& prior, int32_t value, Result& out, const std::atomic<bool>& cancel, const Progress& progress,
            const Limits& limits)
{
    out = Result{};
    out.value = value;
    out.changes = prior.changes + (prior.value == value ? 0 : 1);
    std::vector<uint8_t> buffer(kChunk);
    std::vector<uint16_t> scratch(kMaxSlots);
    Reporter reporter(progress);
    Budget budget(out, limits);
    size_t done = 0;
    for (const Block& old : prior.blocks) {
        if (cancel.load(std::memory_order_relaxed)) return false;
        size_t wanted = std::min(static_cast<size_t>(old.slots) * kStep, kChunk), got = 0;
        MEMORY_BASIC_INFORMATION info{};
        if (VirtualQuery(reinterpret_cast<LPCVOID>(old.address), &info, sizeof(info)) != 0 && mem::IsScannable(info) &&
            reinterpret_cast<uintptr_t>(info.AllocationBase) == old.allocationBase)
            got = mem::SafeRead(old.address, buffer.data(), wanted);
        if (got > 0) {
            Block block;
            if (Match(old.address, old.allocationBase, buffer.data(), got, value, &old, scratch, block)) budget.Add(std::move(block));
        }
        out.bytesRead += got;
        out.bytesSkipped += wanted - got;
        ++done;
        if (reporter.Due())
            reporter.Send("Проверено " + Group(done) + " / " + Group(prior.blocks.size()) + " областей · осталось " + Group(out.count));
    }
    DropOwnMemory(out, scratch);
    return true;
}

std::vector<Candidate> List(const Result& result, size_t limit)
{
    std::vector<Candidate> out;
    for (const Block& block : result.blocks) {
        if (out.size() >= limit) break;
        ForEachSlot(block, [&](uint32_t i) {
            if (out.size() >= limit) return false;
            out.push_back({block.address + static_cast<uintptr_t>(i) * kStep, block.allocationBase});
            return true;
        });
    }
    return out;
}

} // namespace fc::scan
