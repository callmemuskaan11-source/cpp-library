#pragma once

#include <lowlat/spsc_ring_buffer.hpp>
#include <lowlat/timer.hpp>

#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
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
            consume(*queue, entry);
            processed = true;
        }
    }
    return processed;
}

}  // namespace detail

enum class LogSubmission : std::uint8_t { Accepted, Full, Stopped, Failed };

namespace detail {
// Only explicitly instantiated test policies observe these points.
enum class LoggerTestPoint { Admitted, Published, BeforeVisit, FlushRequested, AdmissionClosed };
}  // namespace detail

// One SPSC queue per producer and one worker. Explicit stop() and flush()
// may overlap submissions. Before destroying the logger, synchronize with
// all callers. Borrowed format strings must remain valid through consumption.
template <std::size_t Capacity = 1024, typename TestHooks = void>
class AsyncLogger {
    static_assert(Capacity != 0 && (Capacity & (Capacity - 1)) == 0,
                  "Producer queue capacity must be a nonzero power of two");
    static_assert(std::atomic<std::uint64_t>::is_always_lock_free,
                  "Logger admission and counters must be lock-free");

    using Queue = SpscRingBufferCached<LogEntry, Capacity>;

    struct alignas(kCacheLine) ProducerCounters {
        std::atomic<std::uint64_t> accepted{0};
        std::atomic<std::uint64_t> dropped{0};
    };

    struct ProducerState {
        Queue queue;
        ProducerCounters producer;
        // Only the worker reads and writes processed. Keep it off the line
        // written by the producer and off the queue's index lines.
        alignas(kCacheLine) std::uint64_t processed = 0;

        bool try_pop(LogEntry& entry) noexcept { return queue.try_pop(entry); }
    };

    struct FlushTarget {
        ProducerState* producer;
        std::uint64_t accepted;
    };

    using Registrations = std::unordered_map<std::uint64_t, ProducerState*>;
    static constexpr auto kClosed = std::uint64_t{1} << 63;
    static constexpr auto kFailed = std::uint64_t{1} << 62;
    static constexpr auto kActive = kFailed - 1;

    class Admission {
    public:
        explicit Admission(AsyncLogger& owner) : owner_(owner), result_(owner.enter()) {}
        Admission(const Admission&) = delete;
        Admission& operator=(const Admission&) = delete;
        ~Admission() {
            if (result_ == LogSubmission::Accepted) {
                // Publish this call's queue/registry changes, and acquire the
                // preceding gate RMW so the final zero includes all calls.
                owner_.admission_.fetch_sub(1, std::memory_order_acq_rel);
            }
        }
        LogSubmission result() const noexcept { return result_; }

    private:
        AsyncLogger& owner_;
        LogSubmission result_;
    };

public:
    // Open synchronously in truncate mode. The worker owns the buffered stream.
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

    // Cold preparation for the calling thread. Allocation errors propagate.
    // Queues, including those of exited threads, remain until destruction.
    bool prepare_producer() {
        const Admission admission(*this);
        if (admission.result() != LogSubmission::Accepted) {
            return false;
        }
        static_cast<void>(producer_state());
        return true;
    }

    std::size_t registered_producers() const noexcept {
        // A descriptive count only; no access to the registry is granted.
        return published_count_.load(std::memory_order_relaxed);
    }

    // Saturating sum of full-queue attempts. Live reads can mix observations
    // from different producers. Counts are exact after quiescence up to
    // UINT64_MAX and are retained after stop().
    std::uint64_t dropped_count() const {
        const std::lock_guard<std::mutex> lock(registry_mutex_);
        constexpr auto max = std::numeric_limits<std::uint64_t>::max();
        std::uint64_t total = 0;
        for (const auto& producer : producers_) {
            // Statistics only; no other state is published through this count.
            const auto count = producer->producer.dropped.load(std::memory_order_relaxed);
            total += count > max - total ? max - total : count;
        }
        return total;
    }

    // A single drop-newest queue attempt. Exceptions from cold registration
    // (or exhaustion of the 64-bit accepted sequence) propagate, without
    // counting as drops. Acceptance means queued. Clock costs are platform-dependent.
    template <std::size_t N, typename... Args>
    LogSubmission log_result(LogLevel level, const char (&format)[N], Args&&... args) {
        const Admission admission(*this);
        if (admission.result() != LogSubmission::Accepted) {
            return admission.result();
        }
        test_point(detail::LoggerTestPoint::Admitted);
        auto& state = producer_state();
        // Single writer. This reads only the producer's own sequence.
        const auto accepted = state.producer.accepted.load(std::memory_order_relaxed);
        constexpr auto max = std::numeric_limits<std::uint64_t>::max();
        if (accepted == max) {
            throw std::overflow_error("AsyncLogger producer sequence exhausted");
        }
        if (!state.queue.try_push(make_log_entry(level, format, std::forward<Args>(args)...))) {
            // Only this producer writes dropped. Concurrent readers need
            // atomicity, but the statistic publishes no other data.
            const auto dropped = state.producer.dropped.load(std::memory_order_relaxed);
            if (dropped != max) {
                state.producer.dropped.store(dropped + 1, std::memory_order_relaxed);
            }
            return LogSubmission::Full;
        }
        test_point(detail::LoggerTestPoint::Published);
        // The flush target is published only after successful queue publication.
        state.producer.accepted.store(accepted + 1, std::memory_order_release);
        return LogSubmission::Accepted;
    }

    template <std::size_t N, typename... Args>
    LogSubmission log_result(LogLevel, const char (&&)[N], Args&&...) = delete;

    template <std::size_t N, typename... Args>
    bool log(LogLevel level, const char (&format)[N], Args&&... args) {
        return log_result(level, format, std::forward<Args>(args)...) == LogSubmission::Accepted;
    }

    template <std::size_t N, typename... Args>
    bool log(LogLevel, const char (&&)[N], Args&&...) = delete;

    // Snapshot per-producer targets and have the worker flush the stream
    // when they are met. Overlapping calls may be included in the snapshot;
    // registrations after the membership snapshot are outside its targets.
    // Stream flush does not provide physical disk durability.
    void flush() {
        const std::lock_guard<std::mutex> lifecycle(lifecycle_mutex_);
        if (!worker_.joinable()) {
            report_failure();  // Joining already synchronized with the worker.
            return;
        }

        std::unique_lock<std::mutex> request(flush_mutex_);
        report_failure();
        // Acquire completed admission releases before taking the targets.
        // This RMW preserves the gate flags and in-flight count.
        admission_.fetch_or(0, std::memory_order_acq_rel);
        {
            const std::lock_guard<std::mutex> registry(registry_mutex_);
            flush_targets_.clear();
            flush_targets_.reserve(producers_.size());
            for (const auto& producer : producers_) {
                // Acquire each published sequence after its queue push.
                const auto target = producer->producer.accepted.load(std::memory_order_acquire);
                flush_targets_.push_back({producer.get(), target});
            }
        }
        flush_pending_ = true;
        test_point(detail::LoggerTestPoint::FlushRequested);
        flush_done_.wait(request, [this] { return !flush_pending_ || failure_ != nullptr; });
        report_failure();
    }

    // Serialize with other stop and flush callers. On success, all admitted
    // successful submissions have been written, flushed, and the file closed.
    // After failure, accepted entries may be lost and callers see the original error.
    void stop() {
        const std::lock_guard<std::mutex> lifecycle(lifecycle_mutex_);
        finish();
        report_failure();
    }

private:
    static void test_point(detail::LoggerTestPoint point) noexcept {
        if constexpr (!std::is_void_v<TestHooks>) {
            TestHooks::at(point);
        }
    }

    LogSubmission enter() {
        // A relaxed initial observation is speculative; the successful CAS
        // orders the increment with closure in the gate's modification order.
        auto state = admission_.load(std::memory_order_relaxed);
        for (;;) {
            if ((state & kClosed) != 0) {
                return (state & kFailed) != 0 ? LogSubmission::Failed : LogSubmission::Stopped;
            }
            if ((state & kActive) == kActive) {
                throw std::overflow_error("AsyncLogger admission count exhausted");
            }
            // Acq_rel keeps all successful gate RMWs in one happens-before
            // chain. On failure, only the new bits are needed to retry.
            if (admission_.compare_exchange_weak(state, state + 1, std::memory_order_acq_rel,
                                                 std::memory_order_relaxed)) {
                return LogSubmission::Accepted;
            }
        }
    }

    ProducerState& producer_state() {
        // Borrowed pointers only. TLS destruction never calls into a logger.
        // The non-reused identity prevents reading an old queue pointer.
        static thread_local Registrations registrations;
        const auto found = registrations.find(identity_);
        if (found != registrations.end()) {
            return *found->second;
        }

        auto producer = std::make_unique<ProducerState>();
        auto* const address = producer.get();
        const auto cached = registrations.emplace(identity_, nullptr).first;
        try {
            const std::lock_guard<std::mutex> lock(registry_mutex_);
            producers_.push_back(std::move(producer));
            // Publish the initialized addition; the mutex protects the vector.
            published_count_.store(producers_.size(), std::memory_order_release);
        } catch (...) {
            registrations.erase(cached);
            throw;
        }
        cached->second = address;
        return *address;
    }

    void refresh_snapshot(std::vector<ProducerState*>& snapshot) {
        // Acquire the registration publication before refreshing membership.
        if (published_count_.load(std::memory_order_acquire) != snapshot.size()) {
            const std::lock_guard<std::mutex> lock(registry_mutex_);
            for (std::size_t i = snapshot.size(); i < producers_.size(); ++i) {
                snapshot.push_back(producers_[i].get());
            }
        }
    }

    void service_flush(std::ostream& output) {
        {
            const std::lock_guard<std::mutex> lock(flush_mutex_);
            if (!flush_pending_) {
                return;
            }
            for (const auto& target : flush_targets_) {
                if (target.producer->processed < target.accepted) {
                    return;
                }
            }
        }
        output.flush();
        {
            const std::lock_guard<std::mutex> lock(flush_mutex_);
            flush_pending_ = false;
        }
        flush_done_.notify_one();
    }

    void consume(std::ofstream& output) noexcept {
        try {
            constexpr auto idle_delay = std::chrono::microseconds(100);
            std::vector<ProducerState*> snapshot;
            const auto write = [&](ProducerState& producer, const LogEntry& entry) {
                output << '[' << entry.timestamp_ns << "] [" << to_string(entry.level) << "] "
                       << format_log_message(entry) << '\n';
                ++producer.processed;
            };
            for (;;) {
                test_point(detail::LoggerTestPoint::BeforeVisit);
                // The closed, zero-active state acquires the chained releases
                // of every admitted call before selecting final membership.
                if ((admission_.load(std::memory_order_acquire) & (kClosed | kActive)) == kClosed) {
                    break;
                }
                refresh_snapshot(snapshot);
                const bool processed = detail::visit_log_queues(snapshot, write);
                service_flush(output);
                if (!processed) {
                    std::this_thread::sleep_for(idle_delay);
                }
            }
            refresh_snapshot(snapshot);
            while (detail::visit_log_queues(snapshot, write)) {}
            output.flush();
            output.close();
        } catch (...) {
            {
                const std::lock_guard<std::mutex> lock(flush_mutex_);
                failure_ = std::current_exception();
                // Reject further admissions without discarding the active
                // count; keep this RMW in the admission synchronization chain.
                admission_.fetch_or(kClosed | kFailed, std::memory_order_acq_rel);
            }
            flush_done_.notify_one();
        }
    }

    // Called by a lifecycle-lock holder or the externally synchronized destructor.
    void finish() noexcept {
        if (!worker_.joinable()) {
            return;
        }
        // Atomically close admission while preserving already admitted calls.
        admission_.fetch_or(kClosed, std::memory_order_acq_rel);
        test_point(detail::LoggerTestPoint::AdmissionClosed);
        // Also settle calls if the worker has already exited with an error.
        while ((admission_.load(std::memory_order_acquire) & kActive) != 0) {
            std::this_thread::sleep_for(std::chrono::microseconds(100));
        }
        worker_.join();
    }

    // Access under flush_mutex_, or after join. The lifecycle mutex serializes
    // public reporters; destruction is externally synchronized.
    void report_failure() {
        if (failure_) {
            failure_reported_ = true;
            std::rethrow_exception(failure_);
        }
    }

    // Shared hot RMWs have a dedicated line and do not invalidate the cold
    // registry, request, or join state.
    alignas(kCacheLine) std::atomic<std::uint64_t> admission_{0};
    alignas(kCacheLine) mutable std::mutex registry_mutex_;
    std::vector<std::unique_ptr<ProducerState>> producers_;
    std::atomic<std::size_t> published_count_{0};
    const std::uint64_t identity_ = detail::next_logger_identity();
    std::mutex lifecycle_mutex_;
    std::mutex flush_mutex_;
    std::condition_variable flush_done_;
    std::vector<FlushTarget> flush_targets_;
    bool flush_pending_ = false;
    std::exception_ptr failure_;
    bool failure_reported_ = false;
    std::thread worker_;
};

}  // namespace lowlat

// The format is part of __VA_ARGS__, which is always nonempty in C++17.
// Each expression appears once and the boolean submission result is preserved.
#define LOG_DEBUG(logger, ...) ((logger).log(::lowlat::LogLevel::Debug, __VA_ARGS__))
#define LOG_INFO(logger, ...) ((logger).log(::lowlat::LogLevel::Info, __VA_ARGS__))
#define LOG_WARN(logger, ...) ((logger).log(::lowlat::LogLevel::Warn, __VA_ARGS__))
#define LOG_ERROR(logger, ...) ((logger).log(::lowlat::LogLevel::Error, __VA_ARGS__))
