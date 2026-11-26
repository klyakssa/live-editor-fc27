// Исследовательская утилита: ТОЛЬКО ЧТЕНИЕ памяти запущенной FC27.exe.
//   mem_probe.exe --ptr LO HI         qword-указатели в диапазон [LO, HI)
//   mem_probe.exe --dump ADDR LEN     шестнадцатеричный дамп
//   mem_probe.exe --u16 TEXT / --u8 TEXT   поиск строки (UTF-16LE / UTF-8)
#include <windows.h>
#include <tlhelp32.h>

#include <algorithm>
#include <cstdio>
#include <string_view>
#include <string>
#include <vector>

static HANDLE g_process;

static bool Rw(const MEMORY_BASIC_INFORMATION& m)
{
    if (m.State != MEM_COMMIT || (m.Protect & PAGE_GUARD) || (m.Protect & PAGE_NOACCESS)) return false;
    DWORD p = m.Protect & 0xFF;
    return p == PAGE_READONLY || p == PAGE_READWRITE || p == PAGE_WRITECOPY || p == PAGE_EXECUTE_READ || p == PAGE_EXECUTE_READWRITE;
}

template <typename Fn>
static void Walk(Fn fn)
{
    const size_t chunk = 32 << 20;
    std::vector<uint8_t> buf(chunk + 64);
    MEMORY_BASIC_INFORMATION m;
    for (uintptr_t a = 0; VirtualQueryEx(g_process, (void*)a, &m, sizeof(m)); a = (uintptr_t)m.BaseAddress + m.RegionSize) {
        uintptr_t base = (uintptr_t)m.BaseAddress, end = base + m.RegionSize;
        if (end <= a) break;
        if (!Rw(m)) continue;
        for (uintptr_t at = base; at < end; at += chunk) {
            size_t n = (size_t)std::min<uintptr_t>((uintptr_t)chunk + 64, end - at);
            SIZE_T got = 0;
            ReadProcessMemory(g_process, (void*)at, buf.data(), n, &got);
            if (!got) continue;
            fn(at, buf.data(), (size_t)got, std::min<size_t>((size_t)got, chunk), m.Type);
        }
    }
}

static void Dump(uintptr_t addr, size_t len)
{
    std::vector<uint8_t> b(len);
    SIZE_T got = 0;
    ReadProcessMemory(g_process, (void*)addr, b.data(), len, &got);
    for (size_t i = 0; i < got; i += 16) {
        printf("%llX ", (unsigned long long)(addr + i));
        for (size_t j = 0; j < 16 && i + j < got; ++j) printf("%02x ", b[i + j]);
        printf(" ");
        for (size_t j = 0; j < 16 && i + j < got; ++j) putchar(b[i + j] >= 32 && b[i + j] < 127 ? b[i + j] : '.');
        printf("\n");
    }
}

int wmain(int argc, wchar_t** argv)
{
    DWORD pid = 0;
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    PROCESSENTRY32W pe{sizeof(pe)};
    for (BOOL ok = Process32FirstW(snap, &pe); ok; ok = Process32NextW(snap, &pe))
        if (_wcsicmp(pe.szExeFile, L"FC27.exe") == 0) pid = pe.th32ProcessID;
    CloseHandle(snap);
    if (!pid || argc < 3) { printf("usage / FC27.exe not running\n"); return 1; }
    g_process = OpenProcess(PROCESS_QUERY_INFORMATION | PROCESS_VM_READ, FALSE, pid);
    std::wstring mode = argv[1];
    if (mode == L"--ptr" && argc >= 4) {
        uint64_t lo = wcstoull(argv[2], nullptr, 16), hi = wcstoull(argv[3], nullptr, 16);
        int n = 0;
        Walk([&](uintptr_t at, const uint8_t* d, size_t, size_t limit, DWORD type) {
            for (size_t i = 0; i + 8 <= limit; i += 8) {
                uint64_t v;
                memcpy(&v, d + i, 8);
                if (v >= lo && v < hi && n < 400) { printf("%llX -> %llX [%lX]\n", (unsigned long long)(at + i), (unsigned long long)v, type); ++n; }
            }
        });
        printf("hits %d\n", n);
    } else if (mode == L"--dump" && argc >= 4) {
        Dump(wcstoull(argv[2], nullptr, 16), wcstoul(argv[3], nullptr, 16));
    } else if (mode == L"--u16" || mode == L"--u8") {
        std::wstring text = argv[2];
        std::string needle;
        if (mode == L"--u16") needle.assign((const char*)text.data(), text.size() * 2);
        else { int n = WideCharToMultiByte(CP_UTF8, 0, text.c_str(), -1, nullptr, 0, nullptr, nullptr); needle.resize(n - 1); WideCharToMultiByte(CP_UTF8, 0, text.c_str(), -1, needle.data(), n, nullptr, nullptr); }
        int n = 0;
        Walk([&](uintptr_t at, const uint8_t* d, size_t got, size_t limit, DWORD type) {
            std::string_view v((const char*)d, got);
            for (size_t p = v.find(needle); p != std::string_view::npos && p < limit && n < 200; p = v.find(needle, p + 1)) {
                printf("%llX [%lX]\n", (unsigned long long)(at + p), type); ++n;
            }
        });
        printf("hits %d\n", n);
    }
    return 0;
}
