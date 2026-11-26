#include "settings.h"
#include "../core/log.h"

#include <climits>
#include <fstream>
#include <map>
#include <mutex>

namespace fc::overlay::settings {
namespace {

// g_lock — короткий замок значений (его берут Tick-и каждый кадр); g_fileLock — запись файла.
// Файл пишется без g_lock, поэтому медленный диск или антивирус не задерживают кадр игры.
std::mutex g_lock, g_fileLock;
std::map<std::string, std::string> g_values;
bool g_loaded = false;          // файл прочитан или его нет
ULONGLONG g_nextLoadTry = 0;    // файл есть, но не открылся: следующая попытка не раньше (не трогать диск каждый кадр)
bool g_dirty = false;           // есть изменения, которые ещё не попали в файл (файл был занят)
ULONGLONG g_nextFlushTry = 0;
unsigned g_version = 0;         // растёт при каждом изменении; запись старого снимка не затирает новый
unsigned g_written = 0;
constexpr ULONGLONG kRetryMs = 2000;

std::wstring Path() { return LogDirectory() + L"\\overlay-settings.ini"; }

// Под g_lock. Если файл есть, но не открылся (занят), значения не считаются загруженными: попытка повторится,
// а запись файла до успешного чтения не делается, чтобы не потерять сохранённое другими вкладками.
void LoadLocked()
{
    if (g_loaded) return;
    const ULONGLONG now = GetTickCount64();
    if (now < g_nextLoadTry) return;
    g_nextLoadTry = now + kRetryMs;
    const std::wstring path = Path();
    std::ifstream in(path, std::ios::binary);
    if (!in) {
        DWORD attributes = GetFileAttributesW(path.c_str());
        DWORD error = GetLastError();
        if (attributes == INVALID_FILE_ATTRIBUTES && (error == ERROR_FILE_NOT_FOUND || error == ERROR_PATH_NOT_FOUND)) g_loaded = true;
        return;
    }
    std::map<std::string, std::string> fromFile;
    std::string line;
    bool first = true;
    while (std::getline(in, line)) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        if (first && line.size() >= 3 && static_cast<unsigned char>(line[0]) == 0xEF && static_cast<unsigned char>(line[1]) == 0xBB &&
            static_cast<unsigned char>(line[2]) == 0xBF)
            line.erase(0, 3);
        first = false;
        if (line.empty() || line[0] == '#' || line[0] == ';') continue;
        size_t eq = line.find('=');
        if (eq == std::string::npos || eq == 0) continue;
        fromFile[line.substr(0, eq)] = line.substr(eq + 1);
    }
    // Значения, изменённые до успешного чтения, важнее прочитанных.
    for (auto& [key, value] : g_values) fromFile[key] = value;
    g_values = std::move(fromFile);
    g_loaded = true;
}

// true — снимок записан (или уже записан более новый).
bool WriteFile(const std::map<std::string, std::string>& values, unsigned version)
{
    std::lock_guard<std::mutex> file(g_fileLock);
    if (version <= g_written) return true;   // уже записан более новый снимок
    const std::wstring path = Path(), temp = path + L".tmp";
    {
        std::ofstream out(temp, std::ios::binary | std::ios::trunc);
        if (!out) { Log("settings: не удалось записать %s", Narrow(temp).c_str()); return false; }
        out << "# FC 27 Live Editor: удержания, которые включаются сами после загрузки карьеры\r\n";
        for (const auto& [key, value] : values) out << key << '=' << value << "\r\n";
        if (!out.flush()) { Log("settings: ошибка записи %s", Narrow(temp).c_str()); return false; }
    }
    if (!MoveFileExW(temp.c_str(), path.c_str(), MOVEFILE_REPLACE_EXISTING)) {
        Log("settings: не удалось заменить %s (ошибка %lu)", Narrow(path).c_str(), GetLastError());
        return false;
    }
    g_written = version;
    return true;
}

// Записать снимок вне g_lock; при неудаче изменения остаются помеченными и пишутся повторно не чаще раза в 2 с.
void Flush(const std::map<std::string, std::string>& snapshot, unsigned version)
{
    const bool ok = WriteFile(snapshot, version);
    std::lock_guard<std::mutex> guard(g_lock);
    if (ok) { if (version == g_version) g_dirty = false; }
    else { g_dirty = true; g_nextFlushTry = GetTickCount64() + kRetryMs; }
}

} // namespace

std::string Get(const std::string& key, const std::string& fallback)
{
    std::string result;
    std::map<std::string, std::string> snapshot;
    unsigned version = 0;
    {
        std::lock_guard<std::mutex> guard(g_lock);
        LoadLocked();
        auto it = g_values.find(key);
        result = it == g_values.end() ? fallback : it->second;
        // Изменения, которые не удалось записать раньше (файл был занят), — повторная попытка раз в 2 с.
        const ULONGLONG now = GetTickCount64();
        if (!g_dirty || !g_loaded || now < g_nextFlushTry) return result;
        g_nextFlushTry = now + kRetryMs;
        snapshot = g_values;
        version = g_version;
    }
    Flush(snapshot, version);
    return result;
}

int GetInt(const std::string& key, int fallback)
{
    std::string text = Get(key);
    if (text.empty()) return fallback;
    try {
        size_t used = 0;
        long long v = std::stoll(text, &used, 10);
        if (used != text.size() || v < INT_MIN || v > INT_MAX) return fallback;
        return static_cast<int>(v);
    } catch (...) {
        return fallback;
    }
}

bool GetBool(const std::string& key) { return GetInt(key, 0) != 0; }

void SetMany(std::initializer_list<std::pair<std::string, std::string>> values)
{
    std::map<std::string, std::string> snapshot;
    unsigned version = 0;
    {
        std::lock_guard<std::mutex> guard(g_lock);
        LoadLocked();
        bool changed = false;
        for (const auto& [key, value] : values) {
            auto it = g_values.find(key);
            if (it != g_values.end() && it->second == value) continue;
            g_values[key] = value;
            changed = true;
        }
        if (!changed) return;
        version = ++g_version;
        g_dirty = true;
        if (!g_loaded) { Log("settings: файл настроек занят, изменение будет записано, когда он освободится"); return; }
        snapshot = g_values;
    }
    Flush(snapshot, version);
}

void Set(const std::string& key, const std::string& value) { SetMany({{key, value}}); }
void SetInt(const std::string& key, int value) { Set(key, std::to_string(value)); }
void SetBool(const std::string& key, bool value) { Set(key, value ? "1" : "0"); }

} // namespace fc::overlay::settings
