#include "skillpoints.h"
#include "log.h"
#include "memory.h"
#include "sp_layout.h"

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <string_view>
#include <vector>

namespace fc::sp {
namespace {

constexpr const char* kUnknown = "неизвестно";

size_t Align4(size_t v) { return (v + 3) & ~size_t{3}; }

// Узел VS_VERSIONINFO: wLength, wValueLength, wType, szKey, выравнивание, Value, выравнивание, Children.
struct Node {
    std::wstring_view key;
    const uint8_t* value = nullptr;
    size_t valueBytes = 0;
    const uint8_t* children = nullptr;
    size_t childrenBytes = 0;
    size_t length = 0;
};

bool ParseNode(const uint8_t* p, size_t available, Node& node)
{
    if (available < 6) return false;
    WORD length, valueLength, type;
    memcpy(&length, p, 2);
    memcpy(&valueLength, p + 2, 2);
    memcpy(&type, p + 4, 2);
    if (length < 6 || length > available) return false;
    auto* key = reinterpret_cast<const wchar_t*>(p + 6);
    size_t maxChars = (length - 6) / 2, keyChars = 0;
    while (keyChars < maxChars && key[keyChars] != L'\0') ++keyChars;
    if (keyChars == maxChars) return false;
    node.key = std::wstring_view(key, keyChars);
    size_t valueAt = Align4(6 + (keyChars + 1) * 2);
    size_t valueBytes = type == 1 ? valueLength * size_t{2} : valueLength;
    if (valueAt > length) valueAt = length;
    if (valueAt + valueBytes > length) valueBytes = length - valueAt;
    node.value = p + valueAt;
    node.valueBytes = valueBytes;
    size_t childrenAt = std::min<size_t>(Align4(valueAt + valueBytes), length);
    node.children = p + childrenAt;
    node.childrenBytes = length - childrenAt;
    node.length = length;
    return true;
}

template <class F> void ForEachChild(const Node& parent, F&& visit)
{
    for (size_t at = 0; at < parent.childrenBytes;) {
        Node child;
        if (!ParseNode(parent.children + at, parent.childrenBytes - at, child)) return;
        visit(child);
        at += Align4(child.length);
    }
}

// StringFileInfo\<таблица>\ProductVersion — то же, что FileVersionInfo.ProductVersion в .NET
// (третья часть "27.0.9227162.0" не помещается в 16-битные поля VS_FIXEDFILEINFO).
std::string StringProductVersion(const uint8_t* data, size_t size)
{
    Node root;
    if (!ParseNode(data, size, root)) return {};
    std::string found;
    ForEachChild(root, [&](const Node& info) {
        if (info.key != L"StringFileInfo") return;
        ForEachChild(info, [&](const Node& table) {
            ForEachChild(table, [&](const Node& entry) {
                if (!found.empty() || entry.key != L"ProductVersion") return;
                auto* text = reinterpret_cast<const wchar_t*>(entry.value);
                size_t chars = 0, maxChars = entry.valueBytes / 2;
                while (chars < maxChars && text[chars] != L'\0') ++chars;
                std::wstring value(text, chars);
                size_t first = value.find_first_not_of(L' '), last = value.find_last_not_of(L' ');
                if (first != std::wstring::npos) found = Narrow(value.substr(first, last - first + 1));
            });
        });
    });
    return found;
}

std::string FixedProductVersion(const uint8_t* data, size_t size)
{
    for (size_t offset = 0; offset + sizeof(VS_FIXEDFILEINFO) <= size; offset += 4) {
        VS_FIXEDFILEINFO info;
        memcpy(&info, data + offset, sizeof(info));
        if (info.dwSignature != 0xFEEF04BD) continue;
        char text[64];
        _snprintf_s(text, sizeof(text), _TRUNCATE, "%u.%u.%u.%u", HIWORD(info.dwProductVersionMS), LOWORD(info.dwProductVersionMS),
                    HIWORD(info.dwProductVersionLS), LOWORD(info.dwProductVersionLS));
        return text;
    }
    return {};
}

// Ресурс RT_VERSION главного модуля разбирается вручную: version.dll не используется,
// потому что в папке игры лежит чужой прокси version.dll.
std::string ReadProductVersion()
{
    HMODULE module = GetModuleHandleW(nullptr);
    HRSRC resource = FindResourceW(module, MAKEINTRESOURCEW(1 /* VS_VERSION_INFO */), MAKEINTRESOURCEW(16 /* RT_VERSION */));
    if (!resource) return kUnknown;
    HGLOBAL loaded = LoadResource(module, resource);
    size_t size = SizeofResource(module, resource);
    auto* data = static_cast<const uint8_t*>(loaded ? LockResource(loaded) : nullptr);
    if (!data || size == 0) return kUnknown;
    std::string version = StringProductVersion(data, size);
    if (version.empty()) version = FixedProductVersion(data, size);
    return version.empty() ? kUnknown : version;
}

} // namespace

std::string GameVersion()
{
    static const std::string version = ReadProductVersion();
    return version;
}

namespace {

constexpr const char* kSupportedVersion = "27.0.9318658.0";

struct CodeGuard { uintptr_t rva; const uint8_t* bytes; size_t size; const char* what; };

// lea rax,[rdi+0x10] ; mov rcx,rbx — адрес поля mAvailableAPs в сериализаторе ArchetypeData (147F20EEC).
const uint8_t kGuardApsField[] = {0x48, 0x8D, 0x47, 0x10, 0x48, 0x8B, 0xCB};
// lea rcx,[rdi+0x7D0] ; call 147F20EEC — запись лежит во владельце по +0x7D0 (147F378D0).
const uint8_t kGuardOwnerOffset[] = {0x48, 0x8D, 0x8F, 0xD0, 0x07, 0x00, 0x00, 0xE8};

bool CheckGuards(uintptr_t image, std::string& why)
{
    const CodeGuard guards[] = {
        {0x7F20FDD, kGuardApsField, sizeof(kGuardApsField), "поле mAvailableAPs"},
        {0x7F379A1, kGuardOwnerOffset, sizeof(kGuardOwnerOffset), "смещение записи 0x7D0"},
    };
    for (const auto& g : guards) {
        uint8_t buf[16] = {};
        if (mem::SafeRead(image + g.rva, buf, g.size) != g.size || std::memcmp(buf, g.bytes, g.size) != 0) {
            why = std::string("код игры не совпал с профилем (") + g.what + ")";
            return false;
        }
    }
    // lea rax,[rip+disp] у 147F20FEC должен указывать на строку "mAvailableAPs".
    uint8_t lea[7] = {};
    if (mem::SafeRead(image + 0x7F20FEC, lea, sizeof(lea)) != sizeof(lea) || lea[0] != 0x48 || lea[1] != 0x8D || lea[2] != 0x05) {
        why = "код игры не совпал с профилем (ссылка на имя поля)";
        return false;
    }
    int32_t disp;
    std::memcpy(&disp, lea + 3, 4);
    char name[14] = {};
    uintptr_t text = image + 0x7F20FEC + 7 + static_cast<intptr_t>(disp);
    if (mem::SafeRead(text, name, sizeof(name)) != sizeof(name) || std::memcmp(name, "mAvailableAPs", 14) != 0) {
        why = "код игры не совпал с профилем (имя поля mAvailableAPs)";
        return false;
    }
    // Первая ячейка vtable владельца должна указывать в образ.
    uint64_t slot0 = 0;
    if (mem::SafeRead(image + kOwnerVtableRva, &slot0, 8) != 8 || slot0 < image || slot0 >= image + 0x20000000) {
        why = "vtable владельца не найдена в образе";
        return false;
    }
    return true;
}

} // namespace

AutoResult AutoFind()
{
    AutoResult result;
    const std::string version = GameVersion();
    if (version != kSupportedVersion) {
        result.reason = "Автопоиск рассчитан на FC27.exe " + std::string(kSupportedVersion) + ", запущена " + version + ". Используйте ручной поиск.";
        return result;
    }
    const uintptr_t image = reinterpret_cast<uintptr_t>(GetModuleHandleW(nullptr));
    std::string why;
    if (!CheckGuards(image, why)) {
        result.reason = "Автопоиск отключён: " + why + ". Используйте ручной поиск.";
        Log("AutoFind: %s", why.c_str());
        return result;
    }

    const uint64_t vtable = image + kOwnerVtableRva, second = image + kOwnerSecondVtableRva;
    struct Hit { uintptr_t owner, allocationBase; ArchetypeRecord rec; };
    std::vector<Hit> hits;
    size_t owners = 0;
    std::vector<uint8_t> buffer(1 << 20);
    // Буфер чтения (приватная куча оверлея) содержит копии памяти игры — такие совпадения отбрасываются.
    const mem::Exclusions exclusions = mem::WithCurrentThreadStack(mem::CollectExclusions(nullptr));
    MEMORY_BASIC_INFORMATION info;
    for (uintptr_t address = 0; VirtualQuery(reinterpret_cast<void*>(address), &info, sizeof(info)) == sizeof(info);) {
        uintptr_t base = reinterpret_cast<uintptr_t>(info.BaseAddress), end = base + info.RegionSize;
        if (end <= address) break;
        if (mem::IsScannable(info)) {
            for (uintptr_t at = base; at < end;) {
                size_t want = static_cast<size_t>(std::min<uintptr_t>(buffer.size(), end - at));
                size_t got = mem::SafeRead(at, buffer.data(), want) & ~size_t(7);
                for (size_t i = 0; i + 8 <= got; i += 8) {
                    uint64_t q;
                    std::memcpy(&q, buffer.data() + i, 8);
                    if (q != vtable) continue;
                    ++owners;
                    uintptr_t owner = at + i;
                    if (exclusions.Overlaps(owner, owner + kOwnerToRecord + kRecordSize)) continue;
                    uint64_t q2 = 0;
                    uint8_t raw[kRecordSize];
                    if (mem::SafeRead(owner + 0x10, &q2, 8) != 8 || q2 != second) continue;
                    if (mem::SafeRead(owner + kOwnerToRecord, raw, sizeof(raw)) != sizeof(raw)) continue;
                    ArchetypeRecord rec = ReadRecord(raw);
                    if (!PlausibleRecord(rec, owner + kOwnerToRecord)) continue;
                    MEMORY_BASIC_INFORMATION recInfo;
                    if (VirtualQuery(reinterpret_cast<void*>(owner + kOwnerToRecord + kRecordAvailableAPs), &recInfo, sizeof(recInfo)) != sizeof(recInfo) || !mem::IsScannable(recInfo)) continue;
                    hits.push_back({owner, reinterpret_cast<uintptr_t>(recInfo.AllocationBase), rec});
                }
                at += got == want ? want : std::max<size_t>(4096, (got + 4095) & ~size_t(4095));
            }
        }
        address = end;
    }
    Log("AutoFind: владельцев с vtable %zu, подходящих записей %zu", owners, hits.size());
    if (hits.empty()) {
        result.reason = "Данные развития не найдены. Загрузите карьеру игрока, откройте экран развития и повторите.";
        return result;
    }
    if (hits.size() != 1) {
        result.reason = "Найдено несколько кандидатов (" + std::to_string(hits.size()) + "). Используйте ручной поиск.";
        return result;
    }
    const Hit& h = hits.front();
    Location loc;
    loc.address = h.owner + kOwnerToRecord + kRecordAvailableAPs;
    loc.allocationBase = h.allocationBase;
    loc.role = "mAvailableAPs: архетип " + std::to_string(h.rec.id) + ", уровень " + std::to_string(h.rec.level) +
               ", XP " + std::to_string(h.rec.xp) + ", всего получено " + std::to_string(h.rec.totalGainedAPs);
    result.locations.push_back(loc);
    result.value = h.rec.availableAPs;
    result.supported = true;
    result.reason = "Найдено: " + loc.role + ".";
    char line[160];
    snprintf(line, sizeof(line), "AutoFind: запись %llX, очки %d", static_cast<unsigned long long>(h.owner + kOwnerToRecord), h.rec.availableAPs);
    Log("%s", line);
    return result;
}

} // namespace fc::sp
