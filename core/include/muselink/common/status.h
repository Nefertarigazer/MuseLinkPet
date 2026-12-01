#pragma once
#include <cstdint>
#include <optional>
#include <stdexcept>
#include <string>
#include <utility>

namespace muselink {
template <class Traits> class UniqueResource {
public:
    using Type = typename Traits::Type;
    explicit UniqueResource(Type value=Traits::invalid()) noexcept : value_(value) {}
    ~UniqueResource() { reset(); }
    UniqueResource(const UniqueResource&)=delete;
    UniqueResource& operator=(const UniqueResource&)=delete;
    UniqueResource(UniqueResource&& rhs) noexcept : value_(rhs.release()) {}
    UniqueResource& operator=(UniqueResource&& rhs) noexcept { if(this!=&rhs) reset(rhs.release()); return *this; }
    Type get() const noexcept { return value_; }
    Type release() noexcept { return std::exchange(value_,Traits::invalid()); }
    void reset(Type value=Traits::invalid()) noexcept {
        if(value_!=Traits::invalid()) Traits::close(value_);
        value_=value;
    }
    explicit operator bool() const noexcept { return value_!=Traits::invalid(); }
private:
    Type value_;
};
inline constexpr const char* kExecutorVersion = "4.1.0";
enum class TriState : uint8_t { kVerified, kFailed, kUnknown };

struct Status {
    bool ok = true;
    std::string code, detail;
    static Status Error(std::string code, std::string detail = {}) {
        return {false, std::move(code), std::move(detail)};
    }
    void Require() const {
        if (!ok) throw std::runtime_error(code + (detail.empty() ? "" : ": " + detail));
    }
};
template <class T> struct Result {
    std::optional<T> value;
    Status status;
    Result(T v) : value(std::move(v)) {}
    Result(Status error) : status(std::move(error)) {}
    explicit operator bool() const { return value.has_value(); }
    T Take() { status.Require(); return std::move(value.value()); }
};
} // namespace muselink
