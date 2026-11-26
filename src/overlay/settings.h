// Настройки оверлея между запусками игры: overlay-settings.ini рядом с DLL, строки "ключ=значение" (UTF-8).
// Здесь хранится, какие удержания были включены и с какими значениями, чтобы при следующем запуске
// оверлей сам нашёл данные карьеры и включил их снова (автовключение).
#pragma once
#include <initializer_list>
#include <string>
#include <utility>
#include <windows.h>

namespace fc::overlay::settings {

std::string Get(const std::string& key, const std::string& fallback = {});
int GetInt(const std::string& key, int fallback);
bool GetBool(const std::string& key);
// Меняет значение и сразу сохраняет файл (через временный файл и замену). Потокобезопасно; файл пишется
// без замка значений, поэтому Get из кадра не ждёт диск. Если значение не изменилось, файл не трогается.
void Set(const std::string& key, const std::string& value);
void SetMany(std::initializer_list<std::pair<std::string, std::string>> values);   // несколько ключей одной записью файла
void SetInt(const std::string& key, int value);
void SetBool(const std::string& key, bool value);

// Пауза между попытками автовключения: 10 с после неудачи, дальше вдвое дольше, но не больше 2 минут.
// Пока карьера не загружена, полный поиск по памяти не запускается вовсе (см. CareerLoaded у страниц).
// После kMaxFailures неудач подряд (поиск не нашёл данные или найденное сразу потерялось) автовключение
// в этом сеансе сдаётся: GaveUp() == true до Reset() (ручной поиск, End и повторное включение).
class Retry {
public:
    bool Due(ULONGLONG now) const { return !GaveUp() && now >= next_; }
    bool GaveUp() const { return failures_ >= kMaxFailures; }
    void Failed(ULONGLONG now)
    {
        ++failures_;
        delay_ = delay_ == 0 ? kFirstMs : (delay_ * 2 > kMaxMs ? kMaxMs : delay_ * 2);
        next_ = now + delay_;
    }
    void Wait(ULONGLONG now, ULONGLONG ms) { next_ = now + ms; }   // без увеличения паузы (например, карьера ещё не загружена)
    void Succeeded() { failures_ = 0; }                            // данные удержались долго: счётчик неудач с нуля
    void Reset() { delay_ = 0; next_ = 0; failures_ = 0; }

private:
    static constexpr ULONGLONG kFirstMs = 10000, kMaxMs = 120000;
    static constexpr int kMaxFailures = 6;
    ULONGLONG delay_ = 0, next_ = 0;
    int failures_ = 0;
};

} // namespace fc::overlay::settings
