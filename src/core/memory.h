// Внутрипроцессный доступ к памяти игры. Аналог MemorySession из C#-редактора (Core.cs),
// но DLL работает внутри FC27.exe, поэтому чтение защищено SEH, а запись атомарна.
#pragma once
#include "log.h"

#include <cstdint>
#include <utility>
#include <vector>

namespace fc::mem {

// Правило отбора регионов, как MemorySession.Writable в C#:
// MEM_COMMIT, без PAGE_GUARD, PAGE_NOCACHE и PAGE_WRITECOMBINE (память загрузки GPU),
// защита (Protect & 0xFF) == PAGE_READWRITE или PAGE_WRITECOPY.
bool IsScannable(const MEMORY_BASIC_INFORMATION& info);

// Копирует n байт с addr в out. Возвращает число прочитанных байт; 0 при исключении доступа.
// Читает постранично: если страница исчезла посреди чтения, возвращает размер успешно прочитанного префикса.
size_t SafeRead(uintptr_t address, void* out, size_t n);
bool SafeReadInt32(uintptr_t address, int32_t& value);
// Чтение int32 с теми же проверками, что у GuardedWriteInt32 до записи: VirtualQuery, IsScannable,
// тот же AllocationBase, address+4 внутри региона, выравнивание 4. Только потом SEH-копирование.
bool ReadInt32Checked(uintptr_t address, uintptr_t expectedAllocationBase, int32_t& value);

enum class WriteResult {
    Ok,
    NotWritable,        // регион не committed / не RW или выходит за границы региона
    MovedAllocation,    // AllocationBase не совпадает с запомненным при поиске
    ValueChanged,       // текущее значение != ожидаемому, запись не делалась
    ReadbackMismatch,   // записали, но перечитывание показало другое значение (игра сразу перезаписала)
    Fault,              // исключение доступа
    Misaligned,         // адрес не кратен 4
};
const char* ToString(WriteResult result);              // короткий код (OK, VALUE_CHANGED, ...)
const char* Describe(WriteResult result);              // понятное русское описание (UTF-8)

// Запись int32 с проверкой: VirtualQuery (IsScannable, тот же AllocationBase, адрес+4 внутри региона)
// -> InterlockedCompareExchange(expected -> replacement) -> перечитывание.
WriteResult GuardedWriteInt32(uintptr_t address, uintptr_t expectedAllocationBase, int32_t expected, int32_t replacement);

// --- Собственная память оверлея ---------------------------------------------------------------
// Все аллокации DLL (operator new, ImGui) идут в отдельную кучу, чтобы поиск по значению
// не находил копии значений в буферах самого оверлея.
HANDLE PrivateHeap();
void* PrivateAlloc(size_t size);
void PrivateFree(void* p);

// Добавить диапазон, который поиск обязан пропускать (стеки своих потоков и т. п.).
void AddExclusion(uintptr_t begin, uintptr_t end);
// Исключить стек текущего потока (GetCurrentThreadStackLimits). Повторный вызов из того же потока безопасен.
// Запись привязана к потоку: после его завершения CollectExclusions её удаляет.
void ExcludeCurrentThreadStack();

struct Exclusions {
    std::vector<std::pair<uintptr_t, uintptr_t>> ranges;   // [begin, end), отсортированы, без пересечений
    bool Overlaps(uintptr_t begin, uintptr_t end) const;
    // Первый адрес >= at, не попадающий в исключения (или at, если не попадает). Если всё до end исключено — end.
    uintptr_t SkipFrom(uintptr_t at, uintptr_t end) const;
};
// Снимок: регионы приватной кучи (HeapWalk), образ модуля самого оверлея (selfModule), зарегистрированные диапазоны.
// Заодно удаляет стеки завершившихся потоков из зарегистрированных диапазонов.
Exclusions CollectExclusions(HMODULE selfModule);
// Копия exclusions со стеком текущего потока (без регистрации глобально).
Exclusions WithCurrentThreadStack(Exclusions exclusions);

} // namespace fc::mem
