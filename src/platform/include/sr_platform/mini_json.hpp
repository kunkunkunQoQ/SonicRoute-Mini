#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace sr::platform {

inline constexpr size_t kJsonMaxDepth      = 16;
inline constexpr size_t kJsonMaxInputBytes = 1024u * 1024u; // 1 MiB

enum class JsonType : uint8_t {
    Null = 0,
    Bool,
    Number,
    String,
    Array,
    Object,
};

struct JsonParseError {
    size_t      offset  = 0;
    uint32_t    line    = 1;
    uint32_t    column  = 1;
    const char* message = "";
};

// Tagged-union RFC 8259 JSON value (zero std::variant, zero std::unordered_map)
class JsonValue {
public:
    using Array  = std::vector<JsonValue>;
    using Object = std::vector<std::pair<std::string, JsonValue>>;

    JsonValue() noexcept = default;
    JsonValue(std::nullptr_t) noexcept {}
    explicit JsonValue(bool value) noexcept;
    explicit JsonValue(int value) noexcept;
    explicit JsonValue(int64_t value) noexcept;
    explicit JsonValue(uint32_t value) noexcept;
    explicit JsonValue(double value) noexcept;
    explicit JsonValue(std::string value) noexcept;
    explicit JsonValue(std::string_view value);
    explicit JsonValue(const char* value);
    explicit JsonValue(Array value) noexcept;
    explicit JsonValue(Object value) noexcept;

    JsonValue(const JsonValue& other);
    JsonValue(JsonValue&& other) noexcept;
    JsonValue& operator=(const JsonValue& other);
    JsonValue& operator=(JsonValue&& other) noexcept;
    ~JsonValue() noexcept;

    [[nodiscard]] static JsonValue MakeNull() noexcept { return JsonValue(); }
    [[nodiscard]] static JsonValue MakeBool(bool v) noexcept { return JsonValue(v); }
    [[nodiscard]] static JsonValue MakeInt(int64_t v) noexcept { return JsonValue(v); }
    [[nodiscard]] static JsonValue MakeDouble(double v) noexcept { return JsonValue(v); }
    [[nodiscard]] static JsonValue MakeString(std::string v) noexcept { return JsonValue(std::move(v)); }
    [[nodiscard]] static JsonValue MakeString(std::string_view v) { return JsonValue(v); }
    [[nodiscard]] static JsonValue MakeString(const char* v) { return JsonValue(v); }
    [[nodiscard]] static JsonValue MakeArray() noexcept { return JsonValue(Array{}); }
    [[nodiscard]] static JsonValue MakeObject() noexcept { return JsonValue(Object{}); }

    [[nodiscard]] JsonType Type() const noexcept { return type_; }
    [[nodiscard]] bool IsNull() const noexcept { return type_ == JsonType::Null; }
    [[nodiscard]] bool IsBool() const noexcept { return type_ == JsonType::Bool; }
    [[nodiscard]] bool IsNumber() const noexcept { return type_ == JsonType::Number; }
    [[nodiscard]] bool IsInteger() const noexcept { return type_ == JsonType::Number && storage_.num.is_int; }
    [[nodiscard]] bool IsString() const noexcept { return type_ == JsonType::String; }
    [[nodiscard]] bool IsArray() const noexcept { return type_ == JsonType::Array; }
    [[nodiscard]] bool IsObject() const noexcept { return type_ == JsonType::Object; }

    [[nodiscard]] bool AsBool(bool fallback = false) const noexcept;
    [[nodiscard]] double AsDouble(double fallback = 0.0) const noexcept;
    [[nodiscard]] int64_t AsInt64(int64_t fallback = 0) const noexcept;
    [[nodiscard]] int AsInt(int fallback = 0) const noexcept;
    [[nodiscard]] const std::string& AsString() const noexcept;
    [[nodiscard]] const Array& AsArray() const noexcept;
    [[nodiscard]] const Object& AsObject() const noexcept;

    // Mutable container helpers (auto-convert Null if needed for Set/Push)
    [[nodiscard]] Array* TryArray() noexcept { return type_ == JsonType::Array ? &storage_.arr : nullptr; }
    [[nodiscard]] Object* TryObject() noexcept { return type_ == JsonType::Object ? &storage_.obj : nullptr; }

    void Push(JsonValue value);
    void Set(std::string_view key, JsonValue value);

    [[nodiscard]] const JsonValue* Find(std::string_view key) const noexcept;
    [[nodiscard]] JsonValue* Find(std::string_view key) noexcept;
    [[nodiscard]] bool HasKey(std::string_view key) const noexcept { return Find(key) != nullptr; }
    [[nodiscard]] size_t Size() const noexcept;

    [[nodiscard]] bool operator==(const JsonValue& other) const noexcept;
    [[nodiscard]] bool operator!=(const JsonValue& other) const noexcept { return !(*this == other); }

private:
    struct NumData {
        double  f64    = 0.0;
        int64_t i64    = 0;
        bool    is_int = false;
    };

    union Storage {
        bool        b;
        NumData     num;
        std::string str;
        Array       arr;
        Object      obj;

        Storage() noexcept : b(false) {}
        ~Storage() noexcept {}
    };

    void Destroy() noexcept;
    void CopyFrom(const JsonValue& other);
    void MoveFrom(JsonValue&& other) noexcept;

    JsonType type_ = JsonType::Null;
    Storage  storage_{};
};

// Strict RFC 8259 UTF-8 JSON parser (max depth 16, max input 1 MiB)
[[nodiscard]] bool ParseJson(
    std::string_view utf8_input,
    JsonValue&       out_value,
    JsonParseError*  out_error = nullptr);

// UTF-8 JSON writer without BOM.
// When escape_non_ascii is true, encodes non-ASCII codepoints as \uXXXX (and UTF-16 surrogate pairs).
[[nodiscard]] std::string WriteJson(
    const JsonValue& value,
    bool             pretty = true,
    int              indent_spaces = 2,
    bool             escape_non_ascii = false);

} // namespace sr::platform
