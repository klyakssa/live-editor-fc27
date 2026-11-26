// Исследовательская утилита: ТОЛЬКО ЧТЕНИЕ памяти запущенной FC27.exe.
// Ищет записи ArchetypeData (sp_layout.h), у владельца которых (запись - 0x7D0) первый qword
// указывает в нечитаемый-на-исполнение раздел образа FC27.exe (vtable), и печатает их.
// Запуск: sp_probe.exe [--vtable-rva HEX]
#include "../src/core/sp_layout.h"

#include <windows.h>
#include <tlhelp32.h>

#include <algorithm>
#include <cstdio>
#include <map>
#include <string>
#include <vector>

using namespace fc::sp;

int wmain(int argc, wchar_t** argv)
{
    uint64_t onlyRva = 0; bool noVt = false; long long apsValue = -1;
    for (int i = 1; i + 1 < argc; ++i) if (std::wstring(argv[i]) == L"--aps") apsValue = _wtoi64(argv[i + 1]);
    for (int i = 1; i < argc; ++i) if (std::wstring(argv[i]) == L"--no-vtable") noVt = true;
    for (int i = 1; i + 1 < argc; ++i)
        if (std::wstring(argv[i]) == L"--vtable-rva") onlyRva = wcstoull(argv[i + 1], nullptr, 16);

    DWORD pid = 0;
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    PROCESSENTRY32W pe{sizeof(pe)};
    for (BOOL ok = Process32FirstW(snap, &pe); ok; ok = Process32NextW(snap, &pe))
        if (_wcsicmp(pe.szExeFile, L"FC27.exe") == 0) pid = pe.th32ProcessID;
    CloseHandle(snap);
    if (!pid) { printf("FC27.exe не запущен\n"); return 1; }
    HANDLE h = OpenProcess(PROCESS_QUERY_INFORMATION | PROCESS_VM_READ, FALSE, pid);
    if (!h) { printf("OpenProcess: %lu\n", GetLastError()); return 1; }

    uintptr_t image = 0, imageSize = 0;
    snap = CreateToolhelp32Snapshot(TH32CS_SNAPMODULE, pid);
    MODULEENTRY32W me{sizeof(me)};
    for (BOOL ok = Module32FirstW(snap, &me); ok; ok = Module32NextW(snap, &me))
        if (_wcsicmp(me.szModule, L"FC27.exe") == 0) { image = (uintptr_t)me.modBaseAddr; imageSize = me.modBaseSize; }
    CloseHandle(snap);
    printf("pid %lu image %llX size %llX\n", pid, (unsigned long long)image, (unsigned long long)imageSize);

    // Разделы образа без исполнения (там лежат vtable).
    std::vector<std::pair<uintptr_t, uintptr_t>> rdata;
    {
        std::vector<uint8_t> hdr(0x1000);
        SIZE_T got = 0;
        ReadProcessMemory(h, (void*)image, hdr.data(), hdr.size(), &got);
        auto dos = (IMAGE_DOS_HEADER*)hdr.data();
        auto nt = (IMAGE_NT_HEADERS64*)(hdr.data() + dos->e_lfanew);
        auto sec = IMAGE_FIRST_SECTION(nt);
        for (int i = 0; i < nt->FileHeader.NumberOfSections; ++i) {
            char name[9] = {};
            memcpy(name, sec[i].Name, 8);
            bool exec = sec[i].Characteristics & IMAGE_SCN_MEM_EXECUTE;
            printf("  section %-8s %08lX..%08lX %s\n", name, sec[i].VirtualAddress, sec[i].VirtualAddress + sec[i].Misc.VirtualSize, exec ? "X" : "");
            if (!exec) rdata.push_back({image + sec[i].VirtualAddress, image + sec[i].VirtualAddress + sec[i].Misc.VirtualSize});
        }
    }
    auto inRdata = [&](uint64_t p) { for (auto& r : rdata) if (p >= r.first && p < r.second) return true; return false; };

    const size_t chunk = 4 << 20, back = kOwnerToRecord + 0x10;
    std::vector<uint8_t> buf(chunk + back + kRecordSize);
    std::map<uint64_t, int> byVtable;
    int printed = 0;
    uint64_t bytes = 0;
    MEMORY_BASIC_INFORMATION mbi;
    for (uintptr_t addr = 0; VirtualQueryEx(h, (void*)addr, &mbi, sizeof(mbi)); addr = (uintptr_t)mbi.BaseAddress + mbi.RegionSize) {
        uintptr_t base = (uintptr_t)mbi.BaseAddress, end = base + mbi.RegionSize;
        if (end <= addr) break;
        bool rw = mbi.State == MEM_COMMIT && !(mbi.Protect & PAGE_GUARD) && ((mbi.Protect & 0xFF) == PAGE_READWRITE || (mbi.Protect & 0xFF) == PAGE_WRITECOPY);
        if (!rw) continue;
        for (uintptr_t at = base; at < end; at += chunk) {
            uintptr_t from = at - back < base ? base : at - back;
            uintptr_t to = at + chunk + kRecordSize > end ? end : at + chunk + kRecordSize;
            SIZE_T got = 0;
            if (!ReadProcessMemory(h, (void*)from, buf.data(), to - from, &got) || got != to - from) continue;
            bytes += got;
            for (uintptr_t r = (at < base + kOwnerToRecord ? base + kOwnerToRecord : at) & ~uintptr_t(7); r + kRecordSize <= to && r < at + chunk; r += 8) {
                if (r < from + kOwnerToRecord) continue;
                const uint8_t* p = buf.data() + (r - from);
                if (apsValue >= 0) {
                    // Режим --aps: каждое совпадение int32 по смещению +0x10 (и +0x14 для 4-байтового выравнивания) — печать окружения.
                    for (int k = 0; k < 2; ++k) {
                        int32_t v; memcpy(&v, p + 0x10 + 4 * k, 4);
                        if (v != apsValue || r + 4 * k + 0x10 >= at + chunk + 0x10) continue;
                        ArchetypeRecord rc = ReadRecord(p + 4 * k);
                        uint64_t ov; memcpy(&ov, p + 4 * k - kOwnerToRecord, 8);
                        printf("hit %llX: as rec(%llX) id %u lvl %u reset %u spec %u boost %d/%g xp %d APs %d total %d drills %llX..%llX plausible=%d owner[0]=%llX%s\n",
                               (unsigned long long)(r + 4 * k + 0x10), (unsigned long long)(r + 4 * k), rc.id, rc.level, rc.resetLevel, rc.specialization,
                               rc.boostDuration, rc.boostPercent, rc.xp, rc.availableAPs, rc.totalGainedAPs, (unsigned long long)rc.drillsRight,
                               (unsigned long long)rc.drillsLeft, PlausibleRecord(rc, r + 4 * k) ? 1 : 0, (unsigned long long)ov, inRdata(ov) ? " (vtable в образе)" : "");
                    }
                    continue;
                }
                if (p[1] < 1 || p[1] > 100 || p[0] > 63) continue;   // быстрый отсев
                ArchetypeRecord rec = ReadRecord(p);
                if (!PlausibleRecord(rec, r)) continue;
                if (!onlyRva && (rec.xp <= 0 || rec.totalGainedAPs <= 0)) continue;
                uint64_t vt;
                memcpy(&vt, p - kOwnerToRecord, 8);
                bool strict = rec.availableAPs <= rec.totalGainedAPs && rec.totalGainedAPs < 100000 && rec.xp < 100000000 &&
                              (rec.boostPercent == 0.0f || (rec.boostPercent >= 0.01f && rec.boostPercent <= 100.0f)) && rec.boostDuration < 100000;
                if (noVt) { if (!strict) continue; vt = image; } else if (!inRdata(vt)) continue;
                uint64_t rva = vt - image;
                if (onlyRva && rva != onlyRva) continue;
                byVtable[rva]++;
                if (printed < 200 && (onlyRva || noVt || byVtable[rva] <= 3)) {
                    ++printed;
                    printf("rec %llX owner %llX vt+%llX id %u lvl %u reset %u spec %u boost %d/%g xp %d APs %d total %d drills %llX..%llX\n",
                           (unsigned long long)r, (unsigned long long)(r - kOwnerToRecord), (unsigned long long)rva, rec.id, rec.level, rec.resetLevel,
                           rec.specialization, rec.boostDuration, rec.boostPercent, rec.xp, rec.availableAPs, rec.totalGainedAPs,
                           (unsigned long long)rec.drillsRight, (unsigned long long)rec.drillsLeft);
                }
            }
        }
    }
    printf("read %llu MB\n", (unsigned long long)(bytes >> 20));
    std::vector<std::pair<int, uint64_t>> top;
    for (auto& [rva, n] : byVtable) top.push_back({n, rva});
    std::sort(top.rbegin(), top.rend());
    for (size_t i = 0; i < top.size() && i < 40; ++i) printf("vt+%llX : %d\n", (unsigned long long)top[i].second, top[i].first);
    printf("vtable groups: %zu\n", top.size());
    CloseHandle(h);
    return 0;
}
