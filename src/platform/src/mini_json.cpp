#include "sr_platform/mini_json.hpp"

#include <charconv>
#include <climits>
#include <cmath>
#include <memory>

namespace sr::platform {

namespace {

const std::string kEmptyString{};
const JsonValue::Array kEmptyArray{};
const JsonValue::Object kEmptyObject{};

void AppendUtf8Codepoint(std::string& out, uint32_t cp) {
    if (cp <= 0x7Fu) {
        out.push_back(static_cast<char>(cp));
    } else if (cp <= 0x7FFu) {
        out.push_back(static_cast<char>(0xC0u | (cp >> 6)));
        out.push_back(static_cast<char>(0x80u | (cp & 0x3Fu)));
    } else if (cp <= 0xFFFFu) {
        out.push_back(static_cast<char>(0xE0u | (cp >> 12)));
        out.push_back(static_cast<char>(0x80u | ((cp >> 6) & 0x3Fu)));
        out.push_back(static_cast<char>(0x80u | (cp & 0x3Fu)));
    } else {
        out.push_back(static_cast<char>(0xF0u | (cp >> 18)));
        out.push_back(static_cast<char>(0x80u | ((cp >> 12) & 0x3Fu)));
        out.push_back(static_cast<char>(0x80u | ((cp >> 6) & 0x3Fu)));
        out.push_back(static_cast<char>(0x80u | (cp & 0x3Fu)));
    }
}

bool DecodeUtf8Codepoint(std::string_view s, size_t& pos, uint32_t& out_cp) noexcept {
    if (pos >= s.size()) {
        return false;
    }
    const uint8_t b0 = static_cast<uint8_t>(s[pos]);
    if (b0 < 0x80u) {
        out_cp = b0;
        ++pos;
        return true;
    }
    if (b0 >= 0xC2u && b0 <= 0xDFu) {
        if (pos + 1 >= s.size()) return false;
        const uint8_t b1 = static_cast<uint8_t>(s[pos + 1]);
        if ((b1 & 0xC0u) != 0x80u) return false;
        out_cp = (static_cast<uint32_t>(b0 & 0x1Fu) << 6) | static_cast<uint32_t>(b1 & 0x3Fu);
        pos += 2;
        return true;
    }
    if (b0 >= 0xE0u && b0 <= 0xEFu) {
        if (pos + 2 >= s.size()) return false;
        const uint8_t b1 = static_cast<uint8_t>(s[pos + 1]);
        const uint8_t b2 = static_cast<uint8_t>(s[pos + 2]);
        if ((b1 & 0xC0u) != 0x80u || (b2 & 0xC0u) != 0x80u) return false;
        if (b0 == 0xE0u && b1 < 0xA0u) return false; // overlong
        if (b0 == 0xEDu && b1 >= 0xA0u) return false; // UTF-16 surrogate
        out_cp = (static_cast<uint32_t>(b0 & 0x0Fu) << 12)
               | (static_cast<uint32_t>(b1 & 0x3Fu) << 6)
               | static_cast<uint32_t>(b2 & 0x3Fu);
        pos += 3;
        return true;
    }
    if (b0 >= 0xF0u && b0 <= 0xF4u) {
        if (pos + 3 >= s.size()) return false;
        const uint8_t b1 = static_cast<uint8_t>(s[pos + 1]);
        const uint8_t b2 = static_cast<uint8_t>(s[pos + 2]);
        const uint8_t b3 = static_cast<uint8_t>(s[pos + 3]);
        if ((b1 & 0xC0u) != 0x80u || (b2 & 0xC0u) != 0x80u || (b3 & 0xC0u) != 0x80u) return false;
        if (b0 == 0xF0u && b1 < 0x90u) return false; // overlong
        if (b0 == 0xF4u && b1 > 0x8Fu) return false; // > U+10FFFF
        out_cp = (static_cast<uint32_t>(b0 & 0x07u) << 18)
               | (static_cast<uint32_t>(b1 & 0x3Fu) << 12)
               | (static_cast<uint32_t>(b2 & 0x3Fu) << 6)
               | static_cast<uint32_t>(b3 & 0x3Fu);
        pos += 4;
        return true;
    }
    return false;
}

void AppendHex4(std::string& out, uint32_t u16) {
    static constexpr char kHex[] = "0123456789abcdef";
    out.push_back('\\');
    out.push_back('u');
    out.push_back(kHex[(u16 >> 12) & 0xFu]);
    out.push_back(kHex[(u16 >> 8) & 0xFu]);
    out.push_back(kHex[(u16 >> 4) & 0xFu]);
    out.push_back(kHex[u16 & 0xFu]);
}

class JsonParser {
public:
    explicit JsonParser(std::string_view input) noexcept : in_(input) {}

    bool Parse(JsonValue& out_value, JsonParseError* out_error) {
        if (in_.size() > kJsonMaxInputBytes) {
            return Fail("Input exceeds maximum allowed JSON size (1 MiB)", out_error);
        }
        SkipWs();
        if (pos_ >= in_.size()) {
            return Fail("Empty JSON input", out_error);
        }
        if (!ParseValue(out_value, 0)) {
            if (out_error != nullptr) {
                *out_error = err_;
            }
            return false;
        }
        SkipWs();
        if (pos_ != in_.size()) {
            return Fail("Unexpected trailing characters after JSON value", out_error);
        }
        return true;
    }

private:
    bool Fail(const char* msg, JsonParseError* out_error = nullptr) noexcept {
        err_.offset = pos_;
        err_.line = line_;
        err_.column = col_;
        err_.message = msg;
        if (out_error != nullptr) {
            *out_error = err_;
        }
        return false;
    }

    char Peek() const noexcept {
        return pos_ < in_.size() ? in_[pos_] : '\0';
    }

    void Advance() noexcept {
        if (pos_ < in_.size()) {
            if (in_[pos_] == '\n') {
                ++line_;
                col_ = 1;
            } else {
                ++col_;
            }
            ++pos_;
        }
    }

    void SkipWs() noexcept {
        while (pos_ < in_.size()) {
            const char c = in_[pos_];
            if (c == ' ' || c == '\t' || c == '\r' || c == '\n') {
                Advance();
            } else {
                break;
            }
        }
    }

    bool ParseValue(JsonValue& out, size_t depth) {
        SkipWs();
        if (pos_ >= in_.size()) {
            return Fail("Unexpected end of input");
        }
        const char c = Peek();
        switch (c) {
        case 'n': return ParseLiteral("null", JsonValue::MakeNull(), out);
        case 't': return ParseLiteral("true", JsonValue::MakeBool(true), out);
        case 'f': return ParseLiteral("false", JsonValue::MakeBool(false), out);
        case '"': {
            std::string s;
            if (!ParseString(s)) return false;
            out = JsonValue::MakeString(std::move(s));
            return true;
        }
        case '[': return ParseArray(out, depth);
        case '{': return ParseObject(out, depth);
        default:
            if (c == '-' || (c >= '0' && c <= '9')) {
                return ParseNumber(out);
            }
            return Fail("Unexpected token while parsing JSON value");
        }
    }

    bool ParseLiteral(std::string_view lit, JsonValue val, JsonValue& out) {
        if (in_.substr(pos_, lit.size()) != lit) {
            return Fail("Invalid JSON literal");
        }
        for (size_t i = 0; i < lit.size(); ++i) {
            Advance();
        }
        out = std::move(val);
        return true;
    }

    bool ParseHex4(uint32_t& out_u16) noexcept {
        if (pos_ + 4 > in_.size()) {
            return Fail("Incomplete \\uXXXX unicode escape");
        }
        uint32_t val = 0;
        for (int i = 0; i < 4; ++i) {
            const char c = in_[pos_];
            uint32_t digit = 0;
            if (c >= '0' && c <= '9') {
                digit = static_cast<uint32_t>(c - '0');
            } else if (c >= 'a' && c <= 'f') {
                digit = 10u + static_cast<uint32_t>(c - 'a');
            } else if (c >= 'A' && c <= 'F') {
                digit = 10u + static_cast<uint32_t>(c - 'A');
            } else {
                return Fail("Invalid hex digit in \\uXXXX escape");
            }
            val = (val << 4) | digit;
            Advance();
        }
        out_u16 = val;
        return true;
    }

    bool ParseString(std::string& out) {
        if (Peek() != '"') {
            return Fail("Expected '\"' to start JSON string");
        }
        Advance(); // consume opening '"'
        out.clear();

        while (pos_ < in_.size()) {
            const uint8_t b = static_cast<uint8_t>(in_[pos_]);
            if (b == '"') {
                Advance();
                return true;
            }
            if (b < 0x20u) {
                return Fail("Unescaped control character inside JSON string");
            }
            if (b == '\\') {
                Advance();
                if (pos_ >= in_.size()) {
                    return Fail("Unterminated escape sequence in JSON string");
                }
                const char esc = in_[pos_];
                Advance();
                switch (esc) {
                case '"':  out.push_back('"');  break;
                case '\\': out.push_back('\\'); break;
                case '/':  out.push_back('/');  break;
                case 'b':  out.push_back('\b'); break;
                case 'f':  out.push_back('\f'); break;
                case 'n':  out.push_back('\n'); break;
                case 'r':  out.push_back('\r'); break;
                case 't':  out.push_back('\t'); break;
                case 'u': {
                    uint32_t u1 = 0;
                    if (!ParseHex4(u1)) return false;
                    if (u1 >= 0xD800u && u1 <= 0xDBFFu) {
                        if (pos_ + 2 > in_.size() || in_[pos_] != '\\' || in_[pos_ + 1] != 'u') {
                            return Fail("High surrogate missing trailing low surrogate");
                        }
                        Advance();
                        Advance();
                        uint32_t u2 = 0;
                        if (!ParseHex4(u2)) return false;
                        if (u2 < 0xDC00u || u2 > 0xDFFFu) {
                            return Fail("Invalid low surrogate after high surrogate");
                        }
                        const uint32_t cp = 0x10000u + ((u1 - 0xD800u) << 10) + (u2 - 0xDC00u);
                        AppendUtf8Codepoint(out, cp);
                    } else if (u1 >= 0xDC00u && u1 <= 0xDFFFu) {
                        return Fail("Unexpected unpaired low surrogate");
                    } else {
                        AppendUtf8Codepoint(out, u1);
                    }
                    break;
                }
                default:
                    return Fail("Invalid escape character in JSON string");
                }
            } else if (b < 0x80u) {
                out.push_back(static_cast<char>(b));
                Advance();
            } else {
                const size_t start = pos_;
                size_t probe = pos_;
                uint32_t cp = 0;
                if (!DecodeUtf8Codepoint(in_, probe, cp)) {
                    return Fail("Invalid UTF-8 byte sequence in JSON string");
                }
                const size_t seq_len = probe - start;
                out.append(in_.data() + start, seq_len);
                pos_ = probe;
                col_ += static_cast<uint32_t>(seq_len);
            }
        }
        return Fail("Unterminated JSON string");
    }

    bool ParseNumber(JsonValue& out) {
        const size_t start = pos_;
        bool is_float = false;

        if (Peek() == '-') {
            Advance();
        }
        if (pos_ >= in_.size()) {
            return Fail("Incomplete number after '-'");
        }
        if (Peek() == '0') {
            Advance();
            if (pos_ < in_.size() && in_[pos_] >= '0' && in_[pos_] <= '9') {
                return Fail("Leading zeros are not permitted in JSON numbers");
            }
        } else if (Peek() >= '1' && Peek() <= '9') {
            while (pos_ < in_.size() && in_[pos_] >= '0' && in_[pos_] <= '9') {
                Advance();
            }
        } else {
            return Fail("Invalid digit in JSON number");
        }

        if (pos_ < in_.size() && in_[pos_] == '.') {
            is_float = true;
            Advance();
            if (pos_ >= in_.size() || in_[pos_] < '0' || in_[pos_] > '9') {
                return Fail("Expected digit after decimal point in JSON number");
            }
            while (pos_ < in_.size() && in_[pos_] >= '0' && in_[pos_] <= '9') {
                Advance();
            }
        }

        if (pos_ < in_.size() && (in_[pos_] == 'e' || in_[pos_] == 'E')) {
            is_float = true;
            Advance();
            if (pos_ < in_.size() && (in_[pos_] == '+' || in_[pos_] == '-')) {
                Advance();
            }
            if (pos_ >= in_.size() || in_[pos_] < '0' || in_[pos_] > '9') {
                return Fail("Expected digit in JSON number exponent");
            }
            while (pos_ < in_.size() && in_[pos_] >= '0' && in_[pos_] <= '9') {
                Advance();
            }
        }

        const char* first = in_.data() + start;
        const char* last  = in_.data() + pos_;

        if (!is_float) {
            int64_t i64 = 0;
            const auto res = std::from_chars(first, last, i64);
            if (res.ec == std::errc{} && res.ptr == last) {
                out = JsonValue::MakeInt(i64);
                return true;
            }
        }

        double f64 = 0.0;
        const auto res = std::from_chars(first, last, f64);
        if (res.ec != std::errc{} || res.ptr != last || !std::isfinite(f64)) {
            return Fail("Number out of finite IEEE-754 double range");
        }
        out = JsonValue::MakeDouble(f64);
        return true;
    }

    bool ParseArray(JsonValue& out, size_t depth) {
        if (depth + 1 > kJsonMaxDepth) {
            return Fail("Maximum JSON nesting depth (16) exceeded");
        }
        Advance(); // '['
        JsonValue::Array arr;
        SkipWs();
        if (Peek() == ']') {
            Advance();
            out = JsonValue(std::move(arr));
            return true;
        }
        while (true) {
            JsonValue elem;
            if (!ParseValue(elem, depth + 1)) {
                return false;
            }
            arr.push_back(std::move(elem));
            SkipWs();
            const char c = Peek();
            if (c == ',') {
                Advance();
                SkipWs();
                if (Peek() == ']') {
                    return Fail("Trailing comma in JSON array");
                }
            } else if (c == ']') {
                Advance();
                out = JsonValue(std::move(arr));
                return true;
            } else {
                return Fail("Expected ',' or ']' in JSON array");
            }
        }
    }

    bool ParseObject(JsonValue& out, size_t depth) {
        if (depth + 1 > kJsonMaxDepth) {
            return Fail("Maximum JSON nesting depth (16) exceeded");
        }
        Advance(); // '{'
        JsonValue obj = JsonValue::MakeObject();
        SkipWs();
        if (Peek() == '}') {
            Advance();
            out = std::move(obj);
            return true;
        }
        while (true) {
            SkipWs();
            if (Peek() != '"') {
                return Fail("Expected string key in JSON object");
            }
            std::string key;
            if (!ParseString(key)) {
                return false;
            }
            SkipWs();
            if (Peek() != ':') {
                return Fail("Expected ':' after JSON object key");
            }
            Advance();
            JsonValue val;
            if (!ParseValue(val, depth + 1)) {
                return false;
            }
            obj.Set(key, std::move(val));
            SkipWs();
            const char c = Peek();
            if (c == ',') {
                Advance();
                SkipWs();
                if (Peek() == '}') {
                    return Fail("Trailing comma in JSON object");
                }
            } else if (c == '}') {
                Advance();
                out = std::move(obj);
                return true;
            } else {
                return Fail("Expected ',' or '}' in JSON object");
            }
        }
    }

    std::string_view in_;
    size_t           pos_  = 0;
    uint32_t         line_ = 1;
    uint32_t         col_  = 1;
    JsonParseError   err_{};
};

void WriteEscapedString(std::string& out, std::string_view s, bool escape_non_ascii) {
    out.push_back('"');
    size_t pos = 0;
    while (pos < s.size()) {
        const uint8_t b = static_cast<uint8_t>(s[pos]);
        switch (b) {
        case '"':  out.append("\\\""); ++pos; break;
        case '\\': out.append("\\\\"); ++pos; break;
        case '\b': out.append("\\b");  ++pos; break;
        case '\f': out.append("\\f");  ++pos; break;
        case '\n': out.append("\\n");  ++pos; break;
        case '\r': out.append("\\r");  ++pos; break;
        case '\t': out.append("\\t");  ++pos; break;
        default:
            if (b < 0x20u) {
                AppendHex4(out, b);
                ++pos;
            } else if (b < 0x80u) {
                out.push_back(static_cast<char>(b));
                ++pos;
            } else if (!escape_non_ascii) {
                const size_t start = pos;
                size_t probe = pos;
                uint32_t cp = 0;
                if (DecodeUtf8Codepoint(s, probe, cp)) {
                    out.append(s.data() + start, probe - start);
                    pos = probe;
                } else {
                    AppendHex4(out, 0xFFFDu);
                    ++pos;
                }
            } else {
                size_t probe = pos;
                uint32_t cp = 0;
                if (!DecodeUtf8Codepoint(s, probe, cp)) {
                    AppendHex4(out, 0xFFFDu);
                    ++pos;
                } else {
                    pos = probe;
                    if (cp <= 0xFFFFu) {
                        AppendHex4(out, cp);
                    } else {
                        const uint32_t adj = cp - 0x10000u;
                        const uint32_t hi  = 0xD800u + (adj >> 10);
                        const uint32_t lo  = 0xDC00u + (adj & 0x3FFu);
                        AppendHex4(out, hi);
                        AppendHex4(out, lo);
                    }
                }
            }
            break;
        }
    }
    out.push_back('"');
}

void AppendIndent(std::string& out, int depth, int indent_spaces) {
    if (indent_spaces <= 0 || depth <= 0) return;
    out.append(static_cast<size_t>(depth * indent_spaces), ' ');
}

void WriteValueImpl(
    std::string&     out,
    const JsonValue& v,
    bool             pretty,
    int              indent_spaces,
    bool             escape_non_ascii,
    int              depth) {
    switch (v.Type()) {
    case JsonType::Null:
        out.append("null");
        break;
    case JsonType::Bool:
        out.append(v.AsBool() ? "true" : "false");
        break;
    case JsonType::Number: {
        char buf[64]{};
        if (v.IsInteger()) {
            const auto res = std::to_chars(buf, buf + sizeof(buf), v.AsInt64());
            if (res.ec == std::errc{}) {
                out.append(buf, static_cast<size_t>(res.ptr - buf));
            } else {
                out.append("0");
            }
        } else {
            const double d = v.AsDouble();
            if (!std::isfinite(d)) {
                out.append("null");
            } else {
                const auto res = std::to_chars(buf, buf + sizeof(buf), d);
                if (res.ec == std::errc{}) {
                    out.append(buf, static_cast<size_t>(res.ptr - buf));
                } else {
                    out.append("0");
                }
            }
        }
        break;
    }
    case JsonType::String:
        WriteEscapedString(out, v.AsString(), escape_non_ascii);
        break;
    case JsonType::Array: {
        const auto& arr = v.AsArray();
        if (arr.empty()) {
            out.append("[]");
            break;
        }
        out.push_back('[');
        if (pretty) out.push_back('\n');
        for (size_t i = 0; i < arr.size(); ++i) {
            if (pretty) AppendIndent(out, depth + 1, indent_spaces);
            WriteValueImpl(out, arr[i], pretty, indent_spaces, escape_non_ascii, depth + 1);
            if (i + 1 < arr.size()) out.push_back(',');
            if (pretty) out.push_back('\n');
        }
        if (pretty) AppendIndent(out, depth, indent_spaces);
        out.push_back(']');
        break;
    }
    case JsonType::Object: {
        const auto& obj = v.AsObject();
        if (obj.empty()) {
            out.append("{}");
            break;
        }
        out.push_back('{');
        if (pretty) out.push_back('\n');
        for (size_t i = 0; i < obj.size(); ++i) {
            if (pretty) AppendIndent(out, depth + 1, indent_spaces);
            WriteEscapedString(out, obj[i].first, escape_non_ascii);
            out.append(pretty ? ": " : ":");
            WriteValueImpl(out, obj[i].second, pretty, indent_spaces, escape_non_ascii, depth + 1);
            if (i + 1 < obj.size()) out.push_back(',');
            if (pretty) out.push_back('\n');
        }
        if (pretty) AppendIndent(out, depth, indent_spaces);
        out.push_back('}');
        break;
    }
    }
}

} // namespace

JsonValue::JsonValue(bool value) noexcept : type_(JsonType::Bool) {
    storage_.b = value;
}

JsonValue::JsonValue(int value) noexcept : type_(JsonType::Number) {
    storage_.num = NumData{static_cast<double>(value), static_cast<int64_t>(value), true};
}

JsonValue::JsonValue(int64_t value) noexcept : type_(JsonType::Number) {
    storage_.num = NumData{static_cast<double>(value), value, true};
}

JsonValue::JsonValue(uint32_t value) noexcept : type_(JsonType::Number) {
    storage_.num = NumData{static_cast<double>(value), static_cast<int64_t>(value), true};
}

JsonValue::JsonValue(double value) noexcept : type_(JsonType::Number) {
    storage_.num = NumData{value, 0, false};
}

JsonValue::JsonValue(std::string value) noexcept : type_(JsonType::String) {
    std::construct_at(&storage_.str, std::move(value));
}

JsonValue::JsonValue(std::string_view value) : type_(JsonType::String) {
    std::construct_at(&storage_.str, value);
}

JsonValue::JsonValue(const char* value) : type_(JsonType::String) {
    std::construct_at(&storage_.str, value ? value : "");
}

JsonValue::JsonValue(Array value) noexcept : type_(JsonType::Array) {
    std::construct_at(&storage_.arr, std::move(value));
}

JsonValue::JsonValue(Object value) noexcept : type_(JsonType::Object) {
    std::construct_at(&storage_.obj, std::move(value));
}

JsonValue::JsonValue(const JsonValue& other) {
    CopyFrom(other);
}

JsonValue::JsonValue(JsonValue&& other) noexcept {
    MoveFrom(std::move(other));
}

JsonValue& JsonValue::operator=(const JsonValue& other) {
    if (this != &other) {
        Destroy();
        CopyFrom(other);
    }
    return *this;
}

JsonValue& JsonValue::operator=(JsonValue&& other) noexcept {
    if (this != &other) {
        Destroy();
        MoveFrom(std::move(other));
    }
    return *this;
}

JsonValue::~JsonValue() noexcept {
    Destroy();
}

void JsonValue::Destroy() noexcept {
    switch (type_) {
    case JsonType::String: std::destroy_at(&storage_.str); break;
    case JsonType::Array:  std::destroy_at(&storage_.arr); break;
    case JsonType::Object: std::destroy_at(&storage_.obj); break;
    default: break;
    }
    type_ = JsonType::Null;
}

void JsonValue::CopyFrom(const JsonValue& other) {
    // Keep type_ == JsonType::Null until constructing heap-backed union members succeeds,
    // so ~JsonValue() never destroys uninitialized storage if std::bad_alloc is thrown.
    type_ = JsonType::Null;
    switch (other.type_) {
    case JsonType::Null:   break;
    case JsonType::Bool:   storage_.b = other.storage_.b; break;
    case JsonType::Number: storage_.num = other.storage_.num; break;
    case JsonType::String: std::construct_at(&storage_.str, other.storage_.str); break;
    case JsonType::Array:  std::construct_at(&storage_.arr, other.storage_.arr); break;
    case JsonType::Object: std::construct_at(&storage_.obj, other.storage_.obj); break;
    }
    type_ = other.type_;
}

void JsonValue::MoveFrom(JsonValue&& other) noexcept {
    type_ = other.type_;
    switch (other.type_) {
    case JsonType::Null:   break;
    case JsonType::Bool:   storage_.b = other.storage_.b; break;
    case JsonType::Number: storage_.num = other.storage_.num; break;
    case JsonType::String: std::construct_at(&storage_.str, std::move(other.storage_.str)); break;
    case JsonType::Array:  std::construct_at(&storage_.arr, std::move(other.storage_.arr)); break;
    case JsonType::Object: std::construct_at(&storage_.obj, std::move(other.storage_.obj)); break;
    }
    other.Destroy();
}

bool JsonValue::AsBool(bool fallback) const noexcept {
    return type_ == JsonType::Bool ? storage_.b : fallback;
}

double JsonValue::AsDouble(double fallback) const noexcept {
    return type_ == JsonType::Number ? storage_.num.f64 : fallback;
}

int64_t JsonValue::AsInt64(int64_t fallback) const noexcept {
    if (type_ != JsonType::Number) {
        return fallback;
    }
    if (storage_.num.is_int) {
        return storage_.num.i64;
    }
    const double d = storage_.num.f64;
    if (!std::isfinite(d) || d < -9223372036854775808.0 || d >= 9223372036854775808.0) {
        return fallback;
    }
    return static_cast<int64_t>(d);
}

int JsonValue::AsInt(int fallback) const noexcept {
    if (type_ != JsonType::Number) {
        return fallback;
    }
    const int64_t v = AsInt64(static_cast<int64_t>(fallback));
    if (v < static_cast<int64_t>(INT_MIN) || v > static_cast<int64_t>(INT_MAX)) {
        return fallback;
    }
    return static_cast<int>(v);
}

const std::string& JsonValue::AsString() const noexcept {
    return type_ == JsonType::String ? storage_.str : kEmptyString;
}

const JsonValue::Array& JsonValue::AsArray() const noexcept {
    return type_ == JsonType::Array ? storage_.arr : kEmptyArray;
}

const JsonValue::Object& JsonValue::AsObject() const noexcept {
    return type_ == JsonType::Object ? storage_.obj : kEmptyObject;
}

void JsonValue::Push(JsonValue value) {
    if (type_ != JsonType::Array) {
        Destroy();
        type_ = JsonType::Array;
        std::construct_at(&storage_.arr);
    }
    storage_.arr.push_back(std::move(value));
}

void JsonValue::Set(std::string_view key, JsonValue value) {
    if (type_ != JsonType::Object) {
        Destroy();
        type_ = JsonType::Object;
        std::construct_at(&storage_.obj);
    }
    for (auto& kv : storage_.obj) {
        if (kv.first == key) {
            kv.second = std::move(value);
            return;
        }
    }
    storage_.obj.emplace_back(std::string(key), std::move(value));
}

const JsonValue* JsonValue::Find(std::string_view key) const noexcept {
    if (type_ != JsonType::Object) {
        return nullptr;
    }
    for (const auto& kv : storage_.obj) {
        if (kv.first == key) {
            return &kv.second;
        }
    }
    return nullptr;
}

JsonValue* JsonValue::Find(std::string_view key) noexcept {
    if (type_ != JsonType::Object) {
        return nullptr;
    }
    for (auto& kv : storage_.obj) {
        if (kv.first == key) {
            return &kv.second;
        }
    }
    return nullptr;
}

size_t JsonValue::Size() const noexcept {
    switch (type_) {
    case JsonType::Array:  return storage_.arr.size();
    case JsonType::Object: return storage_.obj.size();
    case JsonType::String: return storage_.str.size();
    default:               return 0;
    }
}

bool JsonValue::operator==(const JsonValue& other) const noexcept {
    if (type_ != other.type_) {
        return false;
    }
    switch (type_) {
    case JsonType::Null:   return true;
    case JsonType::Bool:   return storage_.b == other.storage_.b;
    case JsonType::Number:
        if (storage_.num.is_int && other.storage_.num.is_int) {
            return storage_.num.i64 == other.storage_.num.i64;
        }
        return storage_.num.f64 == other.storage_.num.f64;
    case JsonType::String: return storage_.str == other.storage_.str;
    case JsonType::Array:  return storage_.arr == other.storage_.arr;
    case JsonType::Object: return storage_.obj == other.storage_.obj;
    }
    return false;
}

bool ParseJson(std::string_view utf8_input, JsonValue& out_value, JsonParseError* out_error) {
    JsonParser parser(utf8_input);
    return parser.Parse(out_value, out_error);
}

std::string WriteJson(
    const JsonValue& value,
    bool             pretty,
    int              indent_spaces,
    bool             escape_non_ascii) {
    std::string out;
    out.reserve(512);
    WriteValueImpl(out, value, pretty, indent_spaces, escape_non_ascii, 0);
    if (pretty) {
        out.push_back('\n');
    }
    return out;
}

} // namespace sr::platform
