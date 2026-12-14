#include <lowlat/async_logger.hpp>
#include <lowlat/spsc_ring_buffer.hpp>

#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <bitset>
#include <charconv>
#include <chrono>
#include <condition_variable>
#include <cmath>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <future>
#include <iostream>
#include <initializer_list>
#include <limits>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <type_traits>
#include <utility>
#include <vector>

namespace {

using lowlat::LogArgument;
using lowlat::LogArgumentKind;
using lowlat::LogEntry;
using lowlat::LogLevel;
using lowlat::make_log_entry;

template <typename T>
void expect_argument(const LogArgument& argument, LogArgumentKind kind, T expected) {
    EXPECT_EQ(argument.kind(), kind);
    const auto* value = argument.get_if<T>();
    ASSERT_NE(value, nullptr);
    EXPECT_EQ(*value, expected);
}

static_assert(std::is_same_v<std::underlying_type_t<LogLevel>, std::uint8_t>);
static_assert(std::is_trivially_copyable_v<LogArgument>);
static_assert(std::is_trivially_copyable_v<LogEntry>);
static_assert(std::is_nothrow_default_constructible_v<LogEntry>);
static_assert(std::is_nothrow_move_assignable_v<LogEntry>);
static_assert(std::is_same_v<decltype(LogEntry::arguments),
                             std::array<LogArgument, lowlat::kMaxLogArguments>>);
static_assert(lowlat::kMaxLogArguments == 4);
static_assert(noexcept(make_log_entry(LogLevel::Debug, "{}", 1)));
static_assert(lowlat::to_string(LogLevel::Info) == "INFO");
static_assert(noexcept(lowlat::to_string(LogLevel::Info)));
static_assert(*LogArgument::capture(-1).get_if<std::int64_t>() == -1);

TEST(LogEntryTest, NamesEveryLevelAndHandlesUnknownValues) {
    EXPECT_EQ(lowlat::to_string(LogLevel::Debug), "DEBUG");
    EXPECT_EQ(lowlat::to_string(LogLevel::Info), "INFO");
    EXPECT_EQ(lowlat::to_string(LogLevel::Warn), "WARN");
    EXPECT_EQ(lowlat::to_string(LogLevel::Error), "ERROR");
    EXPECT_EQ(lowlat::to_string(static_cast<LogLevel>(255)), "UNKNOWN");
}

TEST(LogEntryTest, InitializesDefaultAndZeroArgumentEntries) {
    const LogEntry empty;
    EXPECT_EQ(empty.timestamp_ns, 0U);
    EXPECT_EQ(empty.format, nullptr);
    EXPECT_EQ(empty.level, LogLevel::Debug);
    EXPECT_EQ(empty.argument_count, 0U);

    constexpr char format[] = "ready";
    const auto entry = make_log_entry(LogLevel::Warn, format);
    EXPECT_EQ(entry.format, &format[0]);
    EXPECT_EQ(entry.level, LogLevel::Warn);
    EXPECT_EQ(entry.argument_count, 0U);
    for (const auto& argument : empty.arguments) {
        EXPECT_EQ(argument.kind(), LogArgumentKind::Empty);
    }
    for (const auto& argument : entry.arguments) {
        EXPECT_EQ(argument.kind(), LogArgumentKind::Empty);
        EXPECT_EQ(argument.get_if<std::uint64_t>(), nullptr);
    }
}

TEST(LogEntryTest, CapturesOneArgumentAndLeavesOtherSlotsEmpty) {
    const auto entry = make_log_entry(LogLevel::Debug, "{}", static_cast<short>(-17));
    EXPECT_EQ(entry.argument_count, 1U);
    expect_argument(entry.arguments[0], LogArgumentKind::SignedInteger, std::int64_t{-17});
    EXPECT_EQ(entry.arguments[0].get_if<bool>(), nullptr);
    for (std::size_t i = 1; i < entry.arguments.size(); ++i) {
        EXPECT_EQ(entry.arguments[i].kind(), LogArgumentKind::Empty);
    }
}

TEST(LogEntryTest, PreservesIntegerExtremesAndBooleanType) {
    constexpr auto min = std::numeric_limits<std::int64_t>::min();
    constexpr auto max = std::numeric_limits<std::int64_t>::max();
    constexpr auto unsigned_max = std::numeric_limits<std::uint64_t>::max();
    const auto entry = make_log_entry(LogLevel::Error, "{} {} {} {}", min, max, unsigned_max, true);
    EXPECT_EQ(entry.argument_count, lowlat::kMaxLogArguments);
    expect_argument(entry.arguments[0], LogArgumentKind::SignedInteger, min);
    expect_argument(entry.arguments[1], LogArgumentKind::SignedInteger, max);
    expect_argument(entry.arguments[2], LogArgumentKind::UnsignedInteger, unsigned_max);
    expect_argument(entry.arguments[3], LogArgumentKind::Boolean, true);
    EXPECT_EQ(entry.arguments[3].get_if<std::uint64_t>(), nullptr);
}

TEST(LogEntryTest, KeepsFloatAndDoubleDistinctAndPreservesSignedZero) {
    const auto entry = make_log_entry(LogLevel::Info, "{} {} {}", -0.0f, 250.75, 1.25f);
    expect_argument(entry.arguments[0], LogArgumentKind::Float, -0.0f);
    const auto* zero = entry.arguments[0].get_if<float>();
    ASSERT_NE(zero, nullptr);
    EXPECT_TRUE(std::signbit(*zero));
    expect_argument(entry.arguments[1], LogArgumentKind::Double, 250.75);
    expect_argument(entry.arguments[2], LogArgumentKind::Float, 1.25f);
    EXPECT_EQ(entry.arguments[1].get_if<float>(), nullptr);
}

TEST(LogEntryTest, CapturesMixedLvaluesByValueInArgumentOrder) {
    int id = -31;
    unsigned count = 7;
    bool active = false;
    double price = 25.5;
    const auto entry = make_log_entry(LogLevel::Info, "{} {} {} {}", id, count, active, price);
    id = 4;
    count = 10;
    active = true;
    price = 42;

    expect_argument(entry.arguments[0], LogArgumentKind::SignedInteger, std::int64_t{-31});
    expect_argument(entry.arguments[1], LogArgumentKind::UnsignedInteger, std::uint64_t{7});
    expect_argument(entry.arguments[2], LogArgumentKind::Boolean, false);
    expect_argument(entry.arguments[3], LogArgumentKind::Double, 25.5);
    EXPECT_EQ(id, 4);
    EXPECT_EQ(count, 10U);
    EXPECT_TRUE(active);
    EXPECT_EQ(price, 42.0);
}

TEST(LogEntryTest, RecordsTimestampDuringConstruction) {
    const auto before = lowlat::Timer::now_ns();
    const auto entry = make_log_entry(LogLevel::Info, "timestamp");
    const auto after = lowlat::Timer::now_ns();
    EXPECT_GE(entry.timestamp_ns, before);
    EXPECT_LE(entry.timestamp_ns, after);
}

TEST(LogEntryTest, TransfersMetadataAndEveryArgumentTypeThroughCachedQueue) {
    static constexpr char first_format[] = "{} {} {} {}";
    static constexpr char second_format[] = "{}";
    const auto first = make_log_entry(LogLevel::Error, first_format, -43, 11u, true, 2.5f);
    const auto second = make_log_entry(LogLevel::Warn, second_format, -4.25);
    lowlat::SpscRingBufferCached<LogEntry, 2> queue;
    ASSERT_TRUE(queue.try_push(first));
    ASSERT_TRUE(queue.try_push(second));

    LogEntry output;
    ASSERT_TRUE(queue.try_pop(output));
    EXPECT_EQ(output.timestamp_ns, first.timestamp_ns);
    EXPECT_EQ(output.level, LogLevel::Error);
    EXPECT_EQ(output.format, &first_format[0]);
    EXPECT_EQ(output.argument_count, 4U);
    expect_argument(output.arguments[0], LogArgumentKind::SignedInteger, std::int64_t{-43});
    expect_argument(output.arguments[1], LogArgumentKind::UnsignedInteger, std::uint64_t{11});
    expect_argument(output.arguments[2], LogArgumentKind::Boolean, true);
    expect_argument(output.arguments[3], LogArgumentKind::Float, 2.5f);

    ASSERT_TRUE(queue.try_pop(output));
    EXPECT_EQ(output.timestamp_ns, second.timestamp_ns);
    EXPECT_EQ(output.level, LogLevel::Warn);
    EXPECT_EQ(output.format, &second_format[0]);
    EXPECT_EQ(output.argument_count, 1U);
    expect_argument(output.arguments[0], LogArgumentKind::Double, -4.25);
    EXPECT_EQ(output.arguments[3].kind(), LogArgumentKind::Empty);
    EXPECT_TRUE(queue.empty());
}

TEST(LogEntryTest, ReusesCapacityOneAndRejectsAFullQueue) {
    lowlat::SpscRingBufferCached<LogEntry, 1> queue;
    LogEntry output;
    for (int i = 0; i < 32; ++i) {
        ASSERT_TRUE(queue.try_push(make_log_entry(LogLevel::Debug, "{}", i)));
        EXPECT_FALSE(queue.try_push(make_log_entry(LogLevel::Error, "unexpected")));
        ASSERT_TRUE(queue.try_pop(output));
        EXPECT_EQ(output.level, LogLevel::Debug);
        expect_argument(output.arguments[0], LogArgumentKind::SignedInteger,
                        static_cast<std::int64_t>(i));
        EXPECT_FALSE(queue.try_pop(output));
    }
}

TEST(LogEntryTest, PreservesFifoAcrossQueueWraparound) {
    lowlat::SpscRingBufferCached<LogEntry, 4> queue;
    LogEntry output;
    for (unsigned i = 0; i < 3; ++i) {
        ASSERT_TRUE(queue.try_push(make_log_entry(LogLevel::Info, "{}", i)));
    }
    for (unsigned i = 0; i < 128; ++i) {
        ASSERT_TRUE(queue.try_push(make_log_entry(LogLevel::Info, "{}", i + 3)));
        ASSERT_TRUE(queue.try_pop(output));
        expect_argument(output.arguments[0], LogArgumentKind::UnsignedInteger,
                        static_cast<std::uint64_t>(i));
    }
    for (unsigned i = 128; i < 131; ++i) {
        ASSERT_TRUE(queue.try_pop(output));
        expect_argument(output.arguments[0], LogArgumentKind::UnsignedInteger,
                        static_cast<std::uint64_t>(i));
    }
    EXPECT_TRUE(queue.empty());
}

using lowlat::AsyncLogger;
using lowlat::format_log_message;

static_assert(!std::is_copy_constructible_v<AsyncLogger<>>);
static_assert(!std::is_move_constructible_v<AsyncLogger<>>);
static_assert(std::is_nothrow_destructible_v<AsyncLogger<>>);
static_assert(!noexcept(std::declval<AsyncLogger<>&>().log(LogLevel::Info, "{}", 1)));

TEST(LogFormatterTest, HandlesEmptyPlainAndSingleArgumentFormats) {
    EXPECT_EQ(format_log_message(make_log_entry(LogLevel::Info, "")), "");
    EXPECT_EQ(format_log_message(make_log_entry(LogLevel::Info, "ready")), "ready");
    EXPECT_EQ(format_log_message(make_log_entry(LogLevel::Info, "value={}", -17)), "value=-17");
}

TEST(LogFormatterTest, FormatsIntegerExtremesAndMixedArgumentsInOrder) {
    EXPECT_EQ(format_log_message(make_log_entry(
                  LogLevel::Info, "{} {} {} {}", std::numeric_limits<std::int64_t>::min(),
                  std::numeric_limits<std::int64_t>::max(),
                  std::numeric_limits<std::uint64_t>::max(), true)),
              "-9223372036854775808 9223372036854775807 18446744073709551615 true");
    EXPECT_EQ(format_log_message(make_log_entry(LogLevel::Info, "{} {} {} {}", 1.25f, 250.75, false, 7u)),
              "1.25 250.75 false 7");
    EXPECT_EQ(format_log_message(make_log_entry(LogLevel::Info, "{} {}", 0.1f, 0.1)),
              "0.100000001 0.10000000000000001");
}

TEST(LogFormatterTest, EscapesBracesAndPreservesRecordBoundaries) {
    EXPECT_EQ(format_log_message(make_log_entry(LogLevel::Info, "{{}} {{{}}}\r\nnext", 3)),
              "{} {3}\\r\\nnext");
    EXPECT_EQ(format_log_message(make_log_entry(static_cast<LogLevel>(255), "message")), "message");
}

TEST(LogFormatterTest, MarksUnsupportedOrInconsistentFormats) {
    constexpr auto error = "[FORMAT ERROR]";
    EXPECT_EQ(format_log_message(make_log_entry(LogLevel::Info, "{} {}", 1)), error);
    EXPECT_EQ(format_log_message(make_log_entry(LogLevel::Info, "{}", 1, 2)), error);
    EXPECT_EQ(format_log_message(make_log_entry(LogLevel::Info, "", 1)), error);
    EXPECT_EQ(format_log_message(make_log_entry(LogLevel::Info, "left {")), error);
    EXPECT_EQ(format_log_message(make_log_entry(LogLevel::Info, "right }")), error);
    EXPECT_EQ(format_log_message(make_log_entry(LogLevel::Info, "{:d}", 1)), error);
    EXPECT_EQ(format_log_message(make_log_entry(LogLevel::Info, "{0}", 1)), error);
    EXPECT_EQ(format_log_message(LogEntry{}), error);

    auto entry = make_log_entry(LogLevel::Info, "{}");
    entry.argument_count = static_cast<std::uint8_t>(lowlat::kMaxLogArguments + 1);
    EXPECT_EQ(format_log_message(entry), error);
    entry.argument_count = 1;
    EXPECT_EQ(format_log_message(entry), error);
}

class LogTestDirectory {
public:
    LogTestDirectory() {
        const auto base = std::filesystem::temp_directory_path();
        const auto tick = std::to_string(lowlat::Timer::now_ns());
        for (unsigned attempt = 0; attempt < 128; ++attempt) {
            auto path = base / ("lowlat-logger-" + tick + "-" + std::to_string(attempt));
            if (std::filesystem::create_directory(path)) {
                file = path / "log.txt";
                return;
            }
        }
        throw std::runtime_error("Cannot reserve a unique test directory");
    }

    ~LogTestDirectory() {
        std::error_code error;
        std::filesystem::remove_all(file.parent_path(), error);
    }

    std::filesystem::path file;
};

template <typename T>
bool parse_number(std::string_view text, T& value) {
    if (text.empty()) {
        return false;
    }
    const auto end = text.data() + text.size();
    const auto result = std::from_chars(text.data(), end, value);
    return result.ec == std::errc{} && result.ptr == end;
}

struct RecordView {
    std::uint64_t timestamp = 0;
    std::string_view level;
    std::string_view message;
};

bool parse_record(std::string_view line, RecordView& record) {
    const auto time_end = line.find("] [");
    if (line.empty() || line.front() != '[' || time_end == std::string_view::npos ||
        !parse_number(line.substr(1, time_end - 1), record.timestamp)) {
        return false;
    }
    line.remove_prefix(time_end + 3);
    const auto level_end = line.find("] ");
    if (level_end == std::string_view::npos) {
        return false;
    }
    record.level = line.substr(0, level_end);
    record.message = line.substr(level_end + 2);
    return true;
}

TEST(AsyncLoggerTest, CreatesFileAndWritesTimestampedRecord) {
    const LogTestDirectory output;
    EXPECT_FALSE(std::filesystem::exists(output.file));
    AsyncLogger logger(output.file);
    EXPECT_TRUE(std::filesystem::is_regular_file(output.file));
    const auto before = lowlat::Timer::now_ns();
    ASSERT_TRUE(logger.log(LogLevel::Info, "order {} filled at {}", 101, 250.75));
    const auto after = lowlat::Timer::now_ns();
    logger.stop();

    std::ifstream file(output.file);
    std::string line;
    ASSERT_TRUE(std::getline(file, line));
    RecordView record;
    ASSERT_TRUE(parse_record(line, record));
    EXPECT_GE(record.timestamp, before);
    EXPECT_LE(record.timestamp, after);
    EXPECT_EQ(record.level, "INFO");
    EXPECT_EQ(record.message, "order 101 filled at 250.75");
    EXPECT_FALSE(std::getline(file, line));
    EXPECT_TRUE(file.eof());
}

TEST(AsyncLoggerTest, TruncatesAndWritesOnePhysicalLinePerEntry) {
    const LogTestDirectory output;
    {
        std::ofstream old(output.file);
        old << "old content\n";
    }
    AsyncLogger logger(output.file);
    ASSERT_TRUE(logger.log(static_cast<LogLevel>(255), "one\r\ntwo"));
    ASSERT_TRUE(logger.log(LogLevel::Error, "malformed {"));
    logger.stop();

    std::ifstream file(output.file);
    std::string line;
    RecordView record;
    ASSERT_TRUE(std::getline(file, line));
    ASSERT_TRUE(parse_record(line, record));
    EXPECT_EQ(record.level, "UNKNOWN");
    EXPECT_EQ(record.message, "one\\r\\ntwo");
    ASSERT_TRUE(std::getline(file, line));
    ASSERT_TRUE(parse_record(line, record));
    EXPECT_EQ(record.level, "ERROR");
    EXPECT_EQ(record.message, "[FORMAT ERROR]");
    EXPECT_FALSE(std::getline(file, line));
    EXPECT_TRUE(file.eof());
}

TEST(AsyncLoggerTest, StopDrainsCapturedValuesInFifoOrder) {
    const LogTestDirectory output;
    AsyncLogger logger(output.file);
    constexpr unsigned count = 64;
    for (unsigned i = 0; i < count; ++i) {
        auto captured = i;
        ASSERT_TRUE(logger.log(LogLevel::Warn, "value {}", captured));
        captured = count;
        EXPECT_EQ(captured, count);
    }
    logger.stop();

    std::ifstream file(output.file);
    std::string line;
    std::uint64_t previous = 0;
    for (unsigned i = 0; i < count; ++i) {
        ASSERT_TRUE(std::getline(file, line));
        RecordView record;
        ASSERT_TRUE(parse_record(line, record));
        EXPECT_EQ(record.level, "WARN");
        EXPECT_EQ(record.message, "value " + std::to_string(i));
        EXPECT_GE(record.timestamp, previous);
        previous = record.timestamp;
    }
    EXPECT_FALSE(std::getline(file, line));
    EXPECT_TRUE(file.eof());
}

TEST(AsyncLoggerTest, DestructorDrainsAndFlushesAcceptedEntries) {
    const LogTestDirectory output;
    {
        AsyncLogger<2> logger(output.file);
        ASSERT_TRUE(logger.log(LogLevel::Debug, "first"));
        ASSERT_TRUE(logger.log(LogLevel::Info, "second"));
    }

    std::ifstream file(output.file);
    std::string line;
    RecordView record;
    ASSERT_TRUE(std::getline(file, line));
    ASSERT_TRUE(parse_record(line, record));
    EXPECT_EQ(record.message, "first");
    ASSERT_TRUE(std::getline(file, line));
    ASSERT_TRUE(parse_record(line, record));
    EXPECT_EQ(record.message, "second");
    EXPECT_FALSE(std::getline(file, line));
    EXPECT_TRUE(file.eof());
}

TEST(AsyncLoggerTest, AllowsRepeatedStopOnEmptyLoggerAndRejectsLaterSubmission) {
    const LogTestDirectory output;
    AsyncLogger<1> logger(output.file);
    EXPECT_NO_THROW(logger.stop());
    EXPECT_NO_THROW(logger.stop());
    EXPECT_FALSE(logger.log(LogLevel::Info, "after stop"));
    EXPECT_EQ(std::filesystem::file_size(output.file), 0U);
}

TEST(AsyncLoggerTest, ReportsFileOpenFailureSynchronously) {
    const LogTestDirectory output;
    EXPECT_THROW((AsyncLogger<1>{output.file / "missing.txt"}), std::ios_base::failure);
}

#if defined(__linux__)
TEST(AsyncLoggerTest, ReportsBackgroundOutputFailureAtStopAndJoins) {
    // /dev/full opens successfully and fails writes, including buffered flush.
    ASSERT_TRUE(std::filesystem::exists("/dev/full"));
    AsyncLogger<1> logger("/dev/full");
    ASSERT_TRUE(logger.log(LogLevel::Info, "accepted before output error"));
    EXPECT_THROW(logger.stop(), std::ios_base::failure);
    EXPECT_FALSE(logger.log(LogLevel::Info, "after output error"));
    EXPECT_THROW(logger.stop(), std::ios_base::failure);
}
#endif

TEST(AsyncLoggerStressTest, DrainsOneHundredThousandAcceptedMessagesInFifoOrder) {
    constexpr std::size_t target = 100'000;
    const LogTestDirectory output;
    AsyncLogger<16> logger(output.file);
    using Clock = std::chrono::steady_clock;
    const auto deadline = Clock::now() + std::chrono::seconds(60);
    std::size_t attempts = 0;
    std::size_t accepted = 0;
    // The test thread is the producer. Retry only in the harness, and stop
    // submitting before calling stop(). CTest also caps the process at 120 s.
    while (accepted < target && Clock::now() < deadline) {
        ++attempts;
        const auto sequence = static_cast<std::int64_t>(accepted);
        if (logger.log(LogLevel::Info, "{} {}", sequence, -sequence)) {
            ++accepted;
        } else {
            std::this_thread::yield();
        }
    }
    ASSERT_NO_THROW(logger.stop());

    std::ifstream file(output.file);
    ASSERT_TRUE(file.is_open());
    std::string line;
    std::bitset<target> seen;
    std::size_t lines = 0;
    std::size_t parsed = 0;
    std::size_t duplicates = 0;
    bool fifo = true;
    bool values_match = true;
    while (std::getline(file, line)) {
        const auto expected = lines++;
        RecordView record;
        std::int64_t sequence = -1;
        std::int64_t captured = 0;
        if (!parse_record(line, record)) {
            continue;
        }
        const auto split = record.message.find(' ');
        if (split == std::string_view::npos ||
            !parse_number(record.message.substr(0, split), sequence) ||
            !parse_number(record.message.substr(split + 1), captured) ||
            sequence < 0 || static_cast<std::uint64_t>(sequence) >= accepted) {
            continue;
        }
        ++parsed;
        const auto index = static_cast<std::size_t>(sequence);
        duplicates += seen[index];
        seen.set(index);
        fifo &= index == expected;
        values_match &= captured == -sequence && record.level == "INFO";
    }
    const auto missing = accepted - seen.count();
    const auto rejected = attempts - accepted;
    std::cout << "logger_stress attempts=" << attempts << " accepted=" << accepted
              << " full_rejections=" << rejected << " parsed=" << parsed
              << " missing=" << missing << " duplicates=" << duplicates
              << " fifo=" << fifo << " values=" << values_match << '\n';
    EXPECT_TRUE(file.eof());
    EXPECT_EQ(accepted, target);
    EXPECT_GT(rejected, 0U);
    EXPECT_EQ(lines, accepted);
    EXPECT_EQ(parsed, accepted);
    EXPECT_EQ(missing, 0U);
    EXPECT_EQ(duplicates, 0U);
    EXPECT_TRUE(fifo);
    EXPECT_TRUE(values_match);
}

std::string read_only_message(const std::filesystem::path& path) {
    std::ifstream file(path);
    std::string line;
    RecordView record;
    if (!std::getline(file, line) || !parse_record(line, record)) {
        throw std::runtime_error("Expected a log record");
    }
    const std::string message(record.message);
    if (std::getline(file, line) || !file.eof()) {
        throw std::runtime_error("Expected exactly one log record");
    }
    return message;
}

TEST(AsyncLoggerRegistrationTest, PreparesOnceAndRoutesTwoLoggersOnOneThread) {
    const LogTestDirectory first_file;
    const LogTestDirectory second_file;
    AsyncLogger<1> first(first_file.file);
    AsyncLogger<1> second(second_file.file);

    EXPECT_EQ(first.registered_producers(), 0U);
    EXPECT_EQ(second.registered_producers(), 0U);
    ASSERT_TRUE(first.prepare_producer());
    ASSERT_TRUE(first.prepare_producer());
    EXPECT_EQ(first.registered_producers(), 1U);
    EXPECT_EQ(second.registered_producers(), 0U);

    ASSERT_TRUE(first.log(LogLevel::Info, "first {}", 7));
    ASSERT_TRUE(second.log(LogLevel::Info, "second {}", 9));
    ASSERT_TRUE(second.prepare_producer());
    EXPECT_EQ(first.registered_producers(), 1U);
    EXPECT_EQ(second.registered_producers(), 1U);
    first.stop();
    EXPECT_FALSE(first.prepare_producer());
    EXPECT_FALSE(first.log(LogLevel::Info, "stopped"));
    second.stop();
    EXPECT_EQ(read_only_message(first_file.file), "first 7");
    EXPECT_EQ(read_only_message(second_file.file), "second 9");
}

TEST(AsyncLoggerRegistrationTest, ReusesLoggerAddressWithoutReusingThreadLocalQueue) {
    const LogTestDirectory first_file;
    const LogTestDirectory second_file;
    std::optional<AsyncLogger<1>> storage;
    auto& first = storage.emplace(first_file.file);
    const auto address = reinterpret_cast<std::uintptr_t>(&first);
    ASSERT_TRUE(first.log(LogLevel::Info, "before destruction"));
    first.stop();
    storage.reset();

    // This producer thread and its cached registration survive reset().
    auto& second = storage.emplace(second_file.file);
    EXPECT_EQ(reinterpret_cast<std::uintptr_t>(&second), address);
    EXPECT_EQ(second.registered_producers(), 0U);
    ASSERT_TRUE(second.log(LogLevel::Info, "after recreation"));
    EXPECT_EQ(second.registered_producers(), 1U);
    second.stop();
    EXPECT_EQ(read_only_message(first_file.file), "before destruction");
    EXPECT_EQ(read_only_message(second_file.file), "after recreation");
}

TEST(AsyncLoggerRegistrationTest, DiscoversLateProducerAfterOutputHasStarted) {
    const LogTestDirectory output;
    AsyncLogger<4> logger(output.file);
    constexpr unsigned count = 256;
    using Clock = std::chrono::steady_clock;
    const auto deadline = Clock::now() + std::chrono::seconds(30);

    const auto submit = [&](const auto& format, unsigned first, unsigned last) {
        for (unsigned value = first; value < last; ++value) {
            while (!logger.log(LogLevel::Info, format, value)) {
                if (Clock::now() >= deadline) {
                    return false;
                }
                std::this_thread::yield();
            }
        }
        return true;
    };
    static constexpr char busy_format[] =
        "busy {} xxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxx";
    ASSERT_TRUE(submit(busy_format, 0, count));
    // Observe a real buffered write before registering the next producer.
    while (std::filesystem::file_size(output.file) == 0 && Clock::now() < deadline) {
        std::this_thread::yield();
    }
    ASSERT_GT(std::filesystem::file_size(output.file), 0U);
    EXPECT_EQ(logger.registered_producers(), 1U);

    auto sparse = std::async(std::launch::async, [&] {
        if (!logger.prepare_producer()) {
            return false;
        }
        for (unsigned i = 0; i < 3; ++i) {
            while (!logger.log(LogLevel::Warn, "late {}", i)) {
                if (Clock::now() >= deadline) {
                    return false;
                }
                std::this_thread::yield();
            }
        }
        return true;
    });
    const bool busy_finished = submit(busy_format, count, 2 * count);
    EXPECT_TRUE(sparse.get());
    EXPECT_TRUE(busy_finished);
    EXPECT_EQ(logger.registered_producers(), 2U);
    logger.stop();

    std::ifstream file(output.file);
    std::string line;
    unsigned busy_count = 0;
    unsigned sparse_count = 0;
    while (std::getline(file, line)) {
        RecordView record;
        ASSERT_TRUE(parse_record(line, record));
        if (record.level == "INFO") {
            const auto prefix = "busy " + std::to_string(busy_count++) + " ";
            EXPECT_EQ(record.message.substr(0, prefix.size()), prefix);
        } else {
            EXPECT_EQ(record.level, "WARN");
            EXPECT_EQ(record.message, "late " + std::to_string(sparse_count++));
        }
    }
    EXPECT_TRUE(file.eof());
    EXPECT_EQ(busy_count, 2 * count);
    EXPECT_EQ(sparse_count, 3U);
}

TEST(AsyncLoggerRegistrationTest, BoundedVisitsReachSparseAndExitedProducers) {
    using Queue = lowlat::SpscRingBufferCached<LogEntry, 2>;
    Queue busy;
    Queue sparse;
    const auto busy_entry = make_log_entry(LogLevel::Info, "busy");
    const auto sparse_entry = make_log_entry(LogLevel::Warn, "sparse");
    ASSERT_TRUE(busy.try_push(busy_entry));
    ASSERT_TRUE(busy.try_push(busy_entry));
    EXPECT_FALSE(busy.try_push(busy_entry));

    // This producer exits before its queue has been visited at all.
    bool queued = false;
    std::thread producer([&] { queued = sparse.try_push(sparse_entry); });
    producer.join();
    ASSERT_TRUE(queued);

    const std::array<Queue*, 2> queues{&busy, &sparse};
    unsigned busy_count = 0;
    unsigned sparse_count = 0;
    // Continuously replenish the busy queue in the same test thread. The
    // worker's real visit primitive must service sparse even while busy is full.
    const auto visit = [&](auto&, const LogEntry& entry) {
        if (entry.level == LogLevel::Info) {
            ++busy_count;
            EXPECT_TRUE(busy.try_push(busy_entry));
        } else {
            EXPECT_EQ(entry.level, LogLevel::Warn);
            ++sparse_count;
            EXPECT_EQ(busy_count, 64U);
            EXPECT_EQ(busy.size_approx(), 2U);
        }
    };
    EXPECT_TRUE(lowlat::detail::visit_log_queues(queues, visit));
    EXPECT_EQ(sparse_count, 1U);
    EXPECT_TRUE(sparse.empty());
    EXPECT_TRUE(lowlat::detail::visit_log_queues(queues, visit));
    EXPECT_EQ(busy_count, 128U);
    EXPECT_EQ(sparse_count, 1U);
}

struct SubmissionCounts {
    std::size_t attempts = 0;
    std::size_t accepted = 0;
};

bool parse_producer_message(std::string_view text, unsigned& producer, unsigned& sequence,
                            unsigned& payload) {
    const auto first = text.find(' ');
    if (first == std::string_view::npos || !parse_number(text.substr(0, first), producer)) {
        return false;
    }
    text.remove_prefix(first + 1);
    const auto second = text.find(' ');
    return second != std::string_view::npos && parse_number(text.substr(0, second), sequence) &&
           parse_number(text.substr(second + 1), payload);
}

TEST(AsyncLoggerStressTest, DrainsFourConcurrentProducerQueuesInPerProducerFifoOrder) {
    constexpr unsigned producers = 4;
    constexpr unsigned target = 100'000;
    const LogTestDirectory output;
    AsyncLogger<32> logger(output.file);
    std::array<SubmissionCounts, producers> submitted{};
    std::array<std::exception_ptr, producers> producer_errors{};
    std::array<std::thread, producers> threads;
    std::promise<bool> start;
    const auto ready = start.get_future().share();
    using Clock = std::chrono::steady_clock;
    const auto deadline = Clock::now() + std::chrono::seconds(75);

    try {
        for (unsigned i = 0; i < producers; ++i) {
            threads[i] = std::thread([&, i] {
                try {
                    if (!ready.get() || (i % 2 == 0 && !logger.prepare_producer())) {
                        return;
                    }
                    auto& counts = submitted[i];
                    while (counts.accepted < target && Clock::now() < deadline) {
                        const auto sequence = static_cast<unsigned>(counts.accepted);
                        ++counts.attempts;
                        if (logger.log(LogLevel::Info, "{} {} {}", i, sequence, i * target + sequence)) {
                            ++counts.accepted;
                        } else {
                            std::this_thread::yield();
                        }
                    }
                } catch (...) {
                    producer_errors[i] = std::current_exception();
                }
            });
        }
    } catch (...) {
        start.set_value(false);
        for (auto& thread : threads) {
            if (thread.joinable()) {
                thread.join();
            }
        }
        throw;
    }
    start.set_value(true);
    for (auto& thread : threads) {
        thread.join();
    }
    ASSERT_NO_THROW(logger.stop());
    for (const auto& error : producer_errors) {
        ASSERT_FALSE(error);
    }
    EXPECT_EQ(logger.registered_producers(), producers);

    std::ifstream file(output.file);
    ASSERT_TRUE(file.is_open());
    std::array<std::bitset<target>, producers> seen{};
    std::array<std::size_t, producers> parsed{};
    std::array<std::size_t, producers> duplicates{};
    std::array<bool, producers> fifo{true, true, true, true};
    std::string line;
    std::size_t lines = 0;
    bool payloads_match = true;
    while (std::getline(file, line)) {
        ++lines;
        RecordView record;
        unsigned id = 0;
        unsigned sequence = 0;
        unsigned payload = 0;
        if (!parse_record(line, record) ||
            !parse_producer_message(record.message, id, sequence, payload) ||
            id >= producers || sequence >= submitted[id].accepted) {
            continue;
        }
        fifo[id] &= sequence == parsed[id]++;
        duplicates[id] += seen[id][sequence];
        seen[id].set(sequence);
        payloads_match &= payload == id * target + sequence && record.level == "INFO";
    }
    std::size_t total_attempts = 0;
    std::size_t total_accepted = 0;
    std::size_t total_parsed = 0;
    std::size_t total_duplicates = 0;
    std::size_t total_missing = 0;
    bool all_fifo = true;
    for (unsigned i = 0; i < producers; ++i) {
        const auto missing = submitted[i].accepted - seen[i].count();
        const auto rejected = submitted[i].attempts - submitted[i].accepted;
        std::cout << "multi_logger producer=" << i << " attempts=" << submitted[i].attempts
                  << " accepted=" << submitted[i].accepted << " rejected=" << rejected
                  << " parsed=" << parsed[i] << " missing=" << missing
                  << " duplicates=" << duplicates[i] << " fifo=" << fifo[i] << '\n';
        EXPECT_EQ(submitted[i].accepted, target);
        EXPECT_EQ(parsed[i], submitted[i].accepted);
        EXPECT_EQ(missing, 0U);
        EXPECT_EQ(duplicates[i], 0U);
        EXPECT_TRUE(fifo[i]);
        total_attempts += submitted[i].attempts;
        total_accepted += submitted[i].accepted;
        total_parsed += parsed[i];
        total_duplicates += duplicates[i];
        total_missing += missing;
        all_fifo &= fifo[i];
    }
    std::cout << "multi_logger total attempts=" << total_attempts << " accepted=" << total_accepted
              << " rejected=" << total_attempts - total_accepted << " parsed=" << total_parsed
              << " missing=" << total_missing << " duplicates=" << total_duplicates
              << " fifo=" << all_fifo << " values=" << payloads_match << '\n';
    EXPECT_TRUE(file.eof());
    EXPECT_EQ(lines, total_accepted);
    EXPECT_GT(total_attempts, total_accepted);
    EXPECT_TRUE(payloads_match);
}

using lowlat::LogSubmission;
using lowlat::detail::LoggerTestPoint;

// Test-only bounded gates. The default logger compiles out the hook calls.
class LoggerGate {
public:
    LoggerGate() = default;
    explicit LoggerGate(bool open) : open_(open) {}

    void reach() {
        std::unique_lock<std::mutex> lock(mutex_);
        ++reached_;
        condition_.notify_all();
        condition_.wait_for(lock, std::chrono::seconds(15), [this] { return open_; });
    }

    bool wait_until_reached(unsigned count = 1) {
        std::unique_lock<std::mutex> lock(mutex_);
        return condition_.wait_for(lock, std::chrono::seconds(15),
                                   [this, count] { return reached_ >= count; });
    }

    void release() {
        std::lock_guard<std::mutex> lock(mutex_);
        open_ = true;
        condition_.notify_all();
    }

private:
    std::mutex mutex_;
    std::condition_variable condition_;
    unsigned reached_ = 0;
    bool open_ = false;
};

struct LoggerTestHooks {
    static inline std::array<LoggerGate*, 5> gates{};
    static inline thread_local LoggerGate* admission_pause = nullptr;
    static inline LoggerGate* second_visit = nullptr;

    static void at(LoggerTestPoint point) noexcept {
        if (point == LoggerTestPoint::Admitted && admission_pause != nullptr) {
            admission_pause->reach();
        }
        if (point == LoggerTestPoint::BeforeVisit && second_visit != nullptr) {
            static thread_local unsigned visits = 0;
            if (++visits == 2) {
                second_visit->reach();
            }
        }
        if (auto* gate = gates[static_cast<std::size_t>(point)]) {
            gate->reach();
        }
    }
};

// Install hooks before starting any logger threads and clear them after join.
class LoggerHookScope {
public:
    LoggerHookScope(std::initializer_list<std::pair<LoggerTestPoint, LoggerGate&>> hooks,
                    LoggerGate* second_visit = nullptr) {
        LoggerTestHooks::second_visit = second_visit;
        for (const auto& hook : hooks) {
            LoggerTestHooks::gates[static_cast<std::size_t>(hook.first)] = &hook.second;
        }
    }

    ~LoggerHookScope() {
        LoggerTestHooks::gates.fill(nullptr);
        LoggerTestHooks::second_visit = nullptr;
    }
};

std::vector<std::string> read_log_messages(const std::filesystem::path& path) {
    std::ifstream file(path);
    std::vector<std::string> result;
    std::string line;
    while (std::getline(file, line)) {
        RecordView record;
        if (!parse_record(line, record)) {
            throw std::runtime_error("Malformed output record");
        }
        result.emplace_back(record.message);
    }
    if (!file.eof() || file.bad()) {
        throw std::runtime_error("Unable to read output");
    }
    return result;
}

TEST(AsyncLoggerLifecycleTest, MacrosForwardZeroThroughFourArgumentsOnce) {
    const LogTestDirectory output;
    AsyncLogger logger(output.file);
    unsigned logger_calls = 0;
    unsigned arg_calls = 0;
    const auto get_logger = [&]() -> AsyncLogger<>& { ++logger_calls; return logger; };
    const auto argument = [&](int value) { ++arg_calls; return value; };
    EXPECT_TRUE(LOG_DEBUG(get_logger(), "zero"));
    EXPECT_TRUE(LOG_INFO(get_logger(), "{}", argument(1)));
    EXPECT_TRUE(LOG_WARN(get_logger(), "{} {}", argument(2), argument(3)));
    EXPECT_TRUE(LOG_DEBUG(get_logger(), "{} {} {}", argument(4), argument(5), argument(6)));
    EXPECT_TRUE(LOG_ERROR(get_logger(), "{} {} {} {}", argument(7), argument(8), argument(9), argument(10)));
    EXPECT_EQ(logger_calls, 5U);
    EXPECT_EQ(arg_calls, 10U);
    logger.stop();

    const std::array<std::string_view, 5> levels{"DEBUG", "INFO", "WARN", "DEBUG", "ERROR"};
    const std::array<std::string_view, 5> messages{"zero", "1", "2 3", "4 5 6", "7 8 9 10"};
    std::ifstream file(output.file);
    std::string line;
    for (std::size_t i = 0; i < levels.size(); ++i) {
        ASSERT_TRUE(std::getline(file, line));
        RecordView record;
        ASSERT_TRUE(parse_record(line, record));
        EXPECT_EQ(record.level, levels[i]);
        EXPECT_EQ(record.message, messages[i]);
    }
    EXPECT_FALSE(std::getline(file, line));
    EXPECT_TRUE(file.eof());
}

TEST(AsyncLoggerLifecycleTest, CountsOnlyFullAttemptsAndPreservesOldEntries) {
    const LogTestDirectory output;
    LoggerGate worker;
    const LoggerHookScope hooks{{LoggerTestPoint::BeforeVisit, worker}};
    AsyncLogger<2, LoggerTestHooks> logger(output.file);
    EXPECT_TRUE(worker.wait_until_reached());
    EXPECT_EQ(logger.log_result(LogLevel::Info, "first {}", 1), LogSubmission::Accepted);
    EXPECT_EQ(logger.log_result(LogLevel::Info, "first {}", 2), LogSubmission::Accepted);
    EXPECT_EQ(logger.dropped_count(), 0U);
    auto other = std::async(std::launch::async, [&] {
        return std::array{
            logger.log_result(LogLevel::Info, "second {}", 1),
            logger.log_result(LogLevel::Info, "second {}", 2),
            logger.log_result(LogLevel::Info, "discard second"),
        };
    });
    EXPECT_EQ(logger.log_result(LogLevel::Info, "discard first"), LogSubmission::Full);
    EXPECT_EQ(logger.log_result(LogLevel::Info, "discard first again"), LogSubmission::Full);
    EXPECT_EQ(other.get(), (std::array{LogSubmission::Accepted, LogSubmission::Accepted, LogSubmission::Full}));
    EXPECT_EQ(logger.dropped_count(), 3U);
    worker.release();
    logger.flush();
    EXPECT_EQ(read_log_messages(output.file),
              (std::vector<std::string>{"first 1", "first 2", "second 1", "second 2"}));
    EXPECT_TRUE(logger.log(LogLevel::Info, "first reused"));
    logger.stop();
    EXPECT_EQ(logger.log_result(LogLevel::Info, "discard stopped"), LogSubmission::Stopped);
    EXPECT_FALSE(logger.prepare_producer());
    EXPECT_EQ(logger.dropped_count(), 3U);
    EXPECT_EQ(read_log_messages(output.file),
              (std::vector<std::string>{"first 1", "first 2", "second 1", "second 2", "first reused"}));
}

TEST(AsyncLoggerLifecycleTest, FlushesEmptyAndRepeatedBoundariesWithoutStopping) {
    const LogTestDirectory output;
    AsyncLogger logger(output.file);
    logger.flush();
    EXPECT_TRUE(read_log_messages(output.file).empty());
    ASSERT_TRUE(logger.log(LogLevel::Info, "one"));
    logger.flush();
    EXPECT_EQ(read_log_messages(output.file), (std::vector<std::string>{"one"}));
    ASSERT_TRUE(logger.log(LogLevel::Info, "two"));
    ASSERT_TRUE(logger.log(LogLevel::Info, "three"));
    auto first = std::async(std::launch::async, [&] { logger.flush(); });
    auto second = std::async(std::launch::async, [&] { logger.flush(); });
    EXPECT_NO_THROW(first.get());
    EXPECT_NO_THROW(second.get());
    EXPECT_EQ(read_log_messages(output.file), (std::vector<std::string>{"one", "two", "three"}));
    logger.stop();
    EXPECT_NO_THROW(logger.flush());
}

TEST(AsyncLoggerLifecycleTest, FlushSnapshotsTargetsWhileOtherProducersCanRegister) {
    const LogTestDirectory output;
    LoggerGate worker;
    LoggerGate second_visit;
    LoggerGate requested(true);
    const LoggerHookScope hooks({{LoggerTestPoint::BeforeVisit, worker},
                                 {LoggerTestPoint::FlushRequested, requested}}, &second_visit);
    AsyncLogger<128, LoggerTestHooks> logger(output.file);
    EXPECT_TRUE(worker.wait_until_reached());
    EXPECT_TRUE(logger.log(LogLevel::Info, "first boundary"));
    auto prior = std::async(std::launch::async, [&] {
        return logger.log(LogLevel::Info, "second boundary");
    });
    EXPECT_TRUE(prior.get());
    auto flush = std::async(std::launch::async, [&] { logger.flush(); });
    EXPECT_TRUE(requested.wait_until_reached());

    auto late = std::async(std::launch::async, [&] {
        return logger.log(LogLevel::Info, "late registration");
    });
    EXPECT_TRUE(late.get());
    for (int i = 0; i < 80; ++i) {
        EXPECT_TRUE(logger.log(LogLevel::Info, "beyond boundary {}", i));
    }
    worker.release();
    EXPECT_TRUE(second_visit.wait_until_reached());
    // At least 17 records are still queued after the first 64-entry visit.
    // A target-based flush must acknowledge even though the queue is nonempty.
    const auto status = flush.wait_for(std::chrono::seconds(5));
    EXPECT_EQ(status, std::future_status::ready);
    const auto flushed = status == std::future_status::ready ? read_log_messages(output.file)
                                                            : std::vector<std::string>{};
    // A second request covers all the newly accepted records. With the
    // worker still paused, the earlier acknowledgment cannot release it.
    std::future<void> second_flush;
    if (status == std::future_status::ready) {
        EXPECT_NO_THROW(flush.get());
        second_flush = std::async(std::launch::async, [&] { logger.flush(); });
        EXPECT_TRUE(requested.wait_until_reached(2));
        EXPECT_EQ(second_flush.wait_for(std::chrono::seconds(0)), std::future_status::timeout);
    }
    second_visit.release();
    if (flush.valid()) {
        EXPECT_NO_THROW(flush.get());
    }
    if (second_flush.valid()) {
        EXPECT_NO_THROW(second_flush.get());
        EXPECT_EQ(read_log_messages(output.file).size(), 83U);
    }
    EXPECT_NE(std::find(flushed.begin(), flushed.end(), "first boundary"), flushed.end());
    EXPECT_NE(std::find(flushed.begin(), flushed.end(), "second boundary"), flushed.end());
    EXPECT_LT(flushed.size(), 83U);
    logger.stop();
    EXPECT_EQ(read_log_messages(output.file).size(), 83U);
}

TEST(AsyncLoggerLifecycleTest, StopWaitsForAdmittedFirstRegistrationAndPublication) {
    const LogTestDirectory output;
    LoggerGate admitted;
    LoggerGate closed(true);
    const LoggerHookScope hooks{{LoggerTestPoint::Admitted, admitted},
                                {LoggerTestPoint::AdmissionClosed, closed}};
    AsyncLogger<2, LoggerTestHooks> logger(output.file);
    auto producer = std::async(std::launch::async, [&] {
        return logger.log_result(LogLevel::Info, "admitted before registration");
    });
    EXPECT_TRUE(admitted.wait_until_reached());
    EXPECT_EQ(logger.registered_producers(), 0U);
    auto stop = std::async(std::launch::async, [&] { logger.stop(); });
    EXPECT_TRUE(closed.wait_until_reached());
    EXPECT_EQ(stop.wait_for(std::chrono::seconds(0)), std::future_status::timeout);
    EXPECT_EQ(logger.log_result(LogLevel::Info, "rejected"), LogSubmission::Stopped);
    EXPECT_FALSE(logger.prepare_producer());
    admitted.release();
    EXPECT_EQ(producer.get(), LogSubmission::Accepted);
    EXPECT_NO_THROW(stop.get());
    EXPECT_EQ(logger.registered_producers(), 1U);
    EXPECT_EQ(logger.dropped_count(), 0U);
    EXPECT_EQ(read_only_message(output.file), "admitted before registration");
}

TEST(AsyncLoggerLifecycleTest, ConcurrentStopAndFlushWaitForPublishedAdmission) {
    const LogTestDirectory output;
    LoggerGate published;
    LoggerGate closed(true);
    const LoggerHookScope hooks{{LoggerTestPoint::Published, published},
                                {LoggerTestPoint::AdmissionClosed, closed}};
    AsyncLogger<2, LoggerTestHooks> logger(output.file);
    auto producer = std::async(std::launch::async, [&] {
        return logger.prepare_producer() && logger.log(LogLevel::Info, "published before release");
    });
    EXPECT_TRUE(published.wait_until_reached());
    EXPECT_EQ(logger.registered_producers(), 1U);
    auto first = std::async(std::launch::async, [&] { logger.stop(); });
    EXPECT_TRUE(closed.wait_until_reached());
    auto second = std::async(std::launch::async, [&] { logger.stop(); });
    auto flush = std::async(std::launch::async, [&] { logger.flush(); });
    EXPECT_EQ(first.wait_for(std::chrono::seconds(0)), std::future_status::timeout);
    published.release();
    EXPECT_TRUE(producer.get());
    EXPECT_NO_THROW(first.get());
    EXPECT_NO_THROW(second.get());
    EXPECT_NO_THROW(flush.get());
    EXPECT_EQ(read_only_message(output.file), "published before release");
}

#if defined(__linux__)
TEST(AsyncLoggerLifecycleTest, WakesFlushOnWorkerFailureWithoutCountingDrops) {
    ASSERT_TRUE(std::filesystem::exists("/dev/full"));
    LoggerGate worker;
    LoggerGate requested(true);
    const LoggerHookScope hooks{{LoggerTestPoint::BeforeVisit, worker},
                                {LoggerTestPoint::FlushRequested, requested}};
    AsyncLogger<2, LoggerTestHooks> logger("/dev/full");
    EXPECT_TRUE(worker.wait_until_reached());
    EXPECT_TRUE(logger.log(LogLevel::Info, "accepted before flush failure"));
    auto flush = std::async(std::launch::async, [&] { logger.flush(); });
    EXPECT_TRUE(requested.wait_until_reached());
    worker.release();
    EXPECT_THROW(flush.get(), std::ios_base::failure);
    EXPECT_EQ(logger.log_result(LogLevel::Info, "failed"), LogSubmission::Failed);
    EXPECT_EQ(logger.dropped_count(), 0U);
    EXPECT_THROW(logger.stop(), std::ios_base::failure);
    EXPECT_THROW(logger.stop(), std::ios_base::failure);
    EXPECT_THROW(logger.flush(), std::ios_base::failure);
    EXPECT_FALSE(logger.prepare_producer());
}

TEST(AsyncLoggerLifecycleTest, WorkerFailureDuringStopStillSettlesAdmittedCalls) {
    ASSERT_TRUE(std::filesystem::exists("/dev/full"));
    struct LongFormat { char text[65537]; };
    const auto format = [] {
        LongFormat value{};
        std::fill_n(value.text, sizeof(value.text) - 1, 'x');
        return value;
    }();
    LoggerGate worker;
    LoggerGate admitted;
    LoggerGate closed(true);
    // Use the publication gate so the first write is queued while its
    // producer remains in flight. The large record forces a buffered write.
    const LoggerHookScope hooks{{LoggerTestPoint::BeforeVisit, worker},
                                {LoggerTestPoint::Published, admitted},
                                {LoggerTestPoint::AdmissionClosed, closed}};
    AsyncLogger<2, LoggerTestHooks> logger("/dev/full");
    EXPECT_TRUE(worker.wait_until_reached());
    auto producer = std::async(std::launch::async, [&] {
        return logger.log_result(LogLevel::Info, format.text);
    });
    EXPECT_TRUE(admitted.wait_until_reached());
    auto stop = std::async(std::launch::async, [&] { logger.stop(); });
    EXPECT_TRUE(closed.wait_until_reached());
    worker.release();
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
    auto status = logger.log_result(LogLevel::Info, "shutdown probe");
    while (status == LogSubmission::Stopped && std::chrono::steady_clock::now() < deadline) {
        std::this_thread::yield();
        status = logger.log_result(LogLevel::Info, "shutdown probe");
    }
    EXPECT_EQ(status, LogSubmission::Failed);
    EXPECT_EQ(stop.wait_for(std::chrono::seconds(0)), std::future_status::timeout);
    admitted.release();
    EXPECT_EQ(producer.get(), LogSubmission::Accepted);
    EXPECT_THROW(stop.get(), std::ios_base::failure);
    EXPECT_EQ(logger.dropped_count(), 0U);
}
#endif

struct OverloadResults {
    std::bitset<100'000> accepted;
    unsigned full = 0;
    unsigned stopped = 0;
};

TEST(AsyncLoggerStressTest, AccountsForFourProducerOverloadWithConcurrentFlushAndStop) {
    constexpr unsigned producers = 4;
    constexpr unsigned attempts = 100'000;
    constexpr unsigned checkpoint = 25'000;
    const LogTestDirectory output;
    LoggerGate closed(true);
    std::array<LoggerGate, producers> admitted{};
    const LoggerHookScope hooks{{LoggerTestPoint::AdmissionClosed, closed}};
    AsyncLogger<8, LoggerTestHooks> logger(output.file);
    std::promise<bool> start;
    const auto ready = start.get_future().share();
    using Clock = std::chrono::steady_clock;
    const auto deadline = Clock::now() + std::chrono::seconds(75);
    std::array<std::future<OverloadResults>, producers> tasks;
    try {
        for (unsigned i = 0; i < producers; ++i) {
            tasks[i] = std::async(std::launch::async, [&, i] {
                OverloadResults results;
                if (!ready.get() || !logger.prepare_producer()) {
                    return results;
                }
                for (unsigned sequence = 0; sequence < attempts; ++sequence) {
                    if (Clock::now() >= deadline) {
                        throw std::runtime_error("Logger producer missed deadline");
                    }
                    if (sequence == checkpoint) {
                        LoggerTestHooks::admission_pause = &admitted[i];
                    }
                    const auto result = logger.log_result(LogLevel::Info, "{} {} {}", i, sequence,
                                                          i * attempts + sequence);
                    LoggerTestHooks::admission_pause = nullptr;
                    switch (result) {
                    case LogSubmission::Accepted: results.accepted.set(sequence); break;
                    case LogSubmission::Full: ++results.full; break;
                    case LogSubmission::Stopped: ++results.stopped; break;
                    case LogSubmission::Failed: throw std::runtime_error("Logger output failed");
                    }
                }
                return results;
            });
        }
    } catch (...) {
        start.set_value(false);
        throw;
    }
    start.set_value(true);
    auto flush = std::async(std::launch::async, [&] {
        for (int i = 0; i < 4; ++i) {
            logger.flush();
        }
    });
    // Hold all four in a log call until explicit stop closes admission.
    for (auto& gate : admitted) {
        EXPECT_TRUE(gate.wait_until_reached());
    }
    auto stop = std::async(std::launch::async, [&] { logger.stop(); });
    EXPECT_TRUE(closed.wait_until_reached());
    for (auto& gate : admitted) {
        gate.release();
    }
    EXPECT_NO_THROW(stop.get());
    EXPECT_NO_THROW(flush.get());
    std::array<OverloadResults, producers> submitted{};
    for (unsigned i = 0; i < producers; ++i) {
        submitted[i] = tasks[i].get();
    }

    std::ifstream file(output.file);
    ASSERT_TRUE(file.is_open());
    std::array<std::bitset<attempts>, producers> seen{};
    std::array<int, producers> last{-1, -1, -1, -1};
    std::size_t lines = 0;
    std::size_t invalid = 0;
    std::size_t duplicates = 0;
    bool fifo = true;
    std::string line;
    while (std::getline(file, line)) {
        ++lines;
        RecordView record;
        unsigned id = 0;
        unsigned sequence = 0;
        unsigned payload = 0;
        if (!parse_record(line, record) || record.level != "INFO" ||
            !parse_producer_message(record.message, id, sequence, payload) ||
            id >= producers || sequence >= attempts || !submitted[id].accepted[sequence] ||
            payload != id * attempts + sequence) {
            ++invalid;
            continue;
        }
        duplicates += seen[id][sequence];
        seen[id].set(sequence);
        fifo &= static_cast<int>(sequence) > last[id];
        last[id] = static_cast<int>(sequence);
    }
    std::size_t full = 0;
    std::size_t stopped = 0;
    std::size_t accepted = 0;
    std::size_t missing = 0;
    for (unsigned i = 0; i < producers; ++i) {
        const auto count = submitted[i].accepted.count();
        EXPECT_EQ(count + submitted[i].full + submitted[i].stopped, attempts);
        EXPECT_GT(count, 0U);
        EXPECT_EQ(submitted[i].stopped, attempts - checkpoint - 1);
        const auto absent = (submitted[i].accepted & ~seen[i]).count();
        missing += absent;
        full += submitted[i].full;
        stopped += submitted[i].stopped;
        accepted += count;
        std::cout << "overload producer=" << i << " attempts=" << attempts
                  << " accepted=" << count << " full=" << submitted[i].full
                  << " stopped=" << submitted[i].stopped << " parsed=" << seen[i].count()
                  << " missing=" << absent << '\n';
    }
    std::cout << "overload total attempts=" << producers * attempts << " accepted=" << accepted
              << " full=" << full << " stopped=" << stopped << " parsed=" << lines
              << " missing=" << missing << " duplicates=" << duplicates
              << " invalid=" << invalid << " fifo=" << fifo << '\n';
    EXPECT_TRUE(file.eof());
    EXPECT_EQ(lines, accepted);
    EXPECT_EQ(invalid, 0U);
    EXPECT_EQ(duplicates, 0U);
    EXPECT_EQ(missing, 0U);
    EXPECT_TRUE(fifo);
    EXPECT_GT(full, 0U);
    EXPECT_EQ(logger.dropped_count(), full);
}

// Back off only after a full queue. The deadline bounds retries even if the
// consumer stops making progress. CTest separately bounds joins and draining.
template <typename Logger>
bool submit_records(Logger& logger, unsigned producer, unsigned target, SubmissionCounts& counts,
                    std::chrono::steady_clock::time_point deadline) {
    while (counts.accepted < target && std::chrono::steady_clock::now() < deadline) {
        const auto sequence = static_cast<unsigned>(counts.accepted);
        const auto result = logger.log_result(LogLevel::Info, "{} {} {}", producer, sequence,
                                              sequence * 31U + producer * 17U);
        ++counts.attempts;
        if (result == LogSubmission::Accepted) {
            ++counts.accepted;
        } else if (result == LogSubmission::Full) {
            std::this_thread::sleep_for(std::chrono::microseconds(10));
        } else {
            return false;
        }
    }
    return counts.accepted == target;
}

// Validate the file in order with one cursor per producer. For a live flush,
// read only until the requested prefix from every producer has been observed.
template <std::size_t Producers>
void verify_record_prefix(const std::filesystem::path& path,
                          const std::array<unsigned, Producers>& targets, bool final) {
    std::ifstream file(path, std::ios::binary);
    ASSERT_TRUE(file.is_open());
    std::array<unsigned, Producers> seen{};
    std::size_t remaining = 0;
    for (const auto target : targets) {
        remaining += target;
    }
    std::string line;
    while ((final || remaining != 0) && std::getline(file, line)) {
        RecordView record;
        unsigned producer = 0;
        unsigned sequence = 0;
        unsigned payload = 0;
        ASSERT_TRUE(parse_record(line, record));
        ASSERT_EQ(record.level, "INFO");
        ASSERT_TRUE(parse_producer_message(record.message, producer, sequence, payload));
        ASSERT_LT(producer, Producers);
        ASSERT_EQ(sequence, seen[producer]) << "producer " << producer;
        ASSERT_EQ(payload, sequence * 31U + producer * 17U);
        if (seen[producer]++ < targets[producer]) {
            --remaining;
        } else {
            ASSERT_FALSE(final) << "extra record for producer " << producer;
        }
    }
    EXPECT_EQ(remaining, 0U);
    EXPECT_FALSE(file.bad());
    if (final) {
        EXPECT_TRUE(file.eof());
    }
}

template <std::size_t Producers, typename Logger>
void verify_submissions(Logger& logger, const std::filesystem::path& file,
                        const std::array<unsigned, Producers>& targets,
                        const std::array<SubmissionCounts, Producers>& counts, bool report_each) {
    std::size_t attempts = 0;
    std::size_t accepted = 0;
    for (std::size_t producer = 0; producer < Producers; ++producer) {
        const auto count = counts[producer];
        EXPECT_EQ(count.accepted, targets[producer]);
        attempts += count.attempts;
        accepted += count.accepted;
        if (report_each) {
            std::cout << "producer=" << producer << " attempts=" << count.attempts
                      << " accepted=" << count.accepted << " full="
                      << count.attempts - count.accepted << '\n';
        }
    }
    EXPECT_EQ(logger.registered_producers(), Producers);
    EXPECT_EQ(logger.dropped_count(), attempts - accepted);
    verify_record_prefix(file, targets, true);
    std::cout << "total attempts=" << attempts << " accepted=" << accepted
              << " full=" << attempts - accepted << '\n';
}

TEST(AsyncLoggerStressTest, DrainsOneMillionAcceptedMessagesFromEightProducers) {
    const LogTestDirectory output;
    AsyncLogger<> logger(output.file);
    std::array<unsigned, 8> targets;
    targets.fill(125000);
    std::array<SubmissionCounts, 8> counts{};
    std::array<std::future<bool>, 8> producers;
    std::promise<void> begin;
    const auto start = begin.get_future().share();
    for (unsigned i = 0; i < producers.size(); ++i) {
        producers[i] = std::async(std::launch::async, [&, i] {
            start.wait();
            return submit_records(logger, i, targets[i], counts[i],
                                  std::chrono::steady_clock::now() + std::chrono::seconds(90));
        });
    }
    begin.set_value();
    for (auto& producer : producers) {
        EXPECT_TRUE(producer.get());
    }
    logger.stop();
    verify_submissions(logger, output.file, targets, counts, true);
}

template <std::size_t Capacity>
void stress_queue_capacity() {
    SCOPED_TRACE(Capacity);
    const LogTestDirectory output;
    LoggerGate worker;
    const LoggerHookScope hooks{{LoggerTestPoint::BeforeVisit, worker}};
    AsyncLogger<Capacity, LoggerTestHooks> logger(output.file);
    EXPECT_TRUE(worker.wait_until_reached());
    const std::array<unsigned, 3> targets{8 * Capacity, 11 * Capacity, 15 * Capacity};
    std::array<SubmissionCounts, 3> counts{};
    std::array<std::future<bool>, 3> producers;
    std::array<std::promise<bool>, 3> filled;
    std::promise<void> resume;
    const auto start = resume.get_future().share();
    for (unsigned i = 0; i < producers.size(); ++i) {
        producers[i] = std::async(std::launch::async, [&, i] {
            const auto initial_deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
            const bool used_all_slots = submit_records(logger, i, Capacity, counts[i], initial_deadline);
            const auto full = logger.log_result(LogLevel::Info, "unexpected record");
            ++counts[i].attempts;
            filled[i].set_value(used_all_slots && counts[i].attempts == Capacity + 1 &&
                                full == LogSubmission::Full);
            start.wait();
            return submit_records(logger, i, targets[i], counts[i],
                                  std::chrono::steady_clock::now() + std::chrono::seconds(15));
        });
    }
    for (auto& producer : filled) {
        auto result = producer.get_future();
        const auto status = result.wait_for(std::chrono::seconds(6));
        EXPECT_EQ(status, std::future_status::ready);
        if (status == std::future_status::ready) {
            EXPECT_TRUE(result.get());
        }
    }
    EXPECT_EQ(logger.dropped_count(), producers.size());
    worker.release();
    resume.set_value();
    for (auto& producer : producers) {
        EXPECT_TRUE(producer.get());
    }
    logger.stop();
    std::cout << "capacity=" << Capacity << ' ';
    verify_submissions(logger, output.file, targets, counts, false);
}

TEST(AsyncLoggerStressTest, UsesAndReusesEverySlotAcrossFiveCapacities) {
    stress_queue_capacity<1>();
    stress_queue_capacity<2>();
    stress_queue_capacity<16>();
    stress_queue_capacity<128>();
    stress_queue_capacity<1024>();
}

TEST(AsyncLoggerStressTest, RepeatsFlushBoundariesWithTwoConcurrentCallers) {
    const LogTestDirectory output;
    AsyncLogger<128> logger(output.file);
    constexpr unsigned rounds = 20;
    constexpr unsigned batch = 128;
    constexpr unsigned producers_count = 3;
    std::array<SubmissionCounts, producers_count> counts{};
    std::array<std::array<std::promise<bool>, producers_count>, rounds> boundaries;
    std::array<std::promise<void>, rounds> resume;
    std::array<std::shared_future<void>, rounds> next;
    for (unsigned round = 0; round < rounds; ++round) {
        next[round] = resume[round].get_future().share();
    }

    std::array<std::future<bool>, producers_count> producers;
    for (unsigned i = 0; i < producers.size(); ++i) {
        producers[i] = std::async(std::launch::async, [&, i] {
            const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(30);
            bool submitted = true;
            for (unsigned round = 0; round < rounds; ++round) {
                submitted = submitted &&
                    submit_records(logger, i, (2 * round + 1) * batch, counts[i], deadline);
                boundaries[round][i].set_value(submitted);
                next[round].wait();
                submitted = submitted &&
                    submit_records(logger, i, (2 * round + 2) * batch, counts[i], deadline);
            }
            return submitted;
        });
    }

    unsigned completed = 0;
    for (unsigned round = 0; round < rounds; ++round) {
        SCOPED_TRACE(round);
        for (auto& boundary : boundaries[round]) {
            auto result = boundary.get_future();
            const auto status = result.wait_for(std::chrono::seconds(5));
            EXPECT_EQ(status, std::future_status::ready);
            if (status == std::future_status::ready) {
                EXPECT_TRUE(result.get());
            }
        }
        std::array<unsigned, producers_count> targets;
        targets.fill((2 * round + 1) * batch);
        auto flush = [&] {
            next[round].wait();
            logger.flush();
            verify_record_prefix(output.file, targets, false);
        };
        auto first = std::async(std::launch::async, flush);
        auto second = std::async(std::launch::async, flush);
        resume[round].set_value();
        for (auto* caller : {&first, &second}) {
            try {
                caller->get();
                ++completed;
            } catch (const std::exception& error) {
                ADD_FAILURE() << error.what();
            }
        }
    }
    for (auto& producer : producers) {
        EXPECT_TRUE(producer.get());
    }
    logger.stop();
    std::array<unsigned, producers_count> final_targets;
    final_targets.fill(2 * rounds * batch);
    verify_submissions(logger, output.file, final_targets, counts, false);
    EXPECT_EQ(completed, 2 * rounds);
    std::cout << "flushes completed=" << completed << " verified boundaries=" << rounds << '\n';
}

TEST(AsyncLoggerLifecycleTest, RepeatedlyClosesAdmissionBeforeAndAfterRegistration) {
    constexpr unsigned repetitions = 12;
    for (unsigned round = 0; round < repetitions; ++round) {
        SCOPED_TRACE(round);
        const LogTestDirectory output;
        LoggerGate admitted;
        LoggerGate closed(true);
        const LoggerHookScope hooks{{LoggerTestPoint::AdmissionClosed, closed}};
        AsyncLogger<2, LoggerTestHooks> logger(output.file);
        const bool prepared = round % 2 != 0;
        auto producer = std::async(std::launch::async, [&] {
            if (prepared && !logger.prepare_producer()) {
                return LogSubmission::Failed;
            }
            LoggerTestHooks::admission_pause = &admitted;
            const auto result = logger.log_result(LogLevel::Info, "round {}", round);
            LoggerTestHooks::admission_pause = nullptr;
            return result;
        });
        EXPECT_TRUE(admitted.wait_until_reached());
        EXPECT_EQ(logger.registered_producers(), prepared ? 1U : 0U);
        auto first = std::async(std::launch::async, [&] { logger.stop(); });
        EXPECT_TRUE(closed.wait_until_reached());
        auto second = std::async(std::launch::async, [&] { logger.stop(); });
        auto flush = std::async(std::launch::async, [&] { logger.flush(); });
        EXPECT_EQ(first.wait_for(std::chrono::seconds(0)), std::future_status::timeout);
        EXPECT_EQ(logger.log_result(LogLevel::Info, "closed"), LogSubmission::Stopped);
        EXPECT_FALSE(logger.prepare_producer());
        admitted.release();
        EXPECT_EQ(producer.get(), LogSubmission::Accepted);
        EXPECT_NO_THROW(first.get());
        EXPECT_NO_THROW(second.get());
        EXPECT_NO_THROW(flush.get());
        EXPECT_EQ(logger.registered_producers(), 1U);
        EXPECT_EQ(logger.dropped_count(), 0U);
        EXPECT_EQ(read_log_messages(output.file),
                  (std::vector<std::string>{"round " + std::to_string(round)}));
    }
    std::cout << "shutdown schedules=" << repetitions << '\n';
}

TEST(AsyncLoggerLifecycleTest, RecreatesOneHundredLoggersAtSameAddress) {
    constexpr unsigned rounds = 100;
    using Logger = AsyncLogger<2>;
    std::filesystem::path directory;
    {
        const LogTestDirectory output;
        directory = output.file.parent_path();
        std::optional<Logger> logger;
        Logger* address = nullptr;
        std::array<std::promise<Logger*>, rounds> instances;
        std::array<std::promise<bool>, rounds> completed;
        auto persistent = std::async(std::launch::async, [&] {
            for (unsigned round = 0; round < rounds; ++round) {
                auto* current = instances[round].get_future().get();
                completed[round].set_value(
                    current == nullptr || current->log(LogLevel::Info, "persistent {}", round));
            }
        });
        for (unsigned round = 0; round < rounds; ++round) {
            SCOPED_TRACE(round);
            const auto path = directory / (std::to_string(round) + ".log");
            logger.emplace(path);
            if (round == 0) {
                address = &*logger;
            }
            EXPECT_EQ(address, &*logger);
            const bool empty = round % 5 == 0;
            instances[round].set_value(empty ? nullptr : &*logger);
            if (!empty) {
                EXPECT_TRUE(logger->log(LogLevel::Info, "main {}", round));
                auto short_lived = std::async(std::launch::async, [&] {
                    return logger->log(LogLevel::Info, "short {}", round);
                });
                EXPECT_TRUE(short_lived.get());
            }
            EXPECT_TRUE(completed[round].get_future().get());
            EXPECT_EQ(logger->registered_producers(), empty ? 0U : 3U);
            if (round % 2 == 0) {
                EXPECT_NO_THROW(logger->stop());
                EXPECT_NO_THROW(logger->stop());
            }
            logger.reset();
            auto messages = read_log_messages(path);
            std::sort(messages.begin(), messages.end());
            const auto suffix = std::to_string(round);
            const auto expected = empty ? std::vector<std::string>{} :
                std::vector<std::string>{"main " + suffix, "persistent " + suffix, "short " + suffix};
            EXPECT_EQ(messages, expected);
        }
        persistent.get();
    }
    EXPECT_FALSE(std::filesystem::exists(directory));
    std::cout << "lifecycles=100 empty=20 nonempty=80 explicit=50 destructor=50\n";
}

TEST(AsyncLoggerLifecycleTest, RetainsIndependentQueuesForShortLivedThreads) {
    constexpr unsigned threads = 64;
    std::filesystem::path directory;
    {
        const LogTestDirectory output;
        directory = output.file.parent_path();
        LoggerGate worker;
        const LoggerHookScope hooks{{LoggerTestPoint::BeforeVisit, worker}};
        AsyncLogger<1024, LoggerTestHooks> logger(output.file);
        EXPECT_TRUE(worker.wait_until_reached());
        std::vector<std::thread::id> ids;
        for (unsigned i = 0; i < threads; ++i) {
            auto producer = std::async(std::launch::async, [&, i] {
                const auto id = std::this_thread::get_id();
                EXPECT_TRUE(logger.log(LogLevel::Info, "{} {} {}", i, 0, i * 17U));
                EXPECT_TRUE(logger.log(LogLevel::Info, "{} {} {}", i, 1, 31U + i * 17U));
                return id;
            });
            const auto id = producer.get();
            if (std::find(ids.begin(), ids.end(), id) == ids.end()) {
                ids.push_back(id);
            }
            EXPECT_EQ(logger.registered_producers(), i + 1);
        }
        EXPECT_EQ(logger.dropped_count(), 0U);
        worker.release();
        logger.stop();
        std::array<unsigned, threads> targets;
        targets.fill(2);
        verify_record_prefix(output.file, targets, true);
        std::cout << "retained queues=" << logger.registered_producers()
                  << " distinct thread IDs=" << ids.size() << " accepted=128 full=0\n";
    }
    EXPECT_FALSE(std::filesystem::exists(directory));
}

#if defined(__linux__)
TEST(AsyncLoggerLifecycleTest, DestructorJoinsAfterUnreportedOutputFailure) {
    ASSERT_TRUE(std::filesystem::exists("/dev/full"));
    // Small enough for buffered output. On destruction the worker drains,
    // encounters the output error, and reports it without throwing.
    AsyncLogger<2> logger("/dev/full");
    EXPECT_TRUE(logger.log(LogLevel::Info, "destructor failure"));
}
#endif

}  // namespace
