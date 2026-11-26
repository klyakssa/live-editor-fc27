#include "memory.h"

#include <algorithm>
#include <atomic>
#include <cstring>

namespace fc::mem {
namespace {
using Range = std::pair<uintptr_t, uintptr_t>;

constexpr uintptr_t kPage = 4096;

std::atomic<HANDLE> g_heap{nullptr};
SRWLOCK g_lock = SRWLOCK_INIT;
// Зарегистрированное исключение. threadId != 0 — стек потока: запись живёт, пока жив поток
// (сверяется и время создания, чтобы повторно выданный id не продлил чужую запись).
struct Registered {
    Range range;
    DWORD threadId = 0;
    ULONGLONG threadCreated = 0;
};
std::vector<Registered> g_registered;   // под g_lock

// Функции с __try не должны содержать C++-объектов с деструкторами (C2712).
bool CopyGuarded(void* destination, const void* source, size_t n)
{
    __try {
        memcpy(destination, source, n);
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

bool CompareExchangeGuarded(volatile LONG* target, LONG expected, LONG replacement, LONG& previous)
{
    __try {
        previous = InterlockedCompareExchange(target, replacement, expected);
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

void Normalize(std::vector<Range>& ranges)
{
    std::erase_if(ranges, [](const Range& r) { return r.first >= r.second; });
    std::sort(ranges.begin(), ranges.end());
    size_t out = 0;
    for (const Range& r : ranges) {
        if (out > 0 && r.first <= ranges[out - 1].second)
            ranges[out - 1].second = std::max(ranges[out - 1].second, r.second);
        else
            ranges[out++] = r;
    }
    ranges.resize(out);
}

// Регионы и занятые блоки приватной кучи. Во время HeapWalk куча заблокирована и аллоцировать
// из неё нельзя, поэтому пишем только в заранее зарезервированный вектор; не хватило — повтор.
void AppendPrivateHeap(std::vector<Range>& out)
{
    HANDLE heap = PrivateHeap();
    if (!heap) return;
    std::vector<Range> found;
    found.reserve(1024);
    for (;;) {
        bool full = false;
        if (!HeapLock(heap)) return;
        PROCESS_HEAP_ENTRY entry{};
        while (HeapWalk(heap, &entry)) {
            if (found.size() == found.capacity()) { full = true; break; }
            uintptr_t data = reinterpret_cast<uintptr_t>(entry.lpData);
            if (entry.wFlags & PROCESS_HEAP_REGION) {
                uintptr_t begin = std::min(data, reinterpret_cast<uintptr_t>(entry.Region.lpFirstBlock));
                uintptr_t end = std::max(data + entry.Region.dwCommittedSize + entry.Region.dwUnCommittedSize,
                                         reinterpret_cast<uintptr_t>(entry.Region.lpLastBlock));
                found.emplace_back(begin, end);
            } else if (entry.wFlags & PROCESS_HEAP_ENTRY_BUSY) {
                found.emplace_back(data, data + entry.cbData);   // в т.ч. крупные блоки на VirtualAlloc
            }
        }
        HeapUnlock(heap);
        if (!full) break;
        size_t capacity = found.capacity() * 2;
        found.clear();
        found.reserve(capacity);
    }
    out.insert(out.end(), found.begin(), found.end());
}

ULONGLONG ThreadCreationTime(HANDLE thread)
{
    FILETIME created{}, exited{}, kernel{}, user{};
    if (!GetThreadTimes(thread, &created, &exited, &kernel, &user)) return 0;
    return (static_cast<ULONGLONG>(created.dwHighDateTime) << 32) | created.dwLowDateTime;
}

// Поток с этим id ещё работает и это тот же поток (время создания совпадает).
bool ThreadAlive(DWORD threadId, ULONGLONG created)
{
    HANDLE thread = OpenThread(THREAD_QUERY_LIMITED_INFORMATION, FALSE, threadId);
    if (!thread) return false;
    DWORD code = 0;
    bool alive = GetExitCodeThread(thread, &code) && code == STILL_ACTIVE && ThreadCreationTime(thread) == created;
    CloseHandle(thread);
    return alive;
}

void Register(Range range, DWORD threadId, ULONGLONG created)
{
    AcquireSRWLockExclusive(&g_lock);
    auto it = std::find_if(g_registered.begin(), g_registered.end(), [&](const Registered& r) { return r.range == range; });
    if (it == g_registered.end()) g_registered.push_back({range, threadId, created});
    else if (it->threadId != 0) { it->threadId = threadId; it->threadCreated = created; }   // постоянная запись остаётся постоянной
    ReleaseSRWLockExclusive(&g_lock);
}
} // namespace

bool IsScannable(const MEMORY_BASIC_INFORMATION& info)
{
    DWORD base = info.Protect & 0xFF;
    return info.State == MEM_COMMIT && (info.Protect & (PAGE_GUARD | PAGE_NOCACHE | PAGE_WRITECOMBINE)) == 0 &&
           (base == PAGE_READWRITE || base == PAGE_WRITECOPY);
}

size_t SafeRead(uintptr_t address, void* out, size_t n)
{
    auto* destination = static_cast<uint8_t*>(out);
    size_t done = 0;
    while (done < n) {
        uintptr_t at = address + done;
        size_t piece = std::min(n - done, static_cast<size_t>(kPage - (at % kPage)));
        if (!CopyGuarded(destination + done, reinterpret_cast<const void*>(at), piece)) break;
        done += piece;
    }
    return done;
}

bool SafeReadInt32(uintptr_t address, int32_t& value)
{
    return SafeRead(address, &value, sizeof(value)) == sizeof(value);
}

bool ReadInt32Checked(uintptr_t address, uintptr_t expectedAllocationBase, int32_t& value)
{
    if (address % 4 != 0) return false;
    MEMORY_BASIC_INFORMATION info{};
    if (VirtualQuery(reinterpret_cast<LPCVOID>(address), &info, sizeof(info)) == 0 || !IsScannable(info)) return false;
    if (reinterpret_cast<uintptr_t>(info.AllocationBase) != expectedAllocationBase) return false;
    if (address + sizeof(int32_t) > reinterpret_cast<uintptr_t>(info.BaseAddress) + info.RegionSize) return false;
    int32_t read = 0;
    if (!CopyGuarded(&read, reinterpret_cast<const void*>(address), sizeof(read))) return false;
    value = read;
    return true;
}

const char* ToString(WriteResult result)
{
    switch (result) {
    case WriteResult::Ok: return "OK";
    case WriteResult::NotWritable: return "NOT_WRITABLE";
    case WriteResult::MovedAllocation: return "MOVED_ALLOCATION";
    case WriteResult::ValueChanged: return "VALUE_CHANGED";
    case WriteResult::ReadbackMismatch: return "READBACK_MISMATCH";
    case WriteResult::Fault: return "FAULT";
    case WriteResult::Misaligned: return "MISALIGNED";
    }
    return "UNKNOWN";
}

const char* Describe(WriteResult result)
{
    switch (result) {
    case WriteResult::Ok: return "Значение записано и подтверждено перечитыванием.";
    case WriteResult::NotWritable: return "Область памяти изменилась или недоступна для записи. Повторите поиск.";
    case WriteResult::MovedAllocation: return "Область памяти изменилась. Повторите поиск.";
    case WriteResult::ValueChanged: return "Число в игре изменилось. Введите актуальное число и выполните отсев заново.";
    case WriteResult::ReadbackMismatch: return "Игра сразу изменила значение. Результат не подтверждён; не сохраняйте карьеру до проверки.";
    case WriteResult::Fault: return "Запись не выполнена: ошибка доступа к памяти. Повторите поиск.";
    case WriteResult::Misaligned: return "Некорректный адрес (не кратен 4). Повторите поиск.";
    }
    return "Неизвестный результат записи.";
}

WriteResult GuardedWriteInt32(uintptr_t address, uintptr_t expectedAllocationBase, int32_t expected, int32_t replacement)
{
    if (address % 4 != 0) return WriteResult::Misaligned;
    MEMORY_BASIC_INFORMATION info{};
    if (VirtualQuery(reinterpret_cast<LPCVOID>(address), &info, sizeof(info)) == 0 || !IsScannable(info))
        return WriteResult::NotWritable;
    if (reinterpret_cast<uintptr_t>(info.AllocationBase) != expectedAllocationBase) return WriteResult::MovedAllocation;
    if (address + sizeof(int32_t) > reinterpret_cast<uintptr_t>(info.BaseAddress) + info.RegionSize)
        return WriteResult::NotWritable;

    LONG previous = 0;
    if (!CompareExchangeGuarded(reinterpret_cast<volatile LONG*>(address), expected, replacement, previous))
        return WriteResult::Fault;
    if (previous != expected) return WriteResult::ValueChanged;

    int32_t check = 0;
    if (!SafeReadInt32(address, check) || check != replacement) return WriteResult::ReadbackMismatch;
    return WriteResult::Ok;
}

HANDLE PrivateHeap()
{
    HANDLE heap = g_heap.load(std::memory_order_acquire);
    if (heap) return heap;
    HANDLE created = HeapCreate(0, 0, 0);
    if (!created) return nullptr;
    HANDLE expected = nullptr;
    if (!g_heap.compare_exchange_strong(expected, created, std::memory_order_acq_rel)) {
        HeapDestroy(created);   // другой поток успел первым
        return expected;
    }
    return created;
}

void* PrivateAlloc(size_t size)
{
    HANDLE heap = PrivateHeap();
    return heap ? HeapAlloc(heap, 0, size ? size : 1) : nullptr;
}

void PrivateFree(void* p)
{
    if (p) HeapFree(PrivateHeap(), 0, p);
}

void AddExclusion(uintptr_t begin, uintptr_t end)
{
    if (begin >= end) return;
    Register({begin, end}, 0, 0);
}

void ExcludeCurrentThreadStack()
{
    ULONG_PTR low = 0, high = 0;
    GetCurrentThreadStackLimits(&low, &high);
    if (low >= high) return;
    Register({low, high}, GetCurrentThreadId(), ThreadCreationTime(GetCurrentThread()));
}

bool Exclusions::Overlaps(uintptr_t begin, uintptr_t end) const
{
    if (begin >= end) return false;
    // Первый диапазон, который заканчивается после begin (концы тоже отсортированы).
    auto it = std::lower_bound(ranges.begin(), ranges.end(), begin, [](const Range& r, uintptr_t v) { return r.second <= v; });
    return it != ranges.end() && it->first < end;
}

uintptr_t Exclusions::SkipFrom(uintptr_t at, uintptr_t end) const
{
    if (at >= end) return at;
    auto it = std::lower_bound(ranges.begin(), ranges.end(), at, [](const Range& r, uintptr_t v) { return r.second <= v; });
    if (it != ranges.end() && it->first <= at) at = it->second;   // соседние диапазоны слиты, второй прыжок не нужен
    return std::min(at, end);
}

Exclusions CollectExclusions(HMODULE selfModule)
{
    Exclusions result;
    AppendPrivateHeap(result.ranges);
    if (selfModule) {
        auto base = reinterpret_cast<uintptr_t>(selfModule);
        auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(base);
        if (dos->e_magic == IMAGE_DOS_SIGNATURE) {
            auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS*>(base + dos->e_lfanew);
            if (nt->Signature == IMAGE_NT_SIGNATURE) result.ranges.emplace_back(base, base + nt->OptionalHeader.SizeOfImage);
        }
    }
    AcquireSRWLockExclusive(&g_lock);
    std::erase_if(g_registered, [](const Registered& r) { return r.threadId != 0 && !ThreadAlive(r.threadId, r.threadCreated); });
    for (const Registered& r : g_registered) result.ranges.push_back(r.range);
    ReleaseSRWLockExclusive(&g_lock);
    Normalize(result.ranges);
    return result;
}

Exclusions WithCurrentThreadStack(Exclusions exclusions)
{
    ULONG_PTR low = 0, high = 0;
    GetCurrentThreadStackLimits(&low, &high);
    exclusions.ranges.emplace_back(low, high);
    Normalize(exclusions.ranges);
    return exclusions;
}

} // namespace fc::mem
