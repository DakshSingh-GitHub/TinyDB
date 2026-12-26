#include "tinydb/common/types.hpp"

#include <algorithm>
#include <array>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <iomanip>
#include <random>
#include <sstream>
#if defined(__APPLE__)
#include <stdlib.h>
#endif

namespace tinydb {

namespace {

inline constexpr int64_t kMicrosPerSecond = 1'000'000LL;
inline constexpr int64_t kMicrosPerDay = 86'400LL * kMicrosPerSecond;

constexpr bool is_leap_year(int year) noexcept
{
    return (year % 4 == 0 && year % 100 != 0) || (year % 400 == 0);
}

constexpr int days_in_month(int year, int month) noexcept
{
    switch (month) {
    case 1: case 3: case 5: case 7: case 8: case 10: case 12:
        return 31;
    case 4: case 6: case 9: case 11:
        return 30;
    case 2:
        return is_leap_year(year) ? 29 : 28;
    default:
        return 0;
    }
}

// Howard Hinnant's civil-to-days algorithm (days since 1970-01-01).
constexpr int32_t days_from_civil(int y, unsigned m, unsigned d) noexcept
{
    y -= (m <= 2) ? 1 : 0;
    const int era = (y >= 0 ? y : y - 399) / 400;
    const unsigned yoe = static_cast<unsigned>(y - era * 400);
    const unsigned doy = (153 * (m + (m > 2 ? static_cast<unsigned>(-3) : 9)) + 2) / 5 + d - 1;
    const unsigned doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
    return static_cast<int32_t>(era * 146097 + static_cast<int>(doe) - 719468);
}

// Howard Hinnant's days-to-civil algorithm.
constexpr void civil_from_days(int32_t z, int& y, unsigned& m, unsigned& d) noexcept
{
    const int64_t zz = static_cast<int64_t>(z) + 719468;
    const int64_t era = (zz >= 0 ? zz : zz - 146096) / 146097;
    const unsigned doe = static_cast<unsigned>(zz - era * 146097);
    const unsigned yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365;
    const int64_t yy = static_cast<int64_t>(yoe) + era * 400;
    const unsigned doy = doe - (365 * yoe + yoe / 4 - yoe / 100);
    const unsigned mp = (5 * doy + 2) / 153;
    d = doy - (153 * mp + 2) / 5 + 1;
    m = mp + (mp < 10 ? 3 : static_cast<unsigned>(-9));
    y = static_cast<int>(yy + (m <= 2 ? 1 : 0));
}

bool parse_fixed_uint(std::string_view sv, std::size_t pos, std::size_t len, int& out) noexcept
{
    if (pos + len > sv.size()) {
        return false;
    }
    int val = 0;
    for (std::size_t i = 0; i < len; ++i) {
        const char c = sv[pos + i];
        if (c < '0' || c > '9') {
            return false;
        }
        val = val * 10 + (c - '0');
    }
    out = val;
    return true;
}

int hex_nibble(char c) noexcept
{
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return 10 + (c - 'a');
    if (c >= 'A' && c <= 'F') return 10 + (c - 'A');
    return -1;
}

class JsonValidator {
public:
    static constexpr std::size_t MAX_DEPTH = 128;

    explicit JsonValidator(std::string_view s) noexcept : s_(s) {}

    bool validate() noexcept
    {
        skip_ws();
        if (!parse_value(0)) {
            return false;
        }
        skip_ws();
        return pos_ == s_.size();
    }

private:
    void skip_ws() noexcept
    {
        while (pos_ < s_.size()) {
            const char c = s_[pos_];
            if (c == ' ' || c == '\t' || c == '\r' || c == '\n') {
                ++pos_;
            } else {
                break;
            }
        }
    }

    bool parse_value(std::size_t depth) noexcept
    {
        if (depth > MAX_DEPTH || pos_ >= s_.size()) {
            return false;
        }
        skip_ws();
        if (pos_ >= s_.size()) {
            return false;
        }
        const char c = s_[pos_];
        if (c == '"') return parse_string();
        if (c == '{') return parse_object(depth + 1);
        if (c == '[') return parse_array(depth + 1);
        if (c == 't') return match_literal("true");
        if (c == 'f') return match_literal("false");
        if (c == 'n') return match_literal("null");
        if (c == '-' || (c >= '0' && c <= '9')) return parse_number();
        return false;
    }

    bool match_literal(std::string_view lit) noexcept
    {
        if (s_.substr(pos_, lit.size()) != lit) {
            return false;
        }
        pos_ += lit.size();
        return true;
    }

    bool parse_string() noexcept
    {
        if (pos_ >= s_.size() || s_[pos_] != '"') {
            return false;
        }
        ++pos_;
        while (pos_ < s_.size()) {
            const unsigned char ch = static_cast<unsigned char>(s_[pos_++]);
            if (ch == '"') {
                return true;
            }
            if (ch < 0x20U) {
                return false;
            }
            if (ch == '\\') {
                if (pos_ >= s_.size()) {
                    return false;
                }
                const char esc = s_[pos_++];
                switch (esc) {
                case '"': case '\\': case '/': case 'b': case 'f': case 'n': case 'r': case 't':
                    break;
                case 'u':
                    if (pos_ + 4 > s_.size()) {
                        return false;
                    }
                    for (int i = 0; i < 4; ++i) {
                        if (hex_nibble(s_[pos_++]) < 0) {
                            return false;
                        }
                    }
                    break;
                default:
                    return false;
                }
            }
        }
        return false;
    }

    bool parse_number() noexcept
    {
        if (pos_ < s_.size() && s_[pos_] == '-') {
            ++pos_;
        }
        if (pos_ >= s_.size()) {
            return false;
        }
        if (s_[pos_] == '0') {
            ++pos_;
        } else if (s_[pos_] >= '1' && s_[pos_] <= '9') {
            ++pos_;
            while (pos_ < s_.size() && s_[pos_] >= '0' && s_[pos_] <= '9') {
                ++pos_;
            }
        } else {
            return false;
        }
        if (pos_ < s_.size() && s_[pos_] == '.') {
            ++pos_;
            if (pos_ >= s_.size() || s_[pos_] < '0' || s_[pos_] > '9') {
                return false;
            }
            while (pos_ < s_.size() && s_[pos_] >= '0' && s_[pos_] <= '9') {
                ++pos_;
            }
        }
        if (pos_ < s_.size() && (s_[pos_] == 'e' || s_[pos_] == 'E')) {
            ++pos_;
            if (pos_ < s_.size() && (s_[pos_] == '+' || s_[pos_] == '-')) {
                ++pos_;
            }
            if (pos_ >= s_.size() || s_[pos_] < '0' || s_[pos_] > '9') {
                return false;
            }
            while (pos_ < s_.size() && s_[pos_] >= '0' && s_[pos_] <= '9') {
                ++pos_;
            }
        }
        return true;
    }

    bool parse_array(std::size_t depth) noexcept
    {
        ++pos_; // '['
        skip_ws();
        if (pos_ < s_.size() && s_[pos_] == ']') {
            ++pos_;
            return true;
        }
        while (true) {
            if (!parse_value(depth)) {
                return false;
            }
            skip_ws();
            if (pos_ >= s_.size()) {
                return false;
            }
            if (s_[pos_] == ']') {
                ++pos_;
                return true;
            }
            if (s_[pos_] != ',') {
                return false;
            }
            ++pos_;
        }
    }

    bool parse_object(std::size_t depth) noexcept
    {
        ++pos_; // '{'
        skip_ws();
        if (pos_ < s_.size() && s_[pos_] == '}') {
            ++pos_;
            return true;
        }
        while (true) {
            skip_ws();
            if (!parse_string()) {
                return false;
            }
            skip_ws();
            if (pos_ >= s_.size() || s_[pos_] != ':') {
                return false;
            }
            ++pos_;
            if (!parse_value(depth)) {
                return false;
            }
            skip_ws();
            if (pos_ >= s_.size()) {
                return false;
            }
            if (s_[pos_] == '}') {
                ++pos_;
                return true;
            }
            if (s_[pos_] != ',') {
                return false;
            }
            ++pos_;
        }
    }

    std::string_view s_;
    std::size_t pos_{0};
};

int compare_doubles(double a, double b) noexcept
{
    const bool a_nan = std::isnan(a);
    const bool b_nan = std::isnan(b);
    if (a_nan && b_nan) {
        return 0;
    }
    if (a_nan) {
        return -1;
    }
    if (b_nan) {
        return 1;
    }
    if (a < b) {
        return -1;
    }
    if (a > b) {
        return 1;
    }
    return 0;
}

} // namespace

DataType value_type(const Value& value) noexcept
{
    if (std::holds_alternative<std::monostate>(value)) return DataType::NULL_TYPE;
    if (std::holds_alternative<int64_t>(value)) return DataType::INT64;
    if (std::holds_alternative<double>(value)) return DataType::DOUBLE;
    if (std::holds_alternative<std::string>(value)) return DataType::VARCHAR;
    if (std::holds_alternative<bool>(value)) return DataType::BOOL;
    if (std::holds_alternative<BlobValue>(value)) return DataType::BLOB;
    if (std::holds_alternative<TimestampValue>(value)) return DataType::TIMESTAMP;
    if (std::holds_alternative<DateValue>(value)) return DataType::DATE;
    if (std::holds_alternative<JsonValue>(value)) return DataType::JSON;
    if (std::holds_alternative<NumericValue>(value)) return DataType::NUMERIC;
    return DataType::UUID;
}

bool is_null(const Value& value) noexcept
{
    return std::holds_alternative<std::monostate>(value);
}

std::optional<DateValue> parse_date(std::string_view text) noexcept
{
    while (!text.empty() && std::isspace(static_cast<unsigned char>(text.front())) != 0) {
        text.remove_prefix(1);
    }
    while (!text.empty() && std::isspace(static_cast<unsigned char>(text.back())) != 0) {
        text.remove_suffix(1);
    }
    if (text.size() != 10 || text[4] != '-' || text[7] != '-') {
        return std::nullopt;
    }
    int y = 0;
    int m = 0;
    int d = 0;
    if (!parse_fixed_uint(text, 0, 4, y) || !parse_fixed_uint(text, 5, 2, m) ||
        !parse_fixed_uint(text, 8, 2, d)) {
        return std::nullopt;
    }
    if (m < 1 || m > 12 || d < 1 || d > days_in_month(y, m)) {
        return std::nullopt;
    }
    return DateValue{days_from_civil(y, static_cast<unsigned>(m), static_cast<unsigned>(d))};
}

std::string format_date(DateValue date)
{
    int y = 0;
    unsigned m = 0;
    unsigned d = 0;
    civil_from_days(date.days_since_epoch, y, m, d);
    char buf[32];
    std::snprintf(buf, sizeof(buf), "%04d-%02u-%02u", y, m, d);
    return std::string(buf);
}

std::optional<TimestampValue> parse_timestamp(std::string_view text) noexcept
{
    while (!text.empty() && std::isspace(static_cast<unsigned char>(text.front())) != 0) {
        text.remove_prefix(1);
    }
    while (!text.empty() && std::isspace(static_cast<unsigned char>(text.back())) != 0) {
        text.remove_suffix(1);
    }
    if (text.size() < 10) {
        return std::nullopt;
    }
    auto date_opt = parse_date(text.substr(0, 10));
    if (!date_opt.has_value()) {
        return std::nullopt;
    }
    int64_t total_micros = static_cast<int64_t>(date_opt->days_since_epoch) * kMicrosPerDay;
    if (text.size() == 10) {
        return TimestampValue{total_micros};
    }
    if (text[10] != ' ' && text[10] != 'T' && text[10] != 't') {
        return std::nullopt;
    }
    std::string_view rest = text.substr(11);
    if (!rest.empty() && (rest.back() == 'Z' || rest.back() == 'z')) {
        rest.remove_suffix(1);
    }
    if (rest.size() < 8 || rest[2] != ':' || rest[5] != ':') {
        return std::nullopt;
    }
    int hh = 0;
    int mm = 0;
    int ss = 0;
    if (!parse_fixed_uint(rest, 0, 2, hh) || !parse_fixed_uint(rest, 3, 2, mm) ||
        !parse_fixed_uint(rest, 6, 2, ss)) {
        return std::nullopt;
    }
    if (hh < 0 || hh > 23 || mm < 0 || mm > 59 || ss < 0 || ss > 59) {
        return std::nullopt;
    }
    int64_t micros = 0;
    if (rest.size() > 8) {
        if (rest[8] != '.') {
            return std::nullopt;
        }
        std::string_view frac = rest.substr(9);
        if (frac.empty() || frac.size() > 9) {
            return std::nullopt;
        }
        int64_t scale = 100'000;
        for (char c : frac) {
            if (c < '0' || c > '9') {
                return std::nullopt;
            }
            if (scale > 0) {
                micros += static_cast<int64_t>(c - '0') * scale;
                scale /= 10;
            }
        }
    }
    total_micros += (static_cast<int64_t>(hh) * 3600LL + static_cast<int64_t>(mm) * 60LL +
                     static_cast<int64_t>(ss)) *
                        kMicrosPerSecond +
                    micros;
    return TimestampValue{total_micros};
}

std::string format_timestamp(TimestampValue ts)
{
    int64_t days = ts.micros_since_epoch / kMicrosPerDay;
    int64_t rem = ts.micros_since_epoch % kMicrosPerDay;
    if (rem < 0) {
        rem += kMicrosPerDay;
        --days;
    }
    const int64_t total_sec = rem / kMicrosPerSecond;
    const int64_t micros = rem % kMicrosPerSecond;
    const int hh = static_cast<int>(total_sec / 3600);
    const int mm = static_cast<int>((total_sec % 3600) / 60);
    const int ss = static_cast<int>(total_sec % 60);

    std::string out = format_date(DateValue{static_cast<int32_t>(days)});
    char buf[32];
    if (micros == 0) {
        std::snprintf(buf, sizeof(buf), " %02d:%02d:%02d", hh, mm, ss);
    } else {
        std::snprintf(buf, sizeof(buf), " %02d:%02d:%02d.%06lld", hh, mm, ss,
                      static_cast<long long>(micros));
    }
    out += buf;
    return out;
}

std::optional<BlobValue> parse_hex_blob(std::string_view hex)
{
    if (hex.size() >= 2 && hex[0] == '0' && (hex[1] == 'x' || hex[1] == 'X')) {
        hex.remove_prefix(2);
    }
    if ((hex.size() % 2) != 0) {
        return std::nullopt;
    }
    BlobValue out;
    out.data.reserve(hex.size() / 2);
    for (std::size_t i = 0; i < hex.size(); i += 2) {
        const int hi = hex_nibble(hex[i]);
        const int lo = hex_nibble(hex[i + 1]);
        if (hi < 0 || lo < 0) {
            return std::nullopt;
        }
        out.data.push_back(static_cast<uint8_t>((hi << 4) | lo));
    }
    return out;
}

std::string format_hex_blob(const BlobValue& blob)
{
    static constexpr char kHex[] = "0123456789abcdef";
    std::string out;
    out.reserve(2 + blob.data.size() * 2);
    out += "0x";
    for (uint8_t b : blob.data) {
        out.push_back(kHex[(b >> 4) & 0x0FU]);
        out.push_back(kHex[b & 0x0FU]);
    }
    return out;
}

bool is_valid_json(std::string_view text) noexcept
{
    JsonValidator validator(text);
    return validator.validate();
}

namespace {

#if defined(__SIZEOF_INT128__)
__extension__ using i128 = __int128;
__extension__ using u128 = unsigned __int128;

constexpr i128 num_to_i128(const NumericValue& n) noexcept
{
    const u128 bits = (static_cast<u128>(static_cast<uint64_t>(n.hi)) << 64U) | n.lo;
    return static_cast<i128>(bits);
}

constexpr NumericValue i128_to_num(i128 v, uint8_t scale) noexcept
{
    const auto bits = static_cast<u128>(v);
    return NumericValue{static_cast<int64_t>(bits >> 64U), static_cast<uint64_t>(bits), scale};
}

constexpr u128 kI128MaxAbs = (static_cast<u128>(1) << 127U) - 1U;
constexpr u128 kI128MinAbs = static_cast<u128>(1) << 127U;

bool mul_i128_pow10(i128 v, unsigned exp, i128& out) noexcept
{
    i128 cur = v;
    for (unsigned i = 0; i < exp; ++i) {
        if (cur > 0) {
            const u128 uv = static_cast<u128>(cur);
            if (uv > kI128MaxAbs / 10U) return false;
            cur = static_cast<i128>(uv * 10U);
        } else if (cur < 0) {
            const u128 uv = static_cast<u128>(0) - static_cast<u128>(cur);
            if (uv > kI128MinAbs / 10U) return false;
            cur = static_cast<i128>(static_cast<u128>(0) - uv * 10U);
        }
    }
    out = cur;
    return true;
}

i128 div_round_i128_pow10(i128 v, unsigned exp) noexcept
{
    const bool neg = v < 0;
    u128 uv = neg ? (static_cast<u128>(0) - static_cast<u128>(v)) : static_cast<u128>(v);
    for (unsigned i = 0; i < exp; ++i) {
        const u128 rem = uv % 10U;
        uv /= 10U;
        if (rem >= 5U && i + 1 == exp) {
            uv += 1U;
        }
    }
    if (neg) {
        return static_cast<i128>(static_cast<u128>(0) - uv);
    }
    return static_cast<i128>(uv);
}
#endif

} // namespace

bool NumericValue::operator==(const NumericValue& other) const noexcept
{
    return compare_numeric(*this, other) == 0;
}

std::strong_ordering NumericValue::operator<=>(const NumericValue& other) const noexcept
{
    const int c = compare_numeric(*this, other);
    if (c < 0) return std::strong_ordering::less;
    if (c > 0) return std::strong_ordering::greater;
    return std::strong_ordering::equal;
}

std::optional<NumericValue> parse_numeric(std::string_view text) noexcept
{
    while (!text.empty() && std::isspace(static_cast<unsigned char>(text.front())) != 0) {
        text.remove_prefix(1);
    }
    while (!text.empty() && std::isspace(static_cast<unsigned char>(text.back())) != 0) {
        text.remove_suffix(1);
    }
    if (text.empty()) return std::nullopt;
    bool neg = false;
    if (text.front() == '-') {
        neg = true;
        text.remove_prefix(1);
    } else if (text.front() == '+') {
        text.remove_prefix(1);
    }
    if (text.empty()) return std::nullopt;

    bool seen_dot = false;
    bool seen_digit = false;
    uint8_t scale = 0;
#if defined(__SIZEOF_INT128__)
    u128 mag = 0;
    for (char c : text) {
        if (c == '.') {
            if (seen_dot) return std::nullopt;
            seen_dot = true;
            continue;
        }
        if (c < '0' || c > '9') return std::nullopt;
        seen_digit = true;
        const auto d = static_cast<u128>(c - '0');
        const u128 limit = neg ? kI128MinAbs : kI128MaxAbs;
        if (mag > (limit - d) / 10U) return std::nullopt;
        mag = mag * 10U + d;
        if (seen_dot) {
            if (scale >= 38) return std::nullopt;
            ++scale;
        }
    }
    if (!seen_digit) return std::nullopt;
    const i128 signed_val = neg ? static_cast<i128>(static_cast<u128>(0) - mag)
                                : static_cast<i128>(mag);
    return i128_to_num(signed_val, scale);
#else
    (void)seen_dot;
    (void)seen_digit;
    (void)scale;
    return std::nullopt;
#endif
}

std::string format_numeric(const NumericValue& num)
{
#if defined(__SIZEOF_INT128__)
    const i128 v = num_to_i128(num);
    const bool neg = v < 0;
    u128 uv = neg ? (static_cast<u128>(0) - static_cast<u128>(v)) : static_cast<u128>(v);
    std::string digits;
    if (uv == 0) {
        digits = "0";
    } else {
        while (uv > 0) {
            digits.push_back(static_cast<char>('0' + static_cast<int>(uv % 10U)));
            uv /= 10U;
        }
        std::reverse(digits.begin(), digits.end());
    }
    std::string out;
    if (neg) out.push_back('-');
    if (num.scale == 0) {
        out += digits;
        return out;
    }
    if (digits.size() <= num.scale) {
        out += "0.";
        out.append(static_cast<std::size_t>(num.scale) - digits.size(), '0');
        out += digits;
    } else {
        const std::size_t split = digits.size() - static_cast<std::size_t>(num.scale);
        out.append(digits.data(), split);
        out.push_back('.');
        out.append(digits.data() + split, static_cast<std::size_t>(num.scale));
    }
    return out;
#else
    (void)num;
    return "0";
#endif
}

std::optional<NumericValue> rescale_numeric(const NumericValue& num, uint8_t target_scale) noexcept
{
#if defined(__SIZEOF_INT128__)
    if (target_scale > 38) return std::nullopt;
    const i128 v = num_to_i128(num);
    if (num.scale == target_scale) {
        return num;
    }
    if (target_scale > num.scale) {
        i128 scaled = 0;
        if (!mul_i128_pow10(v, static_cast<unsigned>(target_scale - num.scale), scaled)) {
            return std::nullopt;
        }
        return i128_to_num(scaled, target_scale);
    }
    return i128_to_num(div_round_i128_pow10(v, static_cast<unsigned>(num.scale - target_scale)),
                       target_scale);
#else
    (void)num;
    (void)target_scale;
    return std::nullopt;
#endif
}

std::optional<NumericValue> numeric_add(const NumericValue& a, const NumericValue& b) noexcept
{
#if defined(__SIZEOF_INT128__)
    const uint8_t s = std::max(a.scale, b.scale);
    i128 av = 0;
    i128 bv = 0;
    if (!mul_i128_pow10(num_to_i128(a), static_cast<unsigned>(s - a.scale), av) ||
        !mul_i128_pow10(num_to_i128(b), static_cast<unsigned>(s - b.scale), bv)) {
        return std::nullopt;
    }
    if ((bv > 0 && av > static_cast<i128>(kI128MaxAbs) - bv) ||
        (bv < 0 && av < -static_cast<i128>(kI128MaxAbs) - 1 - bv)) {
        return std::nullopt;
    }
    return i128_to_num(av + bv, s);
#else
    (void)a;
    (void)b;
    return std::nullopt;
#endif
}

std::optional<NumericValue> numeric_sub(const NumericValue& a, const NumericValue& b) noexcept
{
    auto nb = numeric_negate(b);
    if (!nb.has_value()) return std::nullopt;
    return numeric_add(a, *nb);
}

std::optional<NumericValue> numeric_negate(const NumericValue& a) noexcept
{
#if defined(__SIZEOF_INT128__)
    const i128 v = num_to_i128(a);
    if (static_cast<u128>(v) == kI128MinAbs) return std::nullopt;
    return i128_to_num(-v, a.scale);
#else
    (void)a;
    return std::nullopt;
#endif
}

std::optional<NumericValue> numeric_mul(const NumericValue& a, const NumericValue& b) noexcept
{
#if defined(__SIZEOF_INT128__)
    const i128 av = num_to_i128(a);
    const i128 bv = num_to_i128(b);
    const bool neg = (av < 0) != (bv < 0);
    const u128 ua =
        (av < 0) ? (static_cast<u128>(0) - static_cast<u128>(av)) : static_cast<u128>(av);
    const u128 ub =
        (bv < 0) ? (static_cast<u128>(0) - static_cast<u128>(bv)) : static_cast<u128>(bv);
    if (ua != 0 && ub > kI128MaxAbs / ua) {
        return std::nullopt;
    }
    const u128 prod = ua * ub;
    const unsigned total_scale = static_cast<unsigned>(a.scale) + static_cast<unsigned>(b.scale);
    if (total_scale > 38) return std::nullopt;
    const i128 signed_p = neg ? static_cast<i128>(static_cast<u128>(0) - prod)
                              : static_cast<i128>(prod);
    return i128_to_num(signed_p, static_cast<uint8_t>(total_scale));
#else
    (void)a;
    (void)b;
    return std::nullopt;
#endif
}

std::optional<NumericValue> numeric_div(const NumericValue& a, const NumericValue& b) noexcept
{
#if defined(__SIZEOF_INT128__)
    const i128 bv = num_to_i128(b);
    if (bv == 0) return std::nullopt;
    const uint8_t target_scale = static_cast<uint8_t>(std::max<unsigned>(a.scale, 6U));
    i128 av = num_to_i128(a);
    const unsigned shift = static_cast<unsigned>(target_scale) + static_cast<unsigned>(b.scale) -
                           static_cast<unsigned>(a.scale);
    i128 scaled_num = 0;
    if (mul_i128_pow10(av, shift, scaled_num)) {
        return i128_to_num(scaled_num / bv, target_scale);
    }
    const double q = numeric_to_double(a) / numeric_to_double(b);
    char buf[64];
    std::snprintf(buf, sizeof(buf), "%.6f", q);
    return parse_numeric(buf);
#else
    (void)a;
    (void)b;
    return std::nullopt;
#endif
}

double numeric_to_double(const NumericValue& num) noexcept
{
#if defined(__SIZEOF_INT128__)
    double v = static_cast<double>(num_to_i128(num));
    for (uint8_t i = 0; i < num.scale; ++i) {
        v /= 10.0;
    }
    return v;
#else
    (void)num;
    return 0.0;
#endif
}

int compare_numeric(const NumericValue& a, const NumericValue& b) noexcept
{
#if defined(__SIZEOF_INT128__)
    const uint8_t s = std::max(a.scale, b.scale);
    i128 av = 0;
    i128 bv = 0;
    if (mul_i128_pow10(num_to_i128(a), static_cast<unsigned>(s - a.scale), av) &&
        mul_i128_pow10(num_to_i128(b), static_cast<unsigned>(s - b.scale), bv)) {
        return (av < bv) ? -1 : (av > bv ? 1 : 0);
    }
    return compare_doubles(numeric_to_double(a), numeric_to_double(b));
#else
    (void)a;
    (void)b;
    return 0;
#endif
}

std::optional<UuidValue> parse_uuid(std::string_view text) noexcept
{
    while (!text.empty() && std::isspace(static_cast<unsigned char>(text.front())) != 0) {
        text.remove_prefix(1);
    }
    while (!text.empty() && std::isspace(static_cast<unsigned char>(text.back())) != 0) {
        text.remove_suffix(1);
    }
    if (text.size() != 36 || text[8] != '-' || text[13] != '-' || text[18] != '-' ||
        text[23] != '-') {
        return std::nullopt;
    }
    UuidValue out{};
    std::size_t bi = 0;
    for (std::size_t i = 0; i < 36;) {
        if (text[i] == '-') {
            ++i;
            continue;
        }
        const int hi = hex_nibble(text[i]);
        const int lo = hex_nibble(text[i + 1]);
        if (hi < 0 || lo < 0 || bi >= 16) {
            return std::nullopt;
        }
        out.bytes[bi++] = static_cast<uint8_t>((hi << 4) | lo);
        i += 2;
    }
    return (bi == 16) ? std::optional<UuidValue>(out) : std::nullopt;
}

std::string format_uuid(const UuidValue& uuid)
{
    static constexpr char kHex[] = "0123456789abcdef";
    std::string out;
    out.reserve(36);
    for (std::size_t i = 0; i < 16; ++i) {
        if (i == 4 || i == 6 || i == 8 || i == 10) {
            out.push_back('-');
        }
        out.push_back(kHex[(uuid.bytes[i] >> 4) & 0x0FU]);
        out.push_back(kHex[uuid.bytes[i] & 0x0FU]);
    }
    return out;
}

UuidValue generate_random_uuid()
{
    UuidValue u{};
#if defined(__APPLE__)
    arc4random_buf(u.bytes.data(), u.bytes.size());
#else
    std::random_device rd;
    for (std::size_t i = 0; i < 16; i += 4) {
        const uint32_t r = rd();
        u.bytes[i] = static_cast<uint8_t>(r & 0xFFU);
        u.bytes[i + 1] = static_cast<uint8_t>((r >> 8U) & 0xFFU);
        u.bytes[i + 2] = static_cast<uint8_t>((r >> 16U) & 0xFFU);
        u.bytes[i + 3] = static_cast<uint8_t>((r >> 24U) & 0xFFU);
    }
#endif
    u.bytes[6] = static_cast<uint8_t>((u.bytes[6] & 0x0FU) | 0x40U);
    u.bytes[8] = static_cast<uint8_t>((u.bytes[8] & 0x3FU) | 0x80U);
    return u;
}

std::string value_to_string(const Value& value)
{
    if (std::holds_alternative<std::monostate>(value)) {
        return "NULL";
    }
    if (const auto* i = std::get_if<int64_t>(&value)) {
        return std::to_string(*i);
    }
    if (const auto* d = std::get_if<double>(&value)) {
        std::ostringstream oss;
        oss << std::setprecision(15) << *d;
        return oss.str();
    }
    if (const auto* s = std::get_if<std::string>(&value)) {
        return *s;
    }
    if (const auto* b = std::get_if<bool>(&value)) {
        return *b ? "true" : "false";
    }
    if (const auto* bl = std::get_if<BlobValue>(&value)) {
        return format_hex_blob(*bl);
    }
    if (const auto* ts = std::get_if<TimestampValue>(&value)) {
        return format_timestamp(*ts);
    }
    if (const auto* dt = std::get_if<DateValue>(&value)) {
        return format_date(*dt);
    }
    if (const auto* jv = std::get_if<JsonValue>(&value)) {
        return jv->json;
    }
    if (const auto* nv = std::get_if<NumericValue>(&value)) {
        return format_numeric(*nv);
    }
    return format_uuid(std::get<UuidValue>(value));
}

std::string_view data_type_to_string(DataType type) noexcept
{
    switch (type) {
    case DataType::NULL_TYPE:
        return "NULL";
    case DataType::INT64:
        return "INT64";
    case DataType::DOUBLE:
        return "DOUBLE";
    case DataType::VARCHAR:
        return "VARCHAR";
    case DataType::BOOL:
        return "BOOL";
    case DataType::BLOB:
        return "BLOB";
    case DataType::TIMESTAMP:
        return "TIMESTAMP";
    case DataType::DATE:
        return "DATE";
    case DataType::JSON:
        return "JSON";
    case DataType::NUMERIC:
        return "NUMERIC";
    case DataType::UUID:
        return "UUID";
    }
    return "UNKNOWN";
}

std::optional<int> compare_values(const Value& lhs, const Value& rhs) noexcept
{
    if (is_null(lhs) || is_null(rhs)) {
        return std::nullopt;
    }

    const DataType lt = value_type(lhs);
    const DataType rt = value_type(rhs);

    if (lt == DataType::INT64 && rt == DataType::INT64) {
        const auto a = std::get<int64_t>(lhs);
        const auto b = std::get<int64_t>(rhs);
        return (a < b) ? -1 : (a > b ? 1 : 0);
    }
    if ((lt == DataType::INT64 || lt == DataType::DOUBLE) &&
        (rt == DataType::INT64 || rt == DataType::DOUBLE)) {
        const double a = (lt == DataType::INT64)
            ? static_cast<double>(std::get<int64_t>(lhs))
            : std::get<double>(lhs);
        const double b = (rt == DataType::INT64)
            ? static_cast<double>(std::get<int64_t>(rhs))
            : std::get<double>(rhs);
        return compare_doubles(a, b);
    }
    if (lt == DataType::VARCHAR && rt == DataType::VARCHAR) {
        const int cmp = std::get<std::string>(lhs).compare(std::get<std::string>(rhs));
        return (cmp < 0) ? -1 : (cmp > 0 ? 1 : 0);
    }
    if (lt == DataType::BOOL && rt == DataType::BOOL) {
        const auto a = std::get<bool>(lhs);
        const auto b = std::get<bool>(rhs);
        return (a == b) ? 0 : (a ? 1 : -1);
    }
    if (lt == DataType::BLOB && rt == DataType::BLOB) {
        const auto& a = std::get<BlobValue>(lhs).data;
        const auto& b = std::get<BlobValue>(rhs).data;
        if (a < b) return -1;
        if (a > b) return 1;
        return 0;
    }
    if (lt == DataType::TIMESTAMP && rt == DataType::TIMESTAMP) {
        const auto a = std::get<TimestampValue>(lhs).micros_since_epoch;
        const auto b = std::get<TimestampValue>(rhs).micros_since_epoch;
        return (a < b) ? -1 : (a > b ? 1 : 0);
    }
    if (lt == DataType::DATE && rt == DataType::DATE) {
        const auto a = std::get<DateValue>(lhs).days_since_epoch;
        const auto b = std::get<DateValue>(rhs).days_since_epoch;
        return (a < b) ? -1 : (a > b ? 1 : 0);
    }
    if ((lt == DataType::TIMESTAMP && rt == DataType::DATE) ||
        (lt == DataType::DATE && rt == DataType::TIMESTAMP)) {
        const int64_t a = (lt == DataType::TIMESTAMP)
            ? std::get<TimestampValue>(lhs).micros_since_epoch
            : static_cast<int64_t>(std::get<DateValue>(lhs).days_since_epoch) * kMicrosPerDay;
        const int64_t b = (rt == DataType::TIMESTAMP)
            ? std::get<TimestampValue>(rhs).micros_since_epoch
            : static_cast<int64_t>(std::get<DateValue>(rhs).days_since_epoch) * kMicrosPerDay;
        return (a < b) ? -1 : (a > b ? 1 : 0);
    }
    if (lt == DataType::TIMESTAMP && rt == DataType::VARCHAR) {
        if (auto parsed = parse_timestamp(std::get<std::string>(rhs)); parsed.has_value()) {
            const auto a = std::get<TimestampValue>(lhs).micros_since_epoch;
            const auto b = parsed->micros_since_epoch;
            return (a < b) ? -1 : (a > b ? 1 : 0);
        }
    }
    if (lt == DataType::VARCHAR && rt == DataType::TIMESTAMP) {
        if (auto parsed = parse_timestamp(std::get<std::string>(lhs)); parsed.has_value()) {
            const auto a = parsed->micros_since_epoch;
            const auto b = std::get<TimestampValue>(rhs).micros_since_epoch;
            return (a < b) ? -1 : (a > b ? 1 : 0);
        }
    }
    if (lt == DataType::DATE && rt == DataType::VARCHAR) {
        if (auto parsed = parse_date(std::get<std::string>(rhs)); parsed.has_value()) {
            const auto a = std::get<DateValue>(lhs).days_since_epoch;
            const auto b = parsed->days_since_epoch;
            return (a < b) ? -1 : (a > b ? 1 : 0);
        }
    }
    if (lt == DataType::VARCHAR && rt == DataType::DATE) {
        if (auto parsed = parse_date(std::get<std::string>(lhs)); parsed.has_value()) {
            const auto a = parsed->days_since_epoch;
            const auto b = std::get<DateValue>(rhs).days_since_epoch;
            return (a < b) ? -1 : (a > b ? 1 : 0);
        }
    }
    if (lt == DataType::JSON && rt == DataType::JSON) {
        const int cmp = std::get<JsonValue>(lhs).json.compare(std::get<JsonValue>(rhs).json);
        return (cmp < 0) ? -1 : (cmp > 0 ? 1 : 0);
    }
    if (lt == DataType::JSON && rt == DataType::VARCHAR) {
        const int cmp = std::get<JsonValue>(lhs).json.compare(std::get<std::string>(rhs));
        return (cmp < 0) ? -1 : (cmp > 0 ? 1 : 0);
    }
    if (lt == DataType::VARCHAR && rt == DataType::JSON) {
        const int cmp = std::get<std::string>(lhs).compare(std::get<JsonValue>(rhs).json);
        return (cmp < 0) ? -1 : (cmp > 0 ? 1 : 0);
    }
    if (lt == DataType::NUMERIC && rt == DataType::NUMERIC) {
        return compare_numeric(std::get<NumericValue>(lhs), std::get<NumericValue>(rhs));
    }
    if (lt == DataType::NUMERIC && rt == DataType::INT64) {
        auto rn = parse_numeric(std::to_string(std::get<int64_t>(rhs)));
        if (rn.has_value()) return compare_numeric(std::get<NumericValue>(lhs), *rn);
        return compare_doubles(numeric_to_double(std::get<NumericValue>(lhs)),
                               static_cast<double>(std::get<int64_t>(rhs)));
    }
    if (lt == DataType::INT64 && rt == DataType::NUMERIC) {
        auto ln = parse_numeric(std::to_string(std::get<int64_t>(lhs)));
        if (ln.has_value()) return compare_numeric(*ln, std::get<NumericValue>(rhs));
        return compare_doubles(static_cast<double>(std::get<int64_t>(lhs)),
                               numeric_to_double(std::get<NumericValue>(rhs)));
    }
    if (lt == DataType::NUMERIC && rt == DataType::DOUBLE) {
        return compare_doubles(numeric_to_double(std::get<NumericValue>(lhs)),
                               std::get<double>(rhs));
    }
    if (lt == DataType::DOUBLE && rt == DataType::NUMERIC) {
        return compare_doubles(std::get<double>(lhs),
                               numeric_to_double(std::get<NumericValue>(rhs)));
    }
    if (lt == DataType::UUID && rt == DataType::UUID) {
        const auto& a = std::get<UuidValue>(lhs).bytes;
        const auto& b = std::get<UuidValue>(rhs).bytes;
        if (a < b) return -1;
        if (a > b) return 1;
        return 0;
    }
    if (lt == DataType::UUID && rt == DataType::VARCHAR) {
        if (auto parsed = parse_uuid(std::get<std::string>(rhs)); parsed.has_value()) {
            const auto& a = std::get<UuidValue>(lhs).bytes;
            const auto& b = parsed->bytes;
            if (a < b) return -1;
            if (a > b) return 1;
            return 0;
        }
    }
    if (lt == DataType::VARCHAR && rt == DataType::UUID) {
        if (auto parsed = parse_uuid(std::get<std::string>(lhs)); parsed.has_value()) {
            const auto& a = parsed->bytes;
            const auto& b = std::get<UuidValue>(rhs).bytes;
            if (a < b) return -1;
            if (a > b) return 1;
            return 0;
        }
    }
    return std::nullopt;
}

int compare_keys(const Value& lhs, const Value& rhs) noexcept
{
    const bool ln = is_null(lhs);
    const bool rn = is_null(rhs);
    if (ln && rn) {
        return 0;
    }
    if (ln) {
        return -1;
    }
    if (rn) {
        return 1;
    }
    if (auto cmp = compare_values(lhs, rhs); cmp.has_value()) {
        return *cmp;
    }
    const auto lt = static_cast<uint8_t>(value_type(lhs));
    const auto rt = static_cast<uint8_t>(value_type(rhs));
    return (lt < rt) ? -1 : (lt > rt ? 1 : 0);
}

std::optional<Value> coerce_value(const Value& value, DataType target_type)
{
    if (is_null(value)) {
        return Value{std::monostate{}};
    }
    const DataType actual = value_type(value);
    if (actual == target_type) {
        return value;
    }
    if (actual == DataType::INT64 && target_type == DataType::DOUBLE) {
        return Value{static_cast<double>(std::get<int64_t>(value))};
    }
    if (target_type == DataType::TIMESTAMP) {
        if (actual == DataType::VARCHAR) {
            if (auto ts = parse_timestamp(std::get<std::string>(value)); ts.has_value()) {
                return Value{*ts};
            }
        } else if (actual == DataType::DATE) {
            const int64_t micros =
                static_cast<int64_t>(std::get<DateValue>(value).days_since_epoch) * kMicrosPerDay;
            return Value{TimestampValue{micros}};
        } else if (actual == DataType::INT64) {
            return Value{TimestampValue{std::get<int64_t>(value)}};
        }
    }
    if (target_type == DataType::DATE) {
        if (actual == DataType::VARCHAR) {
            if (auto dt = parse_date(std::get<std::string>(value)); dt.has_value()) {
                return Value{*dt};
            }
        } else if (actual == DataType::TIMESTAMP) {
            int64_t micros = std::get<TimestampValue>(value).micros_since_epoch;
            int64_t days = micros / kMicrosPerDay;
            if (micros % kMicrosPerDay < 0) {
                --days;
            }
            return Value{DateValue{static_cast<int32_t>(days)}};
        }
    }
    if (target_type == DataType::JSON) {
        if (actual == DataType::VARCHAR) {
            const auto& s = std::get<std::string>(value);
            if (is_valid_json(s)) {
                return Value{JsonValue{s}};
            }
        }
    }
    if (target_type == DataType::BLOB) {
        if (actual == DataType::VARCHAR) {
            const auto& s = std::get<std::string>(value);
            BlobValue b;
            b.data.assign(reinterpret_cast<const uint8_t*>(s.data()),
                          reinterpret_cast<const uint8_t*>(s.data()) + s.size());
            return Value{std::move(b)};
        }
    }
    if (target_type == DataType::NUMERIC) {
        if (actual == DataType::INT64) {
            if (auto n = parse_numeric(std::to_string(std::get<int64_t>(value))); n.has_value()) {
                return Value{*n};
            }
        } else if (actual == DataType::DOUBLE) {
            char buf[64];
            std::snprintf(buf, sizeof(buf), "%.12g", std::get<double>(value));
            if (auto n = parse_numeric(buf); n.has_value()) {
                return Value{*n};
            }
        } else if (actual == DataType::VARCHAR) {
            if (auto n = parse_numeric(std::get<std::string>(value)); n.has_value()) {
                return Value{*n};
            }
        }
    }
    if (target_type == DataType::UUID) {
        if (actual == DataType::VARCHAR) {
            if (auto u = parse_uuid(std::get<std::string>(value)); u.has_value()) {
                return Value{*u};
            }
        }
    }
    return std::nullopt;
}

} // namespace tinydb
