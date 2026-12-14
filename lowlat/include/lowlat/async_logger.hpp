#pragma once

#include <lowlat/spsc_ring_buffer.hpp>
#include <lowlat/timer.hpp>

#include <array>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <exception>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <limits>
#include <locale>
#include <memory>
#include <mutex>
#include <sstream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <type_traits>
#include <unordered_map>
#include <utility>
#include <vector>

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

namespace detail {

inline bool append_log_argument(std::ostream& output, const LogArgument& argument) {
    switch (argument.kind()) {
    case LogArgumentKind::SignedInteger:
        output << *argument.get_if<std::int64_t>();
        return true;
    case LogArgumentKind::UnsignedInteger:
        output << *argument.get_if<std::uint64_t>();
        return true;
    case LogArgumentKind::Boolean:
        output << (*argument.get_if<bool>() ? "true" : "false");
        return true;
    case LogArgumentKind::Float:
        output << std::setprecision(std::numeric_limits<float>::max_digits10)
               << *argument.get_if<float>();
        return true;
    case LogArgumentKind::Double:
        output << std::setprecision(std::numeric_limits<double>::max_digits10)
               << *argument.get_if<double>();
        return true;
    case LogArgumentKind::Empty:
        return false;
    }
    return false;
}

}  // namespace detail

// Consumer-side formatting. {} consumes one argument in order. {{ and }}
// emit literal braces. All other brace syntax, missing/excess arguments,
// empty referenced slots, and missing format text return [FORMAT ERROR].
// Classic-locale defaultfloat uses max_digits10 for each floating type.
// Escape CR and LF so a message can occupy one physical file record.
inline std::string format_log_message(const LogEntry& entry) {
    constexpr auto error = "[FORMAT ERROR]";
    if (entry.format == nullptr || entry.argument_count > entry.arguments.size()) {
        return error;
    }

    std::ostringstream output;
    output.imbue(std::locale::classic());
    output.exceptions(std::ios::badbit | std::ios::failbit);
    std::size_t argument = 0;
    for (const char* text = entry.format; *text != '\0'; ++text) {
        const char ch = *text;
        if (ch == '{' || ch == '}') {
            if (text[1] == ch) {
                output.put(ch);
                ++text;
            } else if (ch == '{' && text[1] == '}' && argument < entry.argument_count &&
                       detail::append_log_argument(output, entry.arguments[argument])) {
                ++argument;
                ++text;
            } else {
                return error;
            }
        } else if (ch == '\r') {
            output << "\\r";
        } else if (ch == '\n') {
            output << "\\n";
        } else {
            output.put(ch);
        }
    }
    return argument == entry.argument_count ? output.str() : error;
}

namespace detail {

inline std::uint64_t next_logger_identity() {
    static std::atomic<std::uint64_t> next{1};
    // Identity allocation only needs uniqueness. It publishes no other state.
    auto id = next.load(std::memory_order_relaxed);
    for (;;) {
        if (id == std::numeric_limits<std::uint64_t>::max()) {
            throw std::overflow_error("AsyncLogger instance identities exhausted");
        }
        // Saturate instead of wrapping so a cached identity can never match
        // a later logger, even when its address is reused.
        if (next.compare_exchange_weak(id, id + 1, std::memory_order_relaxed,
                                       std::memory_order_relaxed)) {
            return id;
        }
    }
}

template <typename Queues, typename Consume>
bool visit_log_queues(const Queues& queues, Consume&& consume) {
    constexpr std::size_t batch_limit = 64;
    bool processed = false;
    LogEntry entry;
    for (auto* queue : queues) {
        for (std::size_t count = 0; count < batch_limit && queue->try_pop(entry); ++count) {
            consume(entry);
            processed = true;
        }
    }
    return processed;
}

}  // namespace detail

// One SPSC queue per producer thread and one worker. Quiesce and synchronize
// with every producer before stop() or destruction starts. Registration and
// submission must not overlap shutdown. Calls to stop() must be sequential.
// The logger and borrowed format strings must outlive consumption.
template <std::size_t Capacity = 1024>
class AsyncLogger {
    static_assert(Capacity != 0 && (Capacity & (Capacity - 1)) == 0,
                  "Producer queue capacity must be a nonzero power of two");
    static_assert(std::atomic<bool>::is_always_lock_free, "Logger flags must be lock-free");

    using Queue = SpscRingBufferCached<LogEntry, Capacity>;
    using Registrations = std::unordered_map<std::uint64_t, Queue*>;

public:
    // Open synchronously in truncate mode. Ownership of the buffered stream
    // moves to the worker, which flushes and closes it on normal shutdown.
    explicit AsyncLogger(const std::filesystem::path& path) {
        std::ofstream output;
        output.imbue(std::locale::classic());
        output.exceptions(std::ios::badbit | std::ios::failbit);
        output.open(path, std::ios::out | std::ios::trunc | std::ios::binary);
        worker_ = std::thread([this, output = std::move(output)]() mutable {
            consume(output);
        });
    }

    AsyncLogger(const AsyncLogger&) = delete;
    AsyncLogger& operator=(const AsyncLogger&) = delete;
    AsyncLogger(AsyncLogger&&) = delete;
    AsyncLogger& operator=(AsyncLogger&&) = delete;

    ~AsyncLogger() noexcept {
        finish();
        if (failure_ && !failure_reported_) {
            std::fputs("LowLat AsyncLogger: background output failed; accepted entries may be lost\n",
                       stderr);
        }
    }

    // Cold preparation for the calling thread. Repeated calls reuse its queue.
    // Allocation and registration errors propagate. There is no fixed producer
    // limit; queues, including those of exited threads, are retained until
    // logger destruction.
    bool prepare_producer() {
        if (!accepting()) {
            return false;
        }
        static_cast<void>(producer_queue());
        return true;
    }

    // Diagnostic count of published queues, including those of exited threads.
    std::size_t registered_producers() const noexcept {
        // The count is descriptive and does not grant access to the registry.
        return published_count_.load(std::memory_order_relaxed);
    }

    // First submission may throw while registering. An established producer
    // looks up its queue and attempts one push without a registry lock or
    // allocation. Full, stopped, and observed worker failures return false.
    // Acceptance means queued. The clock has platform-dependent timing costs.
    template <std::size_t N, typename... Args>
    bool log(LogLevel level, const char (&format)[N], Args&&... args) {
        if (!accepting()) {
            return false;
        }
        auto& queue = producer_queue();
        return queue.try_push(make_log_entry(level, format, std::forward<Args>(args)...));
    }

    template <std::size_t N, typename... Args>
    bool log(LogLevel, const char (&&)[N], Args&&...) = delete;

    // Drain, flush, and join. Repeated calls report the same worker exception
    // if output failed. Accepted entries may be lost after such a failure.
    void stop() {
        finish();
        if (failure_) {
            failure_reported_ = true;
            std::rethrow_exception(failure_);
        }
    }

private:
    bool accepting() const noexcept {
        // Shutdown is ordered after producer quiescence. Failure is only a
        // rejection flag here; the exception is published by joining.
        return !stop_requested_.load(std::memory_order_relaxed) &&
               !failed_.load(std::memory_order_relaxed);
    }

    Queue& producer_queue() {
        // Borrowed pointers only. TLS destruction never calls into a logger.
        // Entries can outlive their queues but are only read on a matching,
        // non-reused logger identity while that logger is alive.
        static thread_local Registrations registrations;
        const auto found = registrations.find(identity_);
        if (found != registrations.end()) {
            return *found->second;
        }

        auto queue = std::make_unique<Queue>();
        auto* const address = queue.get();
        const auto cached = registrations.emplace(identity_, nullptr).first;
        try {
            const std::lock_guard<std::mutex> lock(registry_mutex_);
            queues_.push_back(std::move(queue));
            // Publish the initialized addition. The mutex protects the vector
            // itself; the count lets the worker skip an unchanged snapshot.
            published_count_.store(queues_.size(), std::memory_order_release);
        } catch (...) {
            registrations.erase(cached);
            throw;
        }
        cached->second = address;
        return *address;
    }

    void refresh_snapshot(std::vector<Queue*>& snapshot) {
        // Acquire the registration publication before refreshing membership.
        if (published_count_.load(std::memory_order_acquire) != snapshot.size()) {
            const std::lock_guard<std::mutex> lock(registry_mutex_);
            for (std::size_t i = snapshot.size(); i < queues_.size(); ++i) {
                snapshot.push_back(queues_[i].get());
            }
        }
    }

    static void write_entry(std::ostream& output, const LogEntry& entry) {
        output << '[' << entry.timestamp_ns << "] [" << to_string(entry.level) << "] "
               << format_log_message(entry) << '\n';
    }

    void consume(std::ofstream& output) noexcept {
        try {
            constexpr auto idle_delay = std::chrono::microseconds(100);
            std::vector<Queue*> snapshot;
            const auto write = [&](const LogEntry& entry) { write_entry(output, entry); };
            // Acquire the owner's release so final-drain pops observe all
            // publications from all already quiesced producers.
            while (!stop_requested_.load(std::memory_order_acquire)) {
                refresh_snapshot(snapshot);
                if (!detail::visit_log_queues(snapshot, write)) {
                    std::this_thread::sleep_for(idle_delay);
                }
            }
            refresh_snapshot(snapshot);
            while (detail::visit_log_queues(snapshot, write)) {}
            output.flush();
            output.close();
        } catch (...) {
            failure_ = std::current_exception();
            // Only the boolean is consumed before join; no data publication
            // depends on this store.
            failed_.store(true, std::memory_order_relaxed);
        }
    }

    void finish() noexcept {
        if (worker_.joinable()) {
            // Publish producer quiescence to the worker's final drain.
            stop_requested_.store(true, std::memory_order_release);
            worker_.join();
        }
    }

    const std::uint64_t identity_ = detail::next_logger_identity();
    std::mutex registry_mutex_;
    std::vector<std::unique_ptr<Queue>> queues_;
    std::atomic<std::size_t> published_count_{0};
    // Both flags are written only on cold lifecycle transitions. Keep them
    // compact; the queue already separates its hot producer/consumer indices.
    std::atomic<bool> stop_requested_{false};
    std::atomic<bool> failed_{false};
    std::exception_ptr failure_;
    bool failure_reported_ = false;  // Only the lifecycle owner accesses this.
    std::thread worker_;
};

}  // namespace lowlat
