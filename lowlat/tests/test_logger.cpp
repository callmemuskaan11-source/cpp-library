#include <lowlat/async_logger.hpp>
#include <lowlat/spsc_ring_buffer.hpp>

#include <gtest/gtest.h>

#include <array>
#include <cmath>
#include <cstdint>
#include <limits>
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

}  // namespace
