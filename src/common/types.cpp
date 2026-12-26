#include "tinydb/common/types.hpp"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <iomanip>
#include <sstream>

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
    return DataType::JSON;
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
    return std::get<JsonValue>(value).json;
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
    return std::nullopt;
}

} // namespace tinydb
