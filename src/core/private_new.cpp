// Глобальные operator new/delete через приватную кучу (fc::mem::PrivateAlloc), чтобы поиск по
// значению не находил копий чисел в памяти самого оверлея. Линкуется в DLL и core_tests.exe.
#include "memory.h"

#include <cstddef>
#include <new>

namespace {

void* Allocate(size_t size)
{
    for (;;) {
        if (void* p = fc::mem::PrivateAlloc(size)) return p;
        std::new_handler handler = std::get_new_handler();
        if (!handler) throw std::bad_alloc();
        handler();
    }
}

void* AllocateNoThrow(size_t size) noexcept
{
    try {
        return Allocate(size);
    } catch (...) {
        return nullptr;
    }
}

// Выровненный блок: берём с запасом, исходный указатель храним прямо перед результатом.
void* AllocateAligned(size_t size, std::align_val_t alignment)
{
    size_t align = static_cast<size_t>(alignment);
    if (align < alignof(void*)) align = alignof(void*);
    size_t extra = align - 1 + sizeof(void*);
    if (size > SIZE_MAX - extra) throw std::bad_alloc();
    void* raw = Allocate(size + extra);
    uintptr_t result = (reinterpret_cast<uintptr_t>(raw) + sizeof(void*) + align - 1) & ~(static_cast<uintptr_t>(align) - 1);
    reinterpret_cast<void**>(result)[-1] = raw;
    return reinterpret_cast<void*>(result);
}

void* AllocateAlignedNoThrow(size_t size, std::align_val_t alignment) noexcept
{
    try {
        return AllocateAligned(size, alignment);
    } catch (...) {
        return nullptr;
    }
}

void FreeAligned(void* p) noexcept
{
    if (p) fc::mem::PrivateFree(reinterpret_cast<void**>(p)[-1]);
}

} // namespace

void* operator new(size_t size) { return Allocate(size); }
void* operator new[](size_t size) { return Allocate(size); }
void* operator new(size_t size, const std::nothrow_t&) noexcept { return AllocateNoThrow(size); }
void* operator new[](size_t size, const std::nothrow_t&) noexcept { return AllocateNoThrow(size); }

void operator delete(void* p) noexcept { fc::mem::PrivateFree(p); }
void operator delete[](void* p) noexcept { fc::mem::PrivateFree(p); }
void operator delete(void* p, size_t) noexcept { fc::mem::PrivateFree(p); }
void operator delete[](void* p, size_t) noexcept { fc::mem::PrivateFree(p); }
void operator delete(void* p, const std::nothrow_t&) noexcept { fc::mem::PrivateFree(p); }
void operator delete[](void* p, const std::nothrow_t&) noexcept { fc::mem::PrivateFree(p); }

void* operator new(size_t size, std::align_val_t alignment) { return AllocateAligned(size, alignment); }
void* operator new[](size_t size, std::align_val_t alignment) { return AllocateAligned(size, alignment); }
void* operator new(size_t size, std::align_val_t alignment, const std::nothrow_t&) noexcept { return AllocateAlignedNoThrow(size, alignment); }
void* operator new[](size_t size, std::align_val_t alignment, const std::nothrow_t&) noexcept { return AllocateAlignedNoThrow(size, alignment); }

void operator delete(void* p, std::align_val_t) noexcept { FreeAligned(p); }
void operator delete[](void* p, std::align_val_t) noexcept { FreeAligned(p); }
void operator delete(void* p, size_t, std::align_val_t) noexcept { FreeAligned(p); }
void operator delete[](void* p, size_t, std::align_val_t) noexcept { FreeAligned(p); }
void operator delete(void* p, std::align_val_t, const std::nothrow_t&) noexcept { FreeAligned(p); }
void operator delete[](void* p, std::align_val_t, const std::nothrow_t&) noexcept { FreeAligned(p); }
