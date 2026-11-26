#include "playstyles.h"
#include "memory.h"
#include "skillpoints.h"

#include <algorithm>
#include <cstring>

namespace fc::ps {
namespace {

constexpr const char* kSupportedVersion = "27.0.9318658.0";

size_t InProcessRead(uintptr_t address, void* out, size_t size) { return mem::SafeRead(address, out, size); }

void Require(bool ok, const std::string& message)
{
    if (!ok) throw db::Error(message);
}

} // namespace

std::string Masks::Text() const
{
    return std::to_string(trait1) + "/" + std::to_string(trait2) + " " + std::to_string(icon1) + "/" + std::to_string(icon2);
}

std::unique_ptr<Session> Session::Open()
{
    const std::string version = sp::GameVersion();
    Require(version == kSupportedVersion, "Стили игры рассчитаны на FC27.exe " + std::string(kSupportedVersion) + ", запущена " + version + ".");
    auto database = std::make_unique<db::Database>(InProcessRead, reinterpret_cast<uintptr_t>(GetModuleHandleW(nullptr)));
    return std::unique_ptr<Session>(new Session(std::move(database)));
}

Session::Session(std::unique_ptr<db::Database> database) : db_(std::move(database))
{
    players_ = db_->Load("players", {"playerid", "overallrating", "TRAIT1", "TRAIT2", "IconTrait1", "IconTrait2"});
    created_ = db_->Load("createplayer", {"create_playerid"});
    bits1_ = players_.At("TRAIT1").depth;
    bits2_ = players_.At("TRAIT2").depth;
    Require(bits1_ == players_.At("IconTrait1").depth && bits2_ == players_.At("IconTrait2").depth,
            "Разрядность масок стилей не совпадает с разрядностью «плюс»-версий.");
    Require(bits1_ >= 8 && bits1_ <= 31 && bits2_ >= 8 && bits2_ <= 31, "Разрядность масок стилей не распознана.");
    for (const char* f : {"TRAIT1", "TRAIT2", "IconTrait1", "IconTrait2"})
        Require(players_.At(f).type == 3 && players_.At(f).bias == 0, "Поле стилей не распознано.");
}

Masks Session::ReadMasks(const std::vector<uint8_t>& row) const
{
    Masks m;
    m.trait1 = db_->Value(players_, row, "TRAIT1");
    m.trait2 = db_->Value(players_, row, "TRAIT2");
    m.icon1 = db_->Value(players_, row, "IconTrait1");
    m.icon2 = db_->Value(players_, row, "IconTrait2");
    return m;
}

std::vector<int> Session::CreatedPlayers() const
{
    db_->Validate();
    db_->Check(created_);
    std::vector<int> ids;
    for (const auto& r : db_->Rows(created_)) {
        int id = db_->Value(created_, r.bytes, "create_playerid");
        if (id > 0 && std::find(ids.begin(), ids.end(), id) == ids.end()) ids.push_back(id);
    }
    return ids;
}

Player Session::Read(int id) const
{
    db_->Validate();
    db_->Check(players_);
    db::Row row;
    Require(db_->FindRow(players_, "playerid", id, row), "Игрок " + std::to_string(id) + " в базе не найден.");
    Require((row.address & 3) == 0 && (players_.stride & 3) == 0, "Строка игрока не выровнена.");
    Player p;
    p.id = id;
    p.rowAddress = row.address;
    p.overall = db_->Value(players_, row.bytes, "overallrating");
    p.masks = ReadMasks(row.bytes);
    MEMORY_BASIC_INFORMATION info;
    Require(VirtualQuery(reinterpret_cast<void*>(row.address), &info, sizeof(info)) == sizeof(info) && mem::IsScannable(info),
            "Память строки игрока недоступна для записи.");
    p.allocationBase = reinterpret_cast<uintptr_t>(info.AllocationBase);
    return p;
}

bool Session::Refresh(Player& p) const
{
    try {
        db_->Validate();
        db_->Check(players_);
        std::vector<uint8_t> row = db_->ReadRow(players_, p.rowAddress);
        if (db_->Value(players_, row, "playerid") != p.id) return false;
        p.masks = ReadMasks(row);
        p.overall = db_->Value(players_, row, "overallrating");
        return true;
    } catch (const db::Error&) {
        return false;
    }
}

std::string Session::Apply(Player& p, const Masks& want) const
{
    try {
        db_->Validate();
        db_->Check(players_);
        std::vector<uint8_t> before = db_->ReadRow(players_, p.rowAddress);
        if (db_->Value(players_, before, "playerid") != p.id) return "Строка игрока переехала. Нажмите «Найти игрока».";
        std::vector<uint8_t> after = before;
        db::WritePacked(after, players_.At("TRAIT1"), want.trait1);
        db::WritePacked(after, players_.At("TRAIT2"), want.trait2);
        db::WritePacked(after, players_.At("IconTrait1"), want.icon1);
        db::WritePacked(after, players_.At("IconTrait2"), want.icon2);
        std::string errors;
        for (size_t i = 0; i + 4 <= after.size(); i += 4) {
            int32_t oldWord, newWord;
            std::memcpy(&oldWord, before.data() + i, 4);
            std::memcpy(&newWord, after.data() + i, 4);
            if (oldWord == newWord) continue;
            mem::WriteResult w = mem::GuardedWriteInt32(p.rowAddress + i, p.allocationBase, oldWord, newWord);
            if (w != mem::WriteResult::Ok) { errors = mem::Describe(w); break; }
        }
        Refresh(p);
        if (!errors.empty()) return errors;
        if (p.masks != want) return "Игра сразу изменила стили. Повторите применение.";
        return {};
    } catch (const db::Error& e) {
        return e.what();
    }
}

int CreatedPlayerId()
{
    try {
        std::vector<int> ids = Session::Open()->CreatedPlayers();
        return ids.empty() ? 0 : ids.front();
    } catch (...) {
        return 0;
    }
}

} // namespace fc::ps
