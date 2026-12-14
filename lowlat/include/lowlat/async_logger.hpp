#pragma once

#include <lowlat/timer.hpp>

#include <array>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <string_view>
#include <type_traits>
#include <utility>

namespace lowlat {

enum class LogLevel : std::uint8_t { Debug, Info, Warn, Error };

// Unknown enum values have a stable fallback for future formatting.
constexpr std::string_view to_string(LogLevel level) noexcept {
    switch (level) {
    case LogLevel::Debug: return "DEBUG";
    case LogLevel::Info: return "INFO";
    case LogLevel::Warn: return "WARN";
    case LogLevel::Error: return "ERROR";
    }
    return "UNKNOWN";
}

enum class LogArgumentKind : std::uint8_t {
    Empty, SignedInteger, UnsignedInteger, Boolean, Float, Double
};

namespace detail {

template <typename T>
constexpr LogArgumentKind log_argument_kind() noexcept {
    using Value = std::decay_t<T>;
    if constexpr (std::is_same_v<Value, bool>) {
        return LogArgumentKind::Boolean;
    } else if constexpr (std::is_integral_v<Value> && std::is_signed_v<Value> &&
                         std::numeric_limits<Value>::digits <=
                             std::numeric_limits<std::int64_t>::digits) {
        return LogArgumentKind::SignedInteger;
    } else if constexpr (std::is_integral_v<Value> && std::is_unsigned_v<Value> &&
                         std::numeric_limits<Value>::digits <=
                             std::numeric_limits<std::uint64_t>::digits) {
        return LogArgumentKind::UnsignedInteger;
    } else if constexpr (std::is_same_v<Value, float>) {
        return LogArgumentKind::Float;
    } else if constexpr (std::is_same_v<Value, double>) {
        return LogArgumentKind::Double;
    } else {
        return LogArgumentKind::Empty;
    }
}

}  // namespace detail

class LogArgument {
public:
    constexpr LogArgument() noexcept = default;

    template <typename T>
    static constexpr LogArgument capture(T value) noexcept {
        constexpr auto kind = detail::log_argument_kind<T>();
        static_assert(kind != LogArgumentKind::Empty, "Unsupported log argument type");
        if constexpr (kind == LogArgumentKind::SignedInteger) {
            return {kind, static_cast<std::int64_t>(value)};
        } else if constexpr (kind == LogArgumentKind::UnsignedInteger) {
            return {kind, static_cast<std::uint64_t>(value)};
        } else if constexpr (kind != LogArgumentKind::Empty) {
            return {kind, value};
        }
    }

    constexpr LogArgumentKind kind() const noexcept { return kind_; }

    // Query using a stored type. A mismatched or empty slot returns nullptr
    // without accessing an inactive union member.
    template <typename T>
    constexpr const T* get_if() const noexcept {
        if constexpr (std::is_same_v<T, std::int64_t>) {
            return kind_ == LogArgumentKind::SignedInteger ? &payload_.signed_value : nullptr;
        } else if constexpr (std::is_same_v<T, std::uint64_t>) {
            return kind_ == LogArgumentKind::UnsignedInteger ? &payload_.unsigned_value : nullptr;
        } else if constexpr (std::is_same_v<T, bool>) {
            return kind_ == LogArgumentKind::Boolean ? &payload_.boolean_value : nullptr;
        } else if constexpr (std::is_same_v<T, float>) {
            return kind_ == LogArgumentKind::Float ? &payload_.float_value : nullptr;
        } else {
            static_assert(std::is_same_v<T, double>, "Use a stored log argument type");
            return kind_ == LogArgumentKind::Double ? &payload_.double_value : nullptr;
        }
    }

private:
    union Payload {
        std::int64_t signed_value;
        std::uint64_t unsigned_value;
        bool boolean_value;
        float float_value;
        double double_value;

        constexpr explicit Payload(std::int64_t value) noexcept : signed_value(value) {}
        constexpr explicit Payload(std::uint64_t value) noexcept : unsigned_value(value) {}
        constexpr explicit Payload(bool value) noexcept : boolean_value(value) {}
        constexpr explicit Payload(float value) noexcept : float_value(value) {}
        constexpr explicit Payload(double value) noexcept : double_value(value) {}
    };

    template <typename T>
    constexpr LogArgument(LogArgumentKind kind, T value) noexcept : payload_(value), kind_(kind) {}

    Payload payload_{std::uint64_t{0}};
    LogArgumentKind kind_ = LogArgumentKind::Empty;
};

inline constexpr std::size_t kMaxLogArguments = 4;

struct LogEntry {
    std::uint64_t timestamp_ns = 0;
    // Borrowed null-terminated format text. A default entry has no format.
    const char* format = nullptr;
    LogLevel level = LogLevel::Debug;
    std::uint8_t argument_count = 0;
    std::array<LogArgument, kMaxLogArguments> arguments{};
};

static_assert(kMaxLogArguments <= std::numeric_limits<std::uint8_t>::max());
static_assert(std::is_trivially_copyable_v<LogArgument>);
static_assert(std::is_trivially_copyable_v<LogEntry>);
static_assert(std::is_nothrow_default_constructible_v<LogEntry>);
static_assert(std::is_nothrow_move_assignable_v<LogEntry>);

// The format must be null-terminated and stay valid and unchanged through
// consumption. An array reference alone cannot guarantee static storage.
// Future logging macros can encourage literals at the call site.
// Arguments are captured by value. String and pointer arguments are deferred.
// Timer::now_ns() has platform-dependent cost and may use platform clock facilities.
template <std::size_t N, typename... Args>
LogEntry make_log_entry(LogLevel level, const char (&format)[N], Args&&... args) noexcept {
    constexpr bool supported = ((detail::log_argument_kind<Args>() != LogArgumentKind::Empty) && ...);
    static_assert(sizeof...(Args) <= kMaxLogArguments, "Too many log arguments");
    static_assert(supported, "Unsupported log argument type");
    if constexpr (sizeof...(Args) <= kMaxLogArguments && supported) {
        return {Timer::now_ns(), format, level, static_cast<std::uint8_t>(sizeof...(Args)),
                {LogArgument::capture(std::forward<Args>(args))...}};
    }
}

// Reject temporary arrays as well as pointer forms, which cannot bind to
// the factory's array parameter.
template <std::size_t N, typename... Args>
LogEntry make_log_entry(LogLevel, const char (&&)[N], Args&&...) = delete;

}  // namespace lowlat
