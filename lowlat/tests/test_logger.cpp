#include <lowlat/async_logger.hpp>
#include <lowlat/spsc_ring_buffer.hpp>

#include <gtest/gtest.h>

#include <array>
#include <bitset>
#include <charconv>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <limits>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <type_traits>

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
static_assert(noexcept(std::declval<AsyncLogger<>&>().log(LogLevel::Info, "{}", 1)));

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

}  // namespace
