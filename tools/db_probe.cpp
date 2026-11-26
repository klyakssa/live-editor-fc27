// Исследовательская утилита: ТОЛЬКО ЧТЕНИЕ. Читает базу запущенной FC27.exe через gamedb.cpp
// и печатает созданного игрока карьеры с масками стилей игры.
#include "../src/core/gamedb.h"

#include <windows.h>
#include <tlhelp32.h>

#include <cstdio>

int main()
{
    DWORD pid = 0;
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    PROCESSENTRY32W pe{sizeof(pe)};
    for (BOOL ok = Process32FirstW(snap, &pe); ok; ok = Process32NextW(snap, &pe))
        if (_wcsicmp(pe.szExeFile, L"FC27.exe") == 0) pid = pe.th32ProcessID;
    CloseHandle(snap);
    if (!pid) { printf("FC27.exe not running\n"); return 1; }
    HANDLE h = OpenProcess(PROCESS_QUERY_INFORMATION | PROCESS_VM_READ, FALSE, pid);
    auto reader = [h](uintptr_t a, void* out, size_t n) -> size_t { SIZE_T got = 0; ReadProcessMemory(h, (void*)a, out, n, &got); return got; };
    try {
        fc::db::Database db(reader, 0x140000000);
        auto created = db.Load("createplayer", {"create_playerid"});
        auto players = db.Load("players", {"playerid", "overallrating", "TRAIT1", "TRAIT2", "IconTrait1", "IconTrait2"});
        for (const char* n : {"TRAIT1", "TRAIT2", "IconTrait1", "IconTrait2"}) {
            auto& f = players.At(n);
            printf("%s type %d offset %d depth %d bias %d max %d\n", n, f.type, f.offset, f.depth, f.bias, f.max);
        }
        printf("players: stride %d count %d\n", players.stride, players.count);
        for (auto& r : db.Rows(created)) {
            int id = db.Value(created, r.bytes, "create_playerid");
            fc::db::Row row;
            bool ok = id > 0 && db.FindRow(players, "playerid", id, row);
            printf("created %d: %s", id, ok ? "" : "нет строки в players\n");
            if (ok) printf("row %llX ovr %d TRAIT1 %d TRAIT2 %d Icon1 %d Icon2 %d\n", (unsigned long long)row.address,
                           db.Value(players, row.bytes, "overallrating"), db.Value(players, row.bytes, "TRAIT1"), db.Value(players, row.bytes, "TRAIT2"),
                           db.Value(players, row.bytes, "IconTrait1"), db.Value(players, row.bytes, "IconTrait2"));
        }
    } catch (const std::exception& e) {
        printf("error: %s\n", e.what());
        return 2;
    }
    return 0;
}
