// Тесты ядра: память, поиск, исключения, резервные копии, версия. Код возврата = число провалов.
#include "../src/core/backup.h"
#include "../src/core/coachfavor.h"
#include "../src/core/memory.h"
#include "../src/core/scanner.h"
#include "../src/core/skillpoints.h"
#include "../src/overlay/settings.h"

#include <bcrypt.h>

#include <algorithm>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <functional>
#include <set>
#include <string>

using namespace fc;

namespace {

int g_pass = 0, g_fail = 0;

void Check(const char* name, bool ok, const std::string& details = "")
{
    if (ok) {
        ++g_pass;
        printf("PASS %s\n", name);
    } else {
        ++g_fail;
        printf("FAIL %s: %s\n", name, details.c_str());
    }
}

std::string Hex(uintptr_t v)
{
    char text[32];
    snprintf(text, sizeof(text), "0x%llx", static_cast<unsigned long long>(v));
    return text;
}

int32_t RandomInt()
{
    uint32_t v = 0;
    BCryptGenRandom(nullptr, reinterpret_cast<PUCHAR>(&v), sizeof(v), BCRYPT_USE_SYSTEM_PREFERRED_RNG);
    // Системный генератор держит выданные байты в своём буфере в памяти процесса: без XOR значение иногда
    // совпадало с этой копией, и поиск находил лишнее совпадение. После XOR буфер его не содержит.
    v ^= 0xA5C3E1F7u;
    return static_cast<int32_t>((v & 0x3FFFFFFF) | 0x10000000);   // ненулевое, "редкое" значение
}

constexpr size_t kPage = 4096;

uint8_t* Alloc(size_t size, DWORD type = MEM_RESERVE | MEM_COMMIT, DWORD protect = PAGE_READWRITE)
{
    return static_cast<uint8_t*>(VirtualAlloc(nullptr, size, type, protect));
}

uintptr_t U(const void* p) { return reinterpret_cast<uintptr_t>(p); }

// ------------------------------------------------------------------------------------------------
void TestIsScannable()
{
    auto make = [](DWORD state, DWORD protect) {
        MEMORY_BASIC_INFORMATION info{};
        info.State = state;
        info.Protect = protect;
        return info;
    };
    struct Row { DWORD state, protect; bool expected; const char* label; };
    const Row rows[] = {
        {MEM_COMMIT, PAGE_READWRITE, true, "commit RW"},
        {MEM_COMMIT, PAGE_WRITECOPY, true, "commit WC"},
        {MEM_COMMIT, PAGE_READWRITE | PAGE_NOCACHE, false, "commit RW|NOCACHE"},
        {MEM_COMMIT, PAGE_READWRITE | PAGE_WRITECOMBINE, false, "commit RW|WRITECOMBINE"},
        {MEM_COMMIT, PAGE_WRITECOPY | PAGE_WRITECOMBINE, false, "commit WC|WRITECOMBINE"},
        {MEM_COMMIT, PAGE_WRITECOPY | PAGE_NOCACHE, false, "commit WC|NOCACHE"},
        {MEM_COMMIT, PAGE_READWRITE | PAGE_GUARD, false, "commit RW|GUARD"},
        {MEM_COMMIT, PAGE_READONLY, false, "commit RO"},
        {MEM_COMMIT, PAGE_EXECUTE_READWRITE, false, "commit XRW"},
        {MEM_COMMIT, PAGE_NOACCESS, false, "commit NOACCESS"},
        {MEM_RESERVE, PAGE_READWRITE, false, "reserve RW"},
        {MEM_FREE, PAGE_READWRITE, false, "free RW"},
    };
    bool all = true;
    std::string details;
    for (const Row& row : rows) {
        if (mem::IsScannable(make(row.state, row.protect)) != row.expected) {
            all = false;
            details += std::string(row.label) + "; ";
        }
    }
    Check("IsScannable truth table", all, details);
}

void TestSafeRead()
{
    uint8_t* p = Alloc(3 * kPage);
    for (size_t i = 0; i < 3 * kPage; ++i) p[i] = static_cast<uint8_t>(i * 7);
    std::vector<uint8_t> out(3 * kPage);
    size_t got = mem::SafeRead(U(p), out.data(), out.size());
    Check("SafeRead valid range", got == out.size() && memcmp(out.data(), p, out.size()) == 0, "got " + std::to_string(got));

    uint8_t* reserved = Alloc(2 * kPage, MEM_RESERVE, PAGE_NOACCESS);
    Check("SafeRead reserved/uncommitted -> 0", mem::SafeRead(U(reserved), out.data(), 16) == 0);
    int32_t v = 0;
    Check("SafeReadInt32 reserved -> false", !mem::SafeReadInt32(U(reserved), v));

    DWORD old = 0;
    VirtualProtect(p + kPage, kPage, PAGE_NOACCESS, &old);
    got = mem::SafeRead(U(p) + 100, out.data(), 8000);
    Check("SafeRead into PAGE_NOACCESS -> prefix", got == kPage - 100, "got " + std::to_string(got));

    uint8_t* q = Alloc(2 * kPage);
    memset(q, 0x5A, 2 * kPage);
    VirtualFree(q + kPage, kPage, MEM_DECOMMIT);
    got = mem::SafeRead(U(q), out.data(), 2 * kPage);
    Check("SafeRead into decommitted page -> prefix", got == kPage && out[kPage - 1] == 0x5A, "got " + std::to_string(got));
    Check("SafeReadInt32 valid", mem::SafeReadInt32(U(q) + 8, v) && v == 0x5A5A5A5A);

    VirtualFree(p, 0, MEM_RELEASE);
    VirtualFree(reserved, 0, MEM_RELEASE);
    VirtualFree(q, 0, MEM_RELEASE);
}

void TestGuardedWrite()
{
    uint8_t* p = Alloc(kPage);
    auto* value = reinterpret_cast<int32_t*>(p + 8);
    *value = 111;
    uintptr_t base = U(p);
    using mem::WriteResult;

    WriteResult r = mem::GuardedWriteInt32(U(value), base, 111, 222);
    Check("GuardedWrite Ok + readback", r == WriteResult::Ok && *value == 222, mem::ToString(r));
    r = mem::GuardedWriteInt32(U(value), base, 111, 333);
    Check("GuardedWrite ValueChanged, nothing written", r == WriteResult::ValueChanged && *value == 222, mem::ToString(r));
    r = mem::GuardedWriteInt32(U(value), base + 0x10000, 222, 444);
    Check("GuardedWrite MovedAllocation", r == WriteResult::MovedAllocation && *value == 222, mem::ToString(r));
    r = mem::GuardedWriteInt32(U(value) + 2, base, 222, 444);
    Check("GuardedWrite Misaligned", r == WriteResult::Misaligned && *value == 222, mem::ToString(r));
    r = mem::GuardedWriteInt32(U(p) + kPage - 4, base, 0, 5);
    Check("GuardedWrite last slot of region", r == WriteResult::Ok, mem::ToString(r));

    DWORD old = 0;
    VirtualProtect(p, kPage, PAGE_READONLY, &old);
    r = mem::GuardedWriteInt32(U(value), base, 222, 444);
    Check("GuardedWrite NotWritable (PAGE_READONLY)", r == WriteResult::NotWritable && *value == 222, mem::ToString(r));
    VirtualFree(p, 0, MEM_RELEASE);
    r = mem::GuardedWriteInt32(U(value), base, 222, 444);
    Check("GuardedWrite NotWritable (released)", r == WriteResult::NotWritable, mem::ToString(r));

    bool described = true;
    for (int i = 0; i <= static_cast<int>(WriteResult::Misaligned); ++i) {
        auto w = static_cast<WriteResult>(i);
        described = described && strlen(mem::Describe(w)) > 10 && strcmp(mem::ToString(w), "UNKNOWN") != 0;
    }
    Check("WriteResult ToString/Describe", described);
}

void TestReadChecked()
{
    uint8_t* p = Alloc(kPage);
    auto* slot = reinterpret_cast<int32_t*>(p + 8);
    *slot = 12345;
    *reinterpret_cast<int32_t*>(p + kPage - 4) = 777;
    uintptr_t base = U(p);
    int32_t v = -1;
    Check("ReadChecked ok", mem::ReadInt32Checked(U(slot), base, v) && v == 12345, std::to_string(v));
    v = -1;
    Check("ReadChecked last slot of region", mem::ReadInt32Checked(U(p) + kPage - 4, base, v) && v == 777, std::to_string(v));
    v = -1;
    Check("ReadChecked misaligned -> false, value kept", !mem::ReadInt32Checked(U(slot) + 2, base, v) && v == -1);
    Check("ReadChecked other AllocationBase -> false", !mem::ReadInt32Checked(U(slot), base + 0x10000, v) && v == -1);
    Check("ReadChecked null -> false", !mem::ReadInt32Checked(0, 0, v) && v == -1);

    DWORD old = 0;
    VirtualProtect(p, kPage, PAGE_READONLY, &old);
    Check("ReadChecked PAGE_READONLY -> false", !mem::ReadInt32Checked(U(slot), base, v) && v == -1);
    VirtualProtect(p, kPage, PAGE_READWRITE | PAGE_GUARD, &old);
    Check("ReadChecked PAGE_GUARD -> false", !mem::ReadInt32Checked(U(slot), base, v) && v == -1);
    MEMORY_BASIC_INFORMATION info{};
    VirtualQuery(p, &info, sizeof(info));
    Check("ReadChecked does not trip PAGE_GUARD", (info.Protect & PAGE_GUARD) != 0);
    VirtualProtect(p, kPage, PAGE_READWRITE, &old);
    VirtualFree(p, 0, MEM_RELEASE);
    Check("ReadChecked released -> false", !mem::ReadInt32Checked(U(slot), base, v) && v == -1);

    uint8_t* wc = Alloc(kPage, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE | PAGE_WRITECOMBINE);
    if (wc) {
        *reinterpret_cast<int32_t*>(wc) = 5;
        Check("ReadChecked PAGE_WRITECOMBINE -> false", !mem::ReadInt32Checked(U(wc), U(wc), v) && v == -1);
        VirtualFree(wc, 0, MEM_RELEASE);
    } else {
        Check("ReadChecked PAGE_WRITECOMBINE alloc", false, "VirtualAlloc failed " + std::to_string(GetLastError()));
    }
}

// ------------------------------------------------------------------------------------------------
void TestExclusions()
{
    mem::Exclusions ex;
    ex.ranges = {{100, 200}, {300, 400}};
    Check("Overlaps before", !ex.Overlaps(50, 100));
    Check("Overlaps touches begin", ex.Overlaps(50, 101));
    Check("Overlaps spans gap", ex.Overlaps(199, 301));
    Check("Overlaps gap only", !ex.Overlaps(200, 300));
    Check("Overlaps after", !ex.Overlaps(400, 500));
    Check("Overlaps empty", !ex.Overlaps(150, 150));
    Check("Overlaps inside", ex.Overlaps(120, 130));
    Check("SkipFrom outside", ex.SkipFrom(50, 1000) == 50);
    Check("SkipFrom at begin", ex.SkipFrom(100, 1000) == 200);
    Check("SkipFrom inside capped", ex.SkipFrom(150, 180) == 180);
    Check("SkipFrom last byte", ex.SkipFrom(399, 1000) == 400);
    Check("SkipFrom at end of range", ex.SkipFrom(200, 1000) == 200);
    Check("SkipFrom at >= end", ex.SkipFrom(500, 400) == 500);
    mem::Exclusions none;
    Check("Empty exclusions", !none.Overlaps(0, ~uintptr_t{0}) && none.SkipFrom(5, 10) == 5);

    // Зарегистрированные диапазоны сливаются и не дублируются (низкие адреса никогда не отображены).
    mem::AddExclusion(0x1000, 0x2000);
    mem::AddExclusion(0x1800, 0x2800);
    mem::AddExclusion(0x1000, 0x2000);
    mem::AddExclusion(0x2800, 0x3000);   // смежный
    mem::ExcludeCurrentThreadStack();
    mem::ExcludeCurrentThreadStack();
    int local = 0;

    auto* small = new char[100];
    auto* big = new char[8u << 20];   // крупный блок: куча выделяет его через VirtualAlloc
    mem::Exclusions all = mem::CollectExclusions(GetModuleHandleW(nullptr));
    bool sorted = true;
    for (size_t i = 0; i < all.ranges.size(); ++i) {
        sorted = sorted && all.ranges[i].first < all.ranges[i].second;
        if (i > 0) sorted = sorted && all.ranges[i - 1].second < all.ranges[i].first;
    }
    Check("CollectExclusions sorted, merged", sorted);
    Check("Registered ranges merged", all.SkipFrom(0x1000, 0x10000) == 0x3000 && !all.Overlaps(0x3000, 0x4000));
    Check("Thread stack excluded", all.Overlaps(U(&local), U(&local) + 4));
    Check("Private heap small block excluded", all.SkipFrom(U(small), U(small) + 100) == U(small) + 100);
    Check("Private heap large block excluded", all.SkipFrom(U(big), U(big) + (8u << 20)) == U(big) + (8u << 20));
    Check("Private heap base excluded", all.Overlaps(U(mem::PrivateHeap()), U(mem::PrivateHeap()) + 16));
    auto module = U(GetModuleHandleW(nullptr));
    Check("Self module image excluded", all.Overlaps(module, module + 1) && all.Overlaps(U(&g_pass), U(&g_pass) + 4));
    mem::Exclusions noModule = mem::CollectExclusions(nullptr);
    Check("No module when selfModule == null", !noModule.Overlaps(module, module + 1));
    delete[] small;
    delete[] big;

    void* aligned = ::operator new[](16, std::align_val_t{256});
    Check("Aligned new 256", U(aligned) % 256 == 0);
    ::operator delete[](aligned, std::align_val_t{256});
    bool threw = false;
    try {
        void* huge = ::operator new(~size_t{0} - 64);
        ::operator delete(huge);
    } catch (const std::bad_alloc&) {
        threw = true;
    }
    Check("operator new throws bad_alloc", threw);
    Check("nothrow new returns nullptr", ::operator new(~size_t{0} - 64, std::nothrow) == nullptr);
}

struct StackThread {
    ULONG_PTR low = 0, high = 0;
    HANDLE registered = nullptr, release = nullptr, thread = nullptr;
};

DWORD WINAPI StackThreadMain(void* param)
{
    auto* t = static_cast<StackThread*>(param);
    GetCurrentThreadStackLimits(&t->low, &t->high);
    mem::ExcludeCurrentThreadStack();
    SetEvent(t->registered);
    WaitForSingleObject(t->release, INFINITE);
    return 0;
}

// Стек свободен (никто не занял диапазон заново) — только тогда отсутствие исключения что-то доказывает.
bool RangeFree(ULONG_PTR low)
{
    MEMORY_BASIC_INFORMATION info{};
    return VirtualQuery(reinterpret_cast<LPCVOID>(low), &info, sizeof(info)) != 0 && info.State == MEM_FREE;
}

void TestThreadStackExclusion()
{
    StackThread a, b;
    for (StackThread* t : {&a, &b}) {
        t->registered = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        t->release = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        t->thread = CreateThread(nullptr, 256 * 1024, StackThreadMain, t, STACK_SIZE_PARAM_IS_A_RESERVATION, nullptr);
        WaitForSingleObject(t->registered, 10000);
    }
    mem::Exclusions alive = mem::CollectExclusions(nullptr);
    Check("Live thread stacks excluded", a.low < a.high && b.low < b.high && alive.Overlaps(a.low, a.high) && alive.Overlaps(b.low, b.high));

    for (StackThread* t : {&a, &b}) {
        SetEvent(t->release);
        WaitForSingleObject(t->thread, 10000);
    }
    CloseHandle(b.thread);   // объект потока b уничтожен: OpenThread по его id не откроется
    b.thread = nullptr;
    mem::Exclusions dead = mem::CollectExclusions(nullptr);
    bool aFree = RangeFree(a.low), bFree = RangeFree(b.low);
    Check("Exited thread stack dropped (handle still open)", !aFree || !dead.Overlaps(a.low, a.high), Hex(a.low));
    Check("Exited thread stack dropped (OpenThread fails)", !bFree || !dead.Overlaps(b.low, b.high), Hex(b.low));
    if (!aFree || !bFree) printf("     (stack range reused, check weakened)\n");
    int local = 0;
    Check("Main thread stack still excluded", dead.Overlaps(U(&local), U(&local) + 4));

    mem::Exclusions plus = mem::WithCurrentThreadStack(mem::CollectExclusions(nullptr));
    Check("WithCurrentThreadStack adds own stack", plus.Overlaps(U(&local), U(&local) + 4));
    CloseHandle(a.thread);
    for (StackThread* t : {&a, &b}) {
        CloseHandle(t->registered);
        CloseHandle(t->release);
    }
}

// ------------------------------------------------------------------------------------------------
std::set<uintptr_t> Addresses(const scan::Result& r)
{
    std::set<uintptr_t> out;
    for (const scan::Candidate& c : scan::List(r, 100000)) out.insert(c.address);
    return out;
}

std::string Diff(const std::set<uintptr_t>& got, const std::set<uintptr_t>& want)
{
    std::string text;
    for (uintptr_t a : got) if (!want.count(a)) text += "extra " + Hex(a) + "; ";
    for (uintptr_t a : want) if (!got.count(a)) text += "missing " + Hex(a) + "; ";
    return text;
}

void TestScanner()
{
    const int32_t magic = RandomInt();
    int32_t magic2 = RandomInt(), other = RandomInt();
    while (magic2 == magic) magic2 = RandomInt();
    while (other == magic || other == magic2) other = RandomInt();

    constexpr size_t kBuf = 256 * 1024, kInts = kBuf / 4;
    auto* b0 = reinterpret_cast<int32_t*>(Alloc(kBuf));
    auto* b1 = reinterpret_cast<int32_t*>(Alloc(kBuf));
    auto* b2 = reinterpret_cast<int32_t*>(Alloc(kBuf));
    auto* b3 = reinterpret_cast<int32_t*>(Alloc(65536));   // зарегистрированное исключение
    int32_t* spots[] = {&b0[0], &b0[16383], &b0[16384], &b1[100], &b2[kInts - 1]};
    for (int32_t* s : spots) *s = magic;
    b3[10] = magic;
    mem::AddExclusion(U(b3), U(b3) + 65536);
    int* onHeap = new int(magic);
    volatile int32_t onStack = magic;
    auto* wc = reinterpret_cast<int32_t*>(Alloc(65536, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE | PAGE_WRITECOMBINE));
    auto* nc = reinterpret_cast<int32_t*>(Alloc(65536, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE | PAGE_NOCACHE));
    Check("WRITECOMBINE/NOCACHE alloc", wc && nc, std::to_string(GetLastError()));
    if (wc) wc[3] = magic;
    if (nc) nc[3] = magic;

    std::set<uintptr_t> want;
    for (int32_t* s : spots) want.insert(U(s));

    std::atomic<bool> cancel{false};
    int reports = 0;
    scan::Progress progress = [&reports](const std::string&) { ++reports; };
    mem::Exclusions ex = mem::CollectExclusions(GetModuleHandleW(nullptr));
    scan::Result first;
    bool ok = false;
    std::string error;
    try {
        ok = scan::First(magic, ex, first, cancel, progress);
    } catch (const std::exception& e) {
        error = e.what();
    }
    std::set<uintptr_t> got = Addresses(first);
    Check("First completes", ok, error);
    Check("First finds exactly the planted values", got == want, Diff(got, want));
    Check("First count/value", first.count == want.size() && first.value == magic && first.bytesRead > 0,
          "count " + std::to_string(first.count));
    Check("First skips private heap (new int)", !got.count(U(onHeap)));
    Check("First skips own stack", !got.count(U(const_cast<int32_t*>(&onStack))));
    Check("First skips registered exclusion", !got.count(U(&b3[10])));
    Check("First skips WRITECOMBINE/NOCACHE", !got.count(U(wc) + 12) && !got.count(U(nc) + 12));
    std::vector<scan::Candidate> listed = scan::List(first, 1000);
    bool bases = !listed.empty();
    for (const scan::Candidate& c : listed) {
        uintptr_t expected = c.address >= U(b2) && c.address < U(b2) + kBuf ? U(b2) : c.address >= U(b1) && c.address < U(b1) + kBuf ? U(b1) : U(b0);
        bases = bases && c.allocationBase == expected;
    }
    Check("Candidates carry AllocationBase", bases);
    Check("List limit", scan::List(first, 2).size() == 2 && scan::List(first, 0).empty());
    bool partial = false;
    for (const scan::Block& b : first.blocks) partial = partial || (!b.offsets.empty() && b.bits.empty() && b.count < b.slots);
    Check("Sparse mask used for blocks with few hits", partial);

    // Отсев: часть значений изменилась.
    b0[0] = other;
    b2[kInts - 1] = other;
    scan::Result second;
    ok = scan::Refine(first, magic, second, cancel, progress);
    std::set<uintptr_t> want2 = {U(&b0[16383]), U(&b0[16384]), U(&b1[100])};
    got = Addresses(second);
    Check("Refine keeps exactly unchanged", ok && got == want2, Diff(got, want2));
    Check("Refine changes == 0 for same value", second.changes == 0 && second.count == 3);

    // Отсев по новому значению.
    b0[16383] = magic2;
    b1[100] = magic2;
    scan::Result third;
    ok = scan::Refine(second, magic2, third, cancel, progress);
    std::set<uintptr_t> want3 = {U(&b0[16383]), U(&b1[100])};
    got = Addresses(third);
    Check("Refine by new value", ok && got == want3, Diff(got, want3));
    Check("Refine counts value change", third.changes == 1 && third.value == magic2);

    // Освобождённая память выпадает из кандидатов.
    VirtualFree(b1, 0, MEM_RELEASE);
    scan::Result fourth;
    ok = false;
    error.clear();
    try {
        ok = scan::Refine(third, magic2, fourth, cancel, progress);
    } catch (const std::exception& e) {
        error = e.what();
    }
    std::set<uintptr_t> want4 = {U(&b0[16383])};
    got = Addresses(fourth);
    Check("Refine drops released block", ok && got == want4, error + Diff(got, want4));

    cancel = true;
    scan::Result cancelled;
    Check("First cancel returns false", !scan::First(magic, ex, cancelled, cancel, progress));
    Check("Refine cancel returns false", !scan::Refine(third, magic2, cancelled, cancel, progress));
    printf("     (progress reports: %d)\n", reports);

    delete onHeap;
    VirtualFree(b0, 0, MEM_RELEASE);
    VirtualFree(b2, 0, MEM_RELEASE);
    // b3 не освобождается: его исключение зарегистрировано навсегда, и освобождённый адрес мог бы достаться
    // следующему тесту (так было на CI: пятый блок TestScannerMasks попал в старое исключение).
    if (wc) VirtualFree(wc, 0, MEM_RELEASE);
    if (nc) VirtualFree(nc, 0, MEM_RELEASE);
}

enum class Form { All, Sparse, Dense, Missing };

const scan::Block* FindBlock(const scan::Result& r, uintptr_t address)
{
    for (const scan::Block& b : r.blocks)
        if (b.address == address) return &b;
    return nullptr;
}

Form FormOf(const scan::Result& r, uintptr_t address)
{
    const scan::Block* b = FindBlock(r, address);
    if (!b) return Form::Missing;
    if (!b->offsets.empty()) return b->bits.empty() ? Form::Sparse : Form::Missing;
    return b->bits.empty() ? Form::All : Form::Dense;
}

// Маска каждого блока совпадает с памятью, count сходится, List идёт строго по возрастанию.
bool Consistent(const scan::Result& r, int32_t value, std::string& details)
{
    uint64_t total = 0;
    for (const scan::Block& b : r.blocks) {
        uint32_t count = 0;
        for (uint32_t i = 0; i < b.slots; ++i) {
            bool match = reinterpret_cast<const int32_t*>(b.address)[i] == value;
            if (b.Contains(i) != match) {
                details += "slot " + Hex(b.address + i * 4ull) + "; ";
                return false;
            }
            count += match;
        }
        if (count != b.count) {
            details += "count " + Hex(b.address);
            return false;
        }
        total += count;
    }
    if (total != r.count) {
        details += "total";
        return false;
    }
    std::vector<scan::Candidate> list = scan::List(r, ~size_t{0});
    if (list.size() != total) {
        details += "list size";
        return false;
    }
    for (size_t i = 1; i < list.size(); ++i) {
        if (list[i - 1].address >= list[i].address) {
            details += "order";
            return false;
        }
    }
    return true;
}

std::string Thrown(const std::function<void()>& f)
{
    try {
        f();
    } catch (const std::exception& e) {
        return e.what();
    }
    return "";
}

void TestScannerMasks()
{
    const int32_t magic = RandomInt();
    int32_t other = RandomInt();
    while (other == magic) other = RandomInt();
    constexpr size_t kBlock = 65536, kSlots = kBlock / 4;
    auto* p = reinterpret_cast<int32_t*>(Alloc(5 * kBlock));   // VirtualAlloc: начало кратно 64 КБ, блоки поиска совпадают
    int32_t* blk[5];
    for (int i = 0; i < 5; ++i) blk[i] = p + i * kSlots;
    for (int i = 0; i < 2000; ++i) blk[0][i * 8] = magic;                // 2000 — плотная
    for (int i = 0; i < 10; ++i) blk[1][5 + i * 1000] = magic;           // 10 — разреженная
    for (size_t i = 0; i < kSlots; ++i) blk[2][i] = magic;               // все позиции
    for (int i = 0; i < 1024; ++i) blk[3][i * 16] = magic;               // ровно 2 КБ смещений — ещё разреженная
    for (int i = 0; i < 1025; ++i) blk[4][i * 15] = magic;               // на одну больше — плотная
    auto at = [&](int i) { return U(blk[i]); };

    std::atomic<bool> cancel{false};
    mem::Exclusions ex = mem::CollectExclusions(GetModuleHandleW(nullptr));
    scan::Result first;
    std::string error = Thrown([&] { scan::First(magic, ex, first, cancel, nullptr); }), details;
    Check("Masks: First completes", error.empty(), error);
    Check("Masks: dense for 2000 hits", FormOf(first, at(0)) == Form::Dense);
    Check("Masks: sparse for 10 hits", FormOf(first, at(1)) == Form::Sparse && FindBlock(first, at(1))->offsets.size() == 10);
    Check("Masks: empty mask for full block", FormOf(first, at(2)) == Form::All && FindBlock(first, at(2))->count == kSlots);
    Check("Masks: sparse at 1024 hits", FormOf(first, at(3)) == Form::Sparse);
    Check("Masks: dense at 1025 hits", FormOf(first, at(4)) == Form::Dense);
    Check("Masks: total count", first.count == 2000 + 10 + kSlots + 1024 + 1025, std::to_string(first.count));
    Check("Masks: Contains/List consistent after First", Consistent(first, magic, details), details);
    const scan::Block* sparse = FindBlock(first, at(1));
    Check("Masks: sparse Contains edges", sparse && sparse->Contains(5) && !sparse->Contains(4) && !sparse->Contains(6) &&
                                              sparse->Contains(9005) && !sparse->Contains(static_cast<uint32_t>(kSlots)));

    std::vector<scan::Candidate> head = scan::List(first, 2005);
    bool headOk = head.size() == 2005;
    for (int i = 0; headOk && i < 2000; ++i) headOk = head[i].address == U(&blk[0][i * 8]);
    for (int i = 0; headOk && i < 5; ++i) headOk = head[2000 + i].address == U(&blk[1][5 + i * 1000]);
    Check("Masks: List order and limit across forms", headOk);

    // Пределы: бросают «слишком большой объём» и очищают результат.
    scan::Limits tight;
    tight.maxFootprint = 4096;   // две плотные маски по 2 КБ не помещаются
    scan::Result limited;
    error = Thrown([&] { scan::First(magic, ex, limited, cancel, nullptr, tight); });
    Check("Budget: First footprint limit throws", error.find("Слишком большой") != std::string::npos, error);
    Check("Budget: First result cleared", limited.blocks.empty() && limited.count == 0);
    scan::Limits few;
    few.maxCount = 10000;
    error = Thrown([&] { scan::First(magic, ex, limited, cancel, nullptr, few); });
    Check("Budget: First count limit throws", error.find("Слишком большой") != std::string::npos, error);

    // Отсев: плотная -> разреженная, все -> плотная, разреженная -> меньше, плотная -> пусто.
    for (int i = 5; i < 2000; ++i) blk[0][i * 8] = other;
    for (int i = 0; i < 100; ++i) blk[2][i * 7] = other;
    for (int i = 3; i < 1024; ++i) blk[3][i * 16] = other;
    for (int i = 0; i < 1025; ++i) blk[4][i * 15] = other;
    scan::Result second;
    error = Thrown([&] { scan::Refine(first, magic, second, cancel, nullptr); });
    details.clear();
    Check("Masks: Refine completes", error.empty(), error);
    Check("Masks: Refine dense -> sparse", FormOf(second, at(0)) == Form::Sparse && FindBlock(second, at(0))->count == 5);
    Check("Masks: Refine all -> dense", FormOf(second, at(2)) == Form::Dense && FindBlock(second, at(2))->count == kSlots - 100);
    Check("Masks: Refine sparse kept", FormOf(second, at(1)) == Form::Sparse && FindBlock(second, at(1))->count == 10);
    Check("Masks: Refine sparse -> fewer", FormOf(second, at(3)) == Form::Sparse && FindBlock(second, at(3))->count == 3);
    Check("Masks: Refine drops emptied block", FormOf(second, at(4)) == Form::Missing);
    Check("Masks: Contains/List consistent after Refine", Consistent(second, magic, details), details);
    tight.maxFootprint = 1024;   // все -> плотная (2 КБ) при отсеве не помещается
    error = Thrown([&] { scan::Refine(first, magic, limited, cancel, nullptr, tight); });
    Check("Budget: Refine footprint limit throws", error.find("Слишком большой") != std::string::npos && limited.blocks.empty(), error);

    for (size_t i = 1; i < kSlots; ++i) blk[2][i] = other;
    blk[2][kSlots - 1] = magic;
    scan::Result third;
    error = Thrown([&] { scan::Refine(second, magic, third, cancel, nullptr); });
    details.clear();
    const scan::Block* last = FindBlock(third, at(2));
    Check("Masks: Refine dense -> sparse (1 hit)", error.empty() && FormOf(third, at(2)) == Form::Sparse && last->count == 1 &&
                                                       last->Contains(static_cast<uint32_t>(kSlots - 1)),
          error);
    Check("Masks: consistent after second Refine", Consistent(third, magic, details), details);
    scan::Limits roomy;
    roomy.maxCount = kSlots;   // в third осталось 5 + 10 + 3 + 1 — с запасом
    error = Thrown([&] { scan::Refine(third, magic, limited, cancel, nullptr, roomy); });
    Check("Budget: Refine within limits", error.empty() && limited.count == third.count, error);

    VirtualFree(p, 0, MEM_RELEASE);
}

// ------------------------------------------------------------------------------------------------
void WriteBytes(const std::filesystem::path& path, const std::string& data)
{
    HANDLE f = CreateFileW(path.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    DWORD written = 0;
    WriteFile(f, data.data(), static_cast<DWORD>(data.size()), &written, nullptr);
    CloseHandle(f);
}

std::string ReadBytes(const std::filesystem::path& path)
{
    std::string out;
    HANDLE f = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (f == INVALID_HANDLE_VALUE) return out;
    char buffer[4096];
    DWORD got = 0;
    while (ReadFile(f, buffer, sizeof(buffer), &got, nullptr) && got > 0) out.append(buffer, got);
    CloseHandle(f);
    return out;
}

std::string Save(size_t size, char fill)
{
    std::string data = "FBCHUNKS";
    data.resize(size, fill);
    return data;
}

std::string Hash(const std::string& s) { return backup::Sha256Hex(std::vector<uint8_t>(s.begin(), s.end())); }

void TestBackup()
{
    Check("Sha256Hex(abc)", backup::Sha256Hex({'a', 'b', 'c'}) == "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad");
    Check("Sha256Hex(empty)", backup::Sha256Hex({}) == "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855");
    Check("FolderName", backup::FolderName(L"C:\\x\\Backups\\2026-11-26_10-00-00_abcdef") == L"2026-11-26_10-00-00_abcdef" &&
                            backup::FolderName(L"C:\\x\\y\\") == L"y" && backup::FolderName(L"plain") == L"plain");

    namespace fs = std::filesystem;
    fs::path temp = fs::temp_directory_path() / ("fc27_core_tests_" + std::to_string(GetCurrentProcessId()) + "_" + std::to_string(GetTickCount64()));
    fs::path root = temp / L"game", settings = root / L"settings", backups = temp / L"backups";
    fs::create_directories(settings);
    const std::string plr = Save(400, 'p'), mgr = Save(300, 'm'), ini = "[SETTINGS]\r\nVOLUME = 5\r\n";
    WriteBytes(settings / L"CmPlr123", plr);
    WriteBytes(settings / L"CmMgrC456", mgr);
    WriteBytes(settings / L"CmPlrX", Save(400, 'x'));       // имя не подходит
    WriteBytes(settings / L"CmPlr7a", Save(400, 'x'));      // имя не подходит
    WriteBytes(settings / L"Other", Save(400, 'o'));        // не Cm*
    WriteBytes(settings / L"CmPlr999", Save(299, 's'));     // меньше 300 байт
    WriteBytes(settings / L"CmPlr888", std::string(400, 'z'));   // нет заголовка FBCHUNKS
    fs::create_directories(settings / L"CmPlr555");          // каталог
    WriteBytes(root / L"fcsetup.ini", ini);

    std::wstring folder;
    std::string error;
    try {
        folder = backup::Create(root.wstring(), backups.wstring(), "тест <a & \"b\">");
    } catch (const std::exception& e) {
        error = e.what();
    }
    Check("Backup Create succeeds", !folder.empty(), error);
    if (!folder.empty()) {
        std::set<std::wstring> names;
        bool contentOk = true;
        for (const fs::directory_entry& e : fs::directory_iterator(folder)) {
            std::wstring name = e.path().filename().wstring();
            if (name == L"manifest.xml") continue;
            names.insert(name);
            fs::path source = name == L"fcsetup.ini" ? root / name : settings / name;
            contentOk = contentOk && ReadBytes(e.path()) == ReadBytes(source);
        }
        Check("Backup copies exactly 3 files", names == std::set<std::wstring>{L"CmPlr123", L"CmMgrC456", L"fcsetup.ini"},
              std::to_string(names.size()) + " files");
        Check("Backup copies identical", contentOk);
        Check("Backup folder under backupRoot", fs::path(folder).parent_path() == fs::absolute(backups));

        std::string manifest = ReadBytes(fs::path(folder) / L"manifest.xml");
        size_t entries = 0;
        for (size_t at = manifest.find("<file "); at != std::string::npos; at = manifest.find("<file ", at + 1)) ++entries;
        Check("Manifest has 3 entries", entries == 3, std::to_string(entries));
        Check("Manifest sha256 CmPlr123",
              manifest.find("<file name=\"CmPlr123\" kind=\"career\" sha256=\"" + Hash(plr) + "\" />") != std::string::npos);
        Check("Manifest sha256 CmMgrC456",
              manifest.find("<file name=\"CmMgrC456\" kind=\"career\" sha256=\"" + Hash(mgr) + "\" />") != std::string::npos);
        Check("Manifest sha256 fcsetup.ini",
              manifest.find("<file name=\"fcsetup.ini\" kind=\"config\" sha256=\"" + Hash(ini) + "\" />") != std::string::npos);
        Check("Manifest reason escaped", manifest.find("reason=\"тест &lt;a &amp; &quot;b&quot;&gt;\"") != std::string::npos);
        Check("Manifest sourceRoot", manifest.find("sourceRoot=\"" + Narrow(root.wstring()) + "\"") != std::string::npos);
        size_t created = manifest.find("createdUtc=\"");
        std::string stamp = created == std::string::npos ? "" : manifest.substr(created + 12, 28);
        Check("Manifest createdUtc format", stamp.size() == 28 && stamp[4] == '-' && stamp[10] == 'T' && stamp[19] == '.' &&
                                                stamp[27] == 'Z', stamp);
        Check("Manifest header", manifest.starts_with("\xEF\xBB\xBF<?xml version=\"1.0\" encoding=\"utf-8\"?>") &&
                                     manifest.ends_with("</backup>"));

        std::wstring name = backup::FolderName(folder);
        bool shape = name.size() == 26 && name[4] == L'-' && name[10] == L'_' && name[13] == L'-' && name[19] == L'_';
        for (size_t i = 20; shape && i < 26; ++i) shape = (name[i] >= L'0' && name[i] <= L'9') || (name[i] >= L'a' && name[i] <= L'f');
        Check("Backup FolderName shape", shape, Narrow(name));
    }

    fs::path empty = temp / L"empty";
    fs::create_directories(empty / L"settings");
    error.clear();
    try {
        backup::Create(empty.wstring(), backups.wstring(), "x");
    } catch (const std::exception& e) {
        error = e.what();
    }
    Check("Backup error when nothing to copy", error.find("не найдены") != std::string::npos, error);

    fs::path overlayDir = temp / L"overlay";
    fs::create_directories(overlayDir);
    std::wstring fallback = backup::DefaultGameRoot(overlayDir.wstring());
    Check("DefaultGameRoot fallback", fallback.ends_with(L"\\EA SPORTS FC 27") && fallback.size() > 20, Narrow(fallback));
    WriteBytes(overlayDir / L"save-folder.txt", "\xEF\xBB\xBF  " + Narrow(root.wstring()) + "  \r\nignored\r\n");
    Check("DefaultGameRoot save-folder.txt", backup::DefaultGameRoot(overlayDir.wstring()) == root.wstring(),
          Narrow(backup::DefaultGameRoot(overlayDir.wstring())));
    WriteBytes(overlayDir / L"save-folder.txt", Narrow((temp / L"missing").wstring()));
    Check("DefaultGameRoot missing folder -> fallback", backup::DefaultGameRoot(overlayDir.wstring()) == fallback);

    std::error_code ec;
    fs::remove_all(temp, ec);
    Check("Temp dir cleaned", !fs::exists(temp));
}

// Блок поддержки тренера: разбор раскладки и подъём до максимума записью по 4 байта.
void TestCoachFavor()
{
    uint8_t* page = Alloc(kPage);
    uint8_t* b = page + 0x100;
    const int id = 31399;
    auto put32 = [&](size_t at, int32_t v) { memcpy(b + at, &v, 4); };
    auto put16 = [&](size_t at, int16_t v) { memcpy(b + at, &v, 2); };
    const int scale[4] = {115, 185, 245, 300};
    for (int i = 0; i < 4; ++i) { put32(cf::kClubScale + i * 4, scale[i]); put32(cf::kNationalScale + i * 4, scale[i]); }
    put16(cf::kClubFavor, 200);
    put16(cf::kNationalFavor, -1);
    b[cf::kClubStatus] = 2;
    b[cf::kNationalStatus] = 0xFF;
    b[0x86] = 0x5A;
    b[0x87] = 0xC3;
    put32(cf::kPlayerId, id);

    cf::State s;
    Check("Coach: block parsed", cf::Parse(b, id, s) && s.club == 200 && s.clubStatus == 2 && s.national == -1 && !s.InNational());
    Check("Coach: other player rejected", !cf::Parse(b, id + 1, s));
    put32(cf::kClubScale + 8, 400);
    Check("Coach: broken scale rejected", !cf::Parse(b, id, s));
    put32(cf::kClubScale + 8, 245);

    cf::Block block;
    block.address = U(b);
    block.allocationBase = U(page);
    block.state.playerId = id;
    std::vector<std::string> changes;
    std::string error = cf::Raise(block, changes);
    int16_t club, national;
    memcpy(&club, b + cf::kClubFavor, 2);
    memcpy(&national, b + cf::kNationalFavor, 2);
    Check("Coach: club raised, national untouched", error.empty() && club == 300 && b[cf::kClubStatus] == 3 && national == -1 &&
          b[cf::kNationalStatus] == 0xFF && changes.size() == 2, error);
    Check("Coach: neighbour bytes kept", b[0x86] == 0x5A && b[0x87] == 0xC3);
    Check("Coach: at maximum", block.state.AtMaximum() && block.state.club == 300);

    put16(cf::kNationalFavor, 150);
    b[cf::kNationalStatus] = 1;
    put16(cf::kClubFavor, 290);
    b[cf::kClubStatus] = 4;                       // статус выше стартового не понижается
    changes.clear();
    error = cf::Raise(block, changes);
    memcpy(&club, b + cf::kClubFavor, 2);
    memcpy(&national, b + cf::kNationalFavor, 2);
    Check("Coach: national raised too", error.empty() && national == 300 && b[cf::kNationalStatus] == 3 && club == 300 &&
          b[cf::kClubStatus] == 4 && changes.size() == 3, error);
    changes.clear();
    Check("Coach: nothing to raise", cf::Raise(block, changes).empty() && changes.empty());

    put32(cf::kPlayerId, id + 5);
    changes.clear();
    Check("Coach: moved block refused", !cf::Raise(block, changes).empty() && changes.empty() && !cf::Refresh(block));
    VirtualFree(page, 0, MEM_RELEASE);
}

// Настройки оверлея (overlay-settings.ini): запись, чтение, BOM, мусорные числа; повторы автовключения.
void TestSettings()
{
    namespace fs = std::filesystem;
    using namespace fc::overlay;
    fs::path dir = fs::temp_directory_path() / ("fc27_settings_" + std::to_string(GetCurrentProcessId()));
    fs::create_directories(dir);
    // BOM, CRLF, комментарий, мусор и пустой ключ — файл как после ручной правки в Блокноте.
    WriteBytes(dir / "overlay-settings.ini", "\xEF\xBB\xBFskillpoints.hold=1\r\n# comment\r\nbad line\r\n=x\r\nskillpoints.value=12x\r\ncoach.hold=1\r\n");
    LogInit(dir.wstring(), L"core_tests.log");
    Check("Settings: BOM line read", settings::GetBool("skillpoints.hold"));
    Check("Settings: malformed number -> fallback", settings::GetInt("skillpoints.value", -7) == -7);
    Check("Settings: missing key", settings::Get("nope", "def") == "def" && !settings::GetBool("nope"));
    settings::SetInt("skillpoints.value", 9999);
    settings::SetMany({{"playstyles.trait1", "7"}, {"playstyles.hold", "1"}});
    settings::SetBool("coach.hold", false);
    std::ifstream in(dir / "overlay-settings.ini", std::ios::binary);
    std::string text((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    in.close();
    Check("Settings: file keeps other keys", text.find("skillpoints.hold=1\r\n") != std::string::npos &&
                                                 text.find("skillpoints.value=9999\r\n") != std::string::npos &&
                                                 text.find("playstyles.trait1=7\r\n") != std::string::npos &&
                                                 text.find("coach.hold=0\r\n") != std::string::npos, text);
    Check("Settings: no temp file left", !fs::exists(dir / "overlay-settings.ini.tmp"));
    Check("Settings: values readable", settings::GetInt("skillpoints.value", 0) == 9999 && !settings::GetBool("coach.hold"));

    settings::Retry r;
    Check("Retry: due at start", r.Due(1000) && !r.GaveUp());
    r.Failed(1000);
    Check("Retry: 10 s after first failure", !r.Due(10999) && r.Due(11000));
    r.Failed(11000);
    Check("Retry: delay doubles", !r.Due(30999) && r.Due(31000));
    for (int i = 0; i < 4; ++i) r.Failed(100000);
    Check("Retry: gives up after 6 failures", r.GaveUp() && !r.Due(100000000));
    r.Reset();
    Check("Retry: reset clears give-up", r.Due(0) && !r.GaveUp());
    r.Failed(0);
    r.Succeeded();
    Check("Retry: success clears failure count", !r.GaveUp());

    std::error_code ec;
    fs::remove_all(dir, ec);
}

void TestVersion()
{
    std::string version = sp::GameVersion();
    Check("GameVersion returns text", !version.empty() && version == sp::GameVersion(), version);
    sp::AutoResult r = sp::AutoFind();
    Check("AutoFind unsupported for now", !r.supported && r.reason.find(version) != std::string::npos && r.locations.empty());
    printf("     (GameVersion: %s)\n", version.c_str());
}

} // namespace

int main()
{
    SetConsoleOutputCP(CP_UTF8);
    TestIsScannable();
    TestSafeRead();
    TestGuardedWrite();
    TestReadChecked();
    TestExclusions();
    TestThreadStackExclusion();
    TestScanner();
    TestScannerMasks();
    TestBackup();
    TestCoachFavor();
    TestSettings();
    TestVersion();
    printf("\n%d passed, %d failed\n", g_pass, g_fail);
    return g_fail;
}
