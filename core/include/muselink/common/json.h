#pragma once
#include "muselink/common/status.h"
#include <map>
#include <string_view>
#include <type_traits>
#include <variant>
#include <vector>

namespace muselink {
class JsonValue {
public:
    using Array = std::vector<JsonValue>;
    using Object = std::map<std::string, JsonValue, std::less<>>;
    JsonValue() : data_(nullptr) {}
    JsonValue(std::nullptr_t) : data_(nullptr) {}
    JsonValue(bool x) : data_(x) {}
    template <class T, std::enable_if_t<std::is_integral_v<T> && !std::is_same_v<T,bool>, int> = 0>
    JsonValue(T x) : data_(static_cast<int64_t>(x)) {}
    JsonValue(double x);
    JsonValue(const char* x) : data_(std::string(x)) {}
    JsonValue(std::string x) : data_(std::move(x)) {}
    JsonValue(Array x) : data_(std::move(x)) {}
    JsonValue(Object x) : data_(std::move(x)) {}
    bool IsNull() const { return std::holds_alternative<std::nullptr_t>(data_); }
    bool IsBool() const { return std::holds_alternative<bool>(data_); }
    bool IsInt() const { return std::holds_alternative<int64_t>(data_); }
    bool IsDouble() const { return std::holds_alternative<double>(data_); }
    bool IsNumber() const { return IsInt() || IsDouble(); }
    bool IsString() const { return std::holds_alternative<std::string>(data_); }
    bool IsArray() const { return std::holds_alternative<Array>(data_); }
    bool IsObject() const { return std::holds_alternative<Object>(data_); }
    bool Bool(bool fallback=false) const { return IsBool() ? std::get<bool>(data_) : fallback; }
    int64_t Int(int64_t fallback=0) const { return IsInt() ? std::get<int64_t>(data_) : fallback; }
    double Number(double fallback=0) const { return IsDouble() ? std::get<double>(data_) : IsInt() ? static_cast<double>(Int()) : fallback; }
    std::string String(std::string fallback={}) const { return IsString() ? std::get<std::string>(data_) : std::move(fallback); }
    const Array& Items() const { return std::get<Array>(data_); }
    const Object& Fields() const { return std::get<Object>(data_); }
    Object& Fields() { return std::get<Object>(data_); }
    bool Has(std::string_view key) const { return IsObject() && Fields().find(key)!=Fields().end(); }
    const JsonValue& Get(std::string_view key) const;
    JsonValue& operator[](const std::string& key) { return Fields()[key]; }
    std::string DumpCanonical() const;
    std::string DumpCompact() const { return DumpCanonical(); }
    bool operator==(const JsonValue& other) const { return data_ == other.data_; }
private:
    std::variant<std::nullptr_t,bool,int64_t,double,std::string,Array,Object> data_;
};
using Json = JsonValue;
using Obj = Json::Object;
using Arr = Json::Array;
Result<Json> ParseJsonStrict(std::string_view input, size_t max_depth=64);
size_t Utf8Length(std::string_view text);
std::string Utf8Clip(std::string_view text, size_t characters, size_t bytes=std::string::npos);
} // namespace muselink
