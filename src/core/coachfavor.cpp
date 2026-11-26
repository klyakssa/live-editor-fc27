#include "coachfavor.h"
#include "log.h"
#include "memory.h"
#include "skillpoints.h"

#include <algorithm>
#include <cstdio>
#include <cstring>

namespace fc::cf {
namespace {

constexpr const char* kSupportedVersion = "27.0.9318658.0";

int I32(const uint8_t* p, size_t at) { int32_t v; std::memcpy(&v, p + at, 4); return v; }
int I16(const uint8_t* p, size_t at) { int16_t v; std::memcpy(&v, p + at, 2); return v; }

bool Ascending(const int (&scale)[4])
{
    int previous = 0;
    for (int v : scale) {
        if (v <= previous || v > 10000) return false;
        previous = v;
    }
    return true;
}

struct CodeGuard { uintptr_t rva; const uint8_t* bytes; size_t size; const char* what; };

const uint8_t kGuardClubScale[] = {0x48, 0x8D, 0x4E, 0x60};                         // lea rcx,[rsi+0x60]
const uint8_t kGuardFavor[] = {0x48, 0x8D, 0x96, 0x80, 0x00, 0x00, 0x00};             // lea rdx,[rsi+0x80]
const uint8_t kGuardStatus[] = {0x48, 0x8D, 0x96, 0x84, 0x00, 0x00, 0x00};            // lea rdx,[rsi+0x84]
const uint8_t kGuardPlayer[] = {0x48, 0x8D, 0x8E, 0xA0, 0x00, 0x00, 0x00};            // lea rcx,[rsi+0xA0]
const uint8_t kGuardOwner[] = {0x48, 0x8D, 0x8F, 0x58, 0x03, 0x00, 0x00, 0xE8};       // lea rcx,[rdi+0x358] ; call

bool CheckGuards(uintptr_t image, std::string& why)
{
    const CodeGuard guards[] = {
        {0x7F21838, kGuardClubScale, sizeof(kGuardClubScale), "шкала поддержки"},
        {0x7F21854, kGuardFavor, sizeof(kGuardFavor), "поле поддержки"},
        {0x7F2189D, kGuardStatus, sizeof(kGuardStatus), "поле статуса"},
        {0x7F21A86, kGuardPlayer, sizeof(kGuardPlayer), "номер игрока"},
        {0x7F392E5, kGuardOwner, sizeof(kGuardOwner), "смещение блока 0x358"},
    };
    for (const auto& g : guards) {
        uint8_t buf[16] = {};
        if (mem::SafeRead(image + g.rva, buf, g.size) != g.size || std::memcmp(buf, g.bytes, g.size) != 0) {
            why = std::string("код игры не совпал с профилем (") + g.what + ")";
            return false;
        }
    }
    // lea rax,[rip+disp] у 147F21914 указывает на имя поля "mLastFavorUpdateAmount".
    uint8_t lea[7] = {};
    if (mem::SafeRead(image + 0x7F21914, lea, sizeof(lea)) != sizeof(lea) || lea[0] != 0x48 || lea[1] != 0x8D || lea[2] != 0x05) {
        why = "код игры не совпал с профилем (ссылка на имя поля)";
        return false;
    }
    int32_t disp;
    std::memcpy(&disp, lea + 3, 4);
    static const char kName[] = "mLastFavorUpdateAmount";
    char name[sizeof(kName)] = {};
    uintptr_t text = image + 0x7F21914 + 7 + static_cast<intptr_t>(disp);
    if (mem::SafeRead(text, name, sizeof(name)) != sizeof(name) || std::memcmp(name, kName, sizeof(kName)) != 0) {
        why = "код игры не совпал с профилем (имя поля mLastFavorUpdateAmount)";
        return false;
    }
    return true;
}

} // namespace

bool State::InNational() const { return national >= 0 && nationalStatus >= 0 && Ascending(nationalScale); }

bool State::AtMaximum() const
{
    if (club < ClubTarget() || clubStatus < kStartingStatus) return false;
    if (InNational() && (national < NationalTarget() || nationalStatus < kStartingStatus)) return false;
    return true;
}

bool Parse(const uint8_t* b, int playerId, State& s)
{
    if (playerId <= 0 || I32(b, kPlayerId) != playerId) return false;
    State r;
    r.playerId = playerId;
    for (int i = 0; i < 4; ++i) {
        r.clubScale[i] = I32(b, kClubScale + i * 4);
        r.nationalScale[i] = I32(b, kNationalScale + i * 4);
    }
    if (!Ascending(r.clubScale)) return false;
    r.club = I16(b, kClubFavor);
    r.national = I16(b, kNationalFavor);
    r.clubStatus = b[kClubStatus];
    r.nationalStatus = static_cast<int8_t>(b[kNationalStatus]);
    if (r.club < 0 || r.club > r.ClubTarget() * 2 || r.clubStatus > 10) return false;
    if (r.national < -1 || r.national > 20000 || r.nationalStatus < -1 || r.nationalStatus > 10) return false;
    s = r;
    return true;
}

std::string Find(int playerId, Block& out)
{
    const std::string version = sp::GameVersion();
    if (version != kSupportedVersion)
        return "Поддержка тренера рассчитана на FC27.exe " + std::string(kSupportedVersion) + ", запущена " + version + ".";
    const uintptr_t image = reinterpret_cast<uintptr_t>(GetModuleHandleW(nullptr));
    std::string why;
    if (!CheckGuards(image, why)) {
        Log("coachfavor: %s", why.c_str());
        return "Поиск отключён: " + why + ".";
    }
    uintptr_t imageEnd = image;
    if (auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(image); dos->e_magic == IMAGE_DOS_SIGNATURE) {
        auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS64*>(image + dos->e_lfanew);
        imageEnd = image + nt->OptionalHeader.SizeOfImage;
    }

    struct Hit { Block block; bool ownerVtable; uint64_t owner0; };
    std::vector<Hit> hits;
    std::vector<uint8_t> buffer(1 << 20);
    // Буфер чтения лежит в приватной куче оверлея: его копии памяти игры не считаются.
    const mem::Exclusions exclusions = mem::WithCurrentThreadStack(mem::CollectExclusions(nullptr));
    MEMORY_BASIC_INFORMATION info;
    for (uintptr_t address = 0; VirtualQuery(reinterpret_cast<void*>(address), &info, sizeof(info)) == sizeof(info);) {
        uintptr_t base = reinterpret_cast<uintptr_t>(info.BaseAddress), end = base + info.RegionSize;
        if (end <= address) break;
        if (mem::IsScannable(info)) {
            for (uintptr_t at = base; at < end;) {
                size_t want = static_cast<size_t>(std::min<uintptr_t>(buffer.size(), end - at));
                size_t got = mem::SafeRead(at, buffer.data(), want) & ~size_t(3);
                for (size_t i = 0; i + 4 <= got; i += 4) {
                    if (I32(buffer.data(), i) != playerId) continue;
                    uintptr_t id = at + i;
                    if (id < kPlayerId + 0x10000) continue;
                    uintptr_t block = id - kPlayerId;
                    if (exclusions.Overlaps(block, block + kBlockSize)) continue;
                    uint8_t raw[kBlockSize];
                    if (mem::SafeRead(block, raw, sizeof(raw)) != sizeof(raw)) continue;
                    State s;
                    if (!Parse(raw, playerId, s)) continue;
                    MEMORY_BASIC_INFORMATION blockInfo;
                    if (VirtualQuery(reinterpret_cast<void*>(block + kClubFavor), &blockInfo, sizeof(blockInfo)) != sizeof(blockInfo) ||
                        !mem::IsScannable(blockInfo))
                        continue;
                    uint64_t owner0 = 0;
                    bool vt = block >= kOwnerToBlock && mem::SafeRead(block - kOwnerToBlock, &owner0, 8) == 8 && owner0 >= image && owner0 < imageEnd;
                    Hit h;
                    h.block.address = block;
                    h.block.allocationBase = reinterpret_cast<uintptr_t>(blockInfo.AllocationBase);
                    h.block.state = s;
                    h.ownerVtable = vt;
                    h.owner0 = owner0;
                    hits.push_back(h);
                }
                at += got == want ? want : std::max<size_t>(4096, (got + 4095) & ~size_t(4095));
            }
        }
        address = end;
    }
    for (const Hit& h : hits)
        Log("coachfavor: кандидат %llX клуб %d/%d статус %d сборная %d статус %d владелец[0]=%llX%s",
            static_cast<unsigned long long>(h.block.address), h.block.state.club, h.block.state.ClubTarget(), h.block.state.clubStatus,
            h.block.state.national, h.block.state.nationalStatus, static_cast<unsigned long long>(h.owner0),
            h.ownerVtable ? (" (RVA " + std::to_string(h.owner0 - image) + ")").c_str() : "");
    if (hits.empty()) return "Поддержка тренера не найдена. Загрузите карьеру игрока и дождитесь главного меню карьеры.";
    if (hits.size() > 1) {
        // Несколько похожих блоков: оставляем те, что лежат в объекте с vtable из образа игры.
        std::vector<Hit> owned;
        for (const Hit& h : hits)
            if (h.ownerVtable) owned.push_back(h);
        if (owned.size() != 1)
            return "Найдено несколько похожих записей поддержки (" + std::to_string(hits.size()) + "). Запись отменена, чтобы не задеть чужие данные.";
        hits = owned;
    }
    out = hits.front().block;
    return {};
}

bool Refresh(Block& block)
{
    uint8_t raw[kBlockSize];
    if (block.address == 0 || mem::SafeRead(block.address, raw, sizeof(raw)) != sizeof(raw)) return false;
    MEMORY_BASIC_INFORMATION info;
    if (VirtualQuery(reinterpret_cast<void*>(block.address + kClubFavor), &info, sizeof(info)) != sizeof(info) ||
        reinterpret_cast<uintptr_t>(info.AllocationBase) != block.allocationBase)
        return false;
    return Parse(raw, block.state.playerId, block.state);
}

std::string Raise(Block& block, std::vector<std::string>& changes)
{
    uint8_t raw[kBlockSize];
    if (block.address == 0 || mem::SafeRead(block.address, raw, sizeof(raw)) != sizeof(raw)) return "Память блока поддержки недоступна.";
    State s;
    if (!Parse(raw, block.state.playerId, s)) return "Блок поддержки изменился или переехал. Нажмите «Найти».";
    block.state = s;

    uint8_t want[kBlockSize];
    std::memcpy(want, raw, sizeof(raw));
    auto raise16 = [&](size_t at, int before, int target, const char* name) {
        if (before >= target) return;
        int16_t v = static_cast<int16_t>(target);
        std::memcpy(want + at, &v, 2);
        changes.push_back(std::string(name) + "=" + std::to_string(before) + ">" + std::to_string(target));
    };
    auto raise8 = [&](size_t at, int before, int target, const char* name) {
        if (before >= target) return;
        want[at] = static_cast<uint8_t>(target);
        changes.push_back(std::string(name) + "=" + std::to_string(before) + ">" + std::to_string(target));
    };
    raise16(kClubFavor, s.club, s.ClubTarget(), "CLUB");
    raise8(kClubStatus, s.clubStatus, kStartingStatus, "CLUB_STATUS");
    if (s.InNational()) {
        raise16(kNationalFavor, s.national, s.NationalTarget(), "NATIONAL");
        raise8(kNationalStatus, s.nationalStatus, kStartingStatus, "NATIONAL_STATUS");
    }
    for (size_t at : {kClubFavor, kClubStatus}) {
        int32_t before = I32(raw, at), after = I32(want, at);
        if (before == after) continue;
        mem::WriteResult w = mem::GuardedWriteInt32(block.address + at, block.allocationBase, before, after);
        if (w != mem::WriteResult::Ok) {
            Refresh(block);
            return mem::Describe(w);
        }
    }
    Refresh(block);
    return {};
}

} // namespace fc::cf
