#include <lowlat/spsc_ring_buffer.hpp>

#include <gtest/gtest.h>

#include <cstddef>
#include <cstdint>
#include <memory>
#include <stdexcept>
#include <string>
#include <thread>
#include <type_traits>
#include <utility>

namespace {

template <typename T>
class SpscRingBufferTest : public testing::Test {};

template <template <typename, std::size_t> class Implementation>
struct QueueVersion {
    template <typename T, std::size_t N>
    using Queue = Implementation<T, N>;
};

using Baseline = QueueVersion<lowlat::SpscRingBuffer>;
using Padded = QueueVersion<lowlat::SpscRingBufferPadded>;
using Cached = QueueVersion<lowlat::SpscRingBufferCached>;
using QueueVersions = testing::Types<Baseline, Padded, Cached>;

struct QueueVersionNames {
    template <typename Version>
    static std::string GetName(int index) {
        return "V" + std::to_string(index + 1);
    }
};

TYPED_TEST_SUITE(SpscRingBufferTest, QueueVersions, QueueVersionNames);

template <typename Version, typename T, std::size_t N>
using QueueFor = typename Version::template Queue<T, N>;

TYPED_TEST(SpscRingBufferTest, StartsEmptyAndFailedPopPreservesOutput) {
    using Queue = QueueFor<TypeParam, int, 4>;
    static_assert(!std::is_copy_constructible_v<Queue>);
    static_assert(!std::is_copy_assignable_v<Queue>);
    static_assert(!std::is_move_constructible_v<Queue>);
    static_assert(!std::is_move_assignable_v<Queue>);
    static_assert(noexcept(std::declval<Queue&>().try_push(1)));
    static_assert(noexcept(std::declval<Queue&>().try_push(std::declval<const int&>())));
    static_assert(noexcept(std::declval<Queue&>().try_pop(std::declval<int&>())));

    QueueFor<TypeParam, int, 4> queue;
    int out = 42;
    EXPECT_TRUE(queue.empty());
    EXPECT_EQ(queue.size_approx(), 0U);
    EXPECT_FALSE(queue.try_pop(out));
    EXPECT_EQ(out, 42);
}

TYPED_TEST(SpscRingBufferTest, PushesAndPopsOneElement) {
    QueueFor<TypeParam, int, 4> queue;
    const int value = 42;
    ASSERT_TRUE(queue.try_push(value));
    EXPECT_FALSE(queue.empty());
    EXPECT_EQ(queue.size_approx(), 1U);

    int out = 0;
    ASSERT_TRUE(queue.try_pop(out));
    EXPECT_EQ(out, value);
    EXPECT_TRUE(queue.empty());
}

TYPED_TEST(SpscRingBufferTest, UsesEverySlotAndPreservesFifoAcrossWraparound) {
    QueueFor<TypeParam, int, 4> queue;
    for (int round = 0; round < 100; ++round) {
        const int first = round * 5;
        for (int offset = 0; offset < 4; ++offset) {
            ASSERT_TRUE(queue.try_push(first + offset));
            EXPECT_EQ(queue.size_approx(), static_cast<std::size_t>(offset + 1));
        }
        EXPECT_FALSE(queue.try_push(-1));

        int out = -1;
        for (int offset = 0; offset < 3; ++offset) {
            ASSERT_TRUE(queue.try_pop(out));
            EXPECT_EQ(out, first + offset);
        }
        ASSERT_TRUE(queue.try_push(first + 4));
        // Drain the two remaining entries before starting the next round.
        ASSERT_TRUE(queue.try_pop(out));
        EXPECT_EQ(out, first + 3);
        ASSERT_TRUE(queue.try_pop(out));
        EXPECT_EQ(out, first + 4);
        EXPECT_TRUE(queue.empty());
    }
}

TYPED_TEST(SpscRingBufferTest, CapacityOneCanBeReused) {
    QueueFor<TypeParam, int, 1> queue;
    int out = -1;
    for (int value = 0; value < 10; ++value) {
        ASSERT_TRUE(queue.try_push(value));
        EXPECT_EQ(queue.size_approx(), 1U);
        EXPECT_FALSE(queue.try_push(-1));
        ASSERT_TRUE(queue.try_pop(out));
        EXPECT_EQ(out, value);
        EXPECT_FALSE(queue.try_pop(out));
        EXPECT_EQ(out, value);
    }
}

TYPED_TEST(SpscRingBufferTest, FailedPushPreservesMoveOnlyInput) {
    QueueFor<TypeParam, std::unique_ptr<int>, 1> queue;
    ASSERT_TRUE(queue.try_push(std::make_unique<int>(1)));

    auto input = std::make_unique<int>(2);
    auto* original = input.get();
    EXPECT_FALSE(queue.try_push(std::move(input)));
    EXPECT_EQ(input.get(), original);

    std::unique_ptr<int> out;
    ASSERT_TRUE(queue.try_pop(out));
    ASSERT_NE(out, nullptr);
    EXPECT_EQ(*out, 1);
    ASSERT_TRUE(queue.try_push(std::move(input)));
    EXPECT_EQ(input, nullptr);
    ASSERT_TRUE(queue.try_pop(out));
    EXPECT_EQ(out.get(), original);
    EXPECT_FALSE(queue.try_pop(out));
    EXPECT_EQ(out.get(), original);
}

TYPED_TEST(SpscRingBufferTest, SupportsStringCopiesAndMoves) {
    QueueFor<TypeParam, std::string, 2> queue;
    const std::string first(128, 'a');
    std::string second(128, 'b');
    ASSERT_TRUE(queue.try_push(first));
    ASSERT_TRUE(queue.try_push(std::move(second)));

    std::string out;
    ASSERT_TRUE(queue.try_pop(out));
    EXPECT_EQ(out, first);
    ASSERT_TRUE(queue.try_pop(out));
    EXPECT_EQ(out, std::string(128, 'b'));
}

struct LifetimeCounts {
    int constructed = 0;
    int destroyed = 0;
};

struct Tracked {
    Tracked(LifetimeCounts& counts, int value) noexcept : counts(counts), value(value) {
        ++counts.constructed;
    }

    Tracked(const Tracked& other) noexcept : Tracked(other.counts, other.value) {}

    Tracked& operator=(Tracked&& other) noexcept {
        value = other.value;
        return *this;
    }

    ~Tracked() noexcept { ++counts.destroyed; }

    LifetimeCounts& counts;
    int value;
};

static_assert(!std::is_default_constructible_v<Tracked>);

TYPED_TEST(SpscRingBufferTest, DestroysPoppedAndRemainingElementsExactlyOnce) {
    LifetimeCounts counts;
    {
        const Tracked input(counts, 42);
        Tracked out(counts, 0);
        {
            QueueFor<TypeParam, Tracked, 2> queue;
            EXPECT_EQ(counts.constructed, 2);
            ASSERT_TRUE(queue.try_push(input));
            ASSERT_TRUE(queue.try_push(input));
            EXPECT_FALSE(queue.try_push(input));
            EXPECT_EQ(counts.constructed, 4);
            ASSERT_TRUE(queue.try_pop(out));
            EXPECT_EQ(out.value, 42);
            EXPECT_EQ(counts.destroyed, 1);
            ASSERT_TRUE(queue.try_push(input));
            EXPECT_EQ(counts.constructed, 5);
        }
        EXPECT_EQ(counts.destroyed, 3);
    }
    EXPECT_EQ(counts.constructed, 5);
    EXPECT_EQ(counts.destroyed, 5);
}

struct alignas(128) OverAligned {
    int value;
    bool source_aligned = false;

    OverAligned& operator=(OverAligned&& other) noexcept {
        value = other.value;
        source_aligned = reinterpret_cast<std::uintptr_t>(&other) % alignof(OverAligned) == 0;
        return *this;
    }

    explicit OverAligned(int value) noexcept : value(value) {}
    OverAligned(const OverAligned&) = default;
};

TYPED_TEST(SpscRingBufferTest, AlignsEverySlotForOverAlignedElements) {
    QueueFor<TypeParam, OverAligned, 4> queue;
    for (int value = 0; value < 4; ++value) {
        ASSERT_TRUE(queue.try_push(OverAligned{value}));
    }
    OverAligned out{-1};
    for (int value = 0; value < 4; ++value) {
        ASSERT_TRUE(queue.try_pop(out));
        EXPECT_EQ(out.value, value);
        EXPECT_TRUE(out.source_aligned);
    }
}

struct ThrowingCopy {
    int value;
    bool throw_on_copy;

    explicit ThrowingCopy(int value, bool throw_on_copy = false) noexcept
        : value(value), throw_on_copy(throw_on_copy) {}

    ThrowingCopy(const ThrowingCopy& other) : ThrowingCopy(other.value, other.throw_on_copy) {
        if (throw_on_copy) {
            throw std::runtime_error("copy failed");
        }
    }

    ThrowingCopy& operator=(ThrowingCopy&&) noexcept = default;
};

TYPED_TEST(SpscRingBufferTest, ThrowingConstructionLeavesTailUnchanged) {
    using Queue = QueueFor<TypeParam, ThrowingCopy, 2>;
    static_assert(!noexcept(std::declval<Queue&>().try_push(std::declval<const ThrowingCopy&>())));
    Queue queue;
    const ThrowingCopy first(1);
    const ThrowingCopy bad(2, true);
    const ThrowingCopy last(3);
    ASSERT_TRUE(queue.try_push(first));
    EXPECT_THROW(queue.try_push(bad), std::runtime_error);
    EXPECT_EQ(queue.size_approx(), 1U);
    ASSERT_TRUE(queue.try_push(last));

    ThrowingCopy out(0);
    ASSERT_TRUE(queue.try_pop(out));
    EXPECT_EQ(out.value, 1);
    ASSERT_TRUE(queue.try_pop(out));
    EXPECT_EQ(out.value, 3);
    EXPECT_TRUE(queue.empty());
}

TYPED_TEST(SpscRingBufferTest, TransfersEveryValueInOrderAcrossTwoThreads) {
    constexpr std::size_t capacity = 256;
    constexpr int count = 100'000;
    QueueFor<TypeParam, int, capacity> queue;

    std::thread producer([&] {
        for (int value = 0; value < count; ++value) {
            while (!queue.try_push(value)) {
                std::this_thread::yield();
            }
        }
    });

    bool fifo = true;
    bool size_bounded = true;
    for (int expected = 0; expected < count; ++expected) {
        int out = -1;
        while (!queue.try_pop(out)) {
            std::this_thread::yield();
        }
        fifo &= out == expected;
        size_bounded &= queue.size_approx() <= capacity;
    }

    producer.join();
    EXPECT_TRUE(fifo);
    EXPECT_TRUE(size_bounded);
    int out = -1;
    EXPECT_FALSE(queue.try_pop(out));
    EXPECT_TRUE(queue.empty());
}

TEST(SpscPaddedLayoutTest, ReservesTwoIndependentCacheLines) {
    using lowlat::detail::SpscPaddedIndex;
    using lowlat::detail::SpscPaddedIndices;
    constexpr auto line = lowlat::kCacheLine;
    using OrdinaryQueue = lowlat::SpscRingBufferPadded<int, 1>;
    using OverAlignedQueue = lowlat::SpscRingBufferPadded<OverAligned, 4>;
    static_assert(alignof(OrdinaryQueue) >= line);
    static_assert(alignof(OverAlignedQueue) >= alignof(OverAligned));
    static_assert(sizeof(OrdinaryQueue) >= 2 * line + sizeof(int));
    static_assert(sizeof(OverAlignedQueue) >= 2 * line + 4 * sizeof(OverAligned));

    SpscPaddedIndices indices;
    const auto head = reinterpret_cast<std::uintptr_t>(&indices.head.value);
    const auto tail = reinterpret_cast<std::uintptr_t>(&indices.tail.value);
    EXPECT_EQ(sizeof(SpscPaddedIndex), line);
    EXPECT_EQ(sizeof(indices), 2 * line);
    EXPECT_EQ(head % line, 0U);
    EXPECT_EQ(tail % line, 0U);
    EXPECT_EQ(tail - head, line);
}

TEST(SpscCachedTest, ReusesCapacityFromARefreshedHead) {
    lowlat::SpscRingBufferCached<int, 4> queue;
    for (int i = 0; i < 4; ++i) {
        ASSERT_TRUE(queue.try_push(i));
    }
    EXPECT_FALSE(queue.try_push(-1));

    int out = -1;
    ASSERT_TRUE(queue.try_pop(out));
    EXPECT_EQ(out, 0);
    ASSERT_TRUE(queue.try_pop(out));
    EXPECT_EQ(out, 1);

    // The next push must observe the released slots. The following push can
    // reuse the same observation, with no intervening consumer operation.
    ASSERT_TRUE(queue.try_push(4));
    ASSERT_TRUE(queue.try_push(5));
    EXPECT_FALSE(queue.try_push(-1));
    for (int expected = 2; expected <= 5; ++expected) {
        ASSERT_TRUE(queue.try_pop(out));
        EXPECT_EQ(out, expected);
    }
    EXPECT_TRUE(queue.empty());
}

TEST(SpscCachedTest, DrainsPublishedBatchesAcrossRepeatedFullAndEmptyTransitions) {
    lowlat::SpscRingBufferCached<int, 4> queue;
    int out = -1;
    EXPECT_FALSE(queue.try_pop(out));
    EXPECT_EQ(out, -1);
    for (int first = 0; first < 400; first += 4) {
        for (int i = first; i < first + 4; ++i) {
            ASSERT_TRUE(queue.try_push(i));
        }
        EXPECT_FALSE(queue.try_push(-1));

        // The first pop must observe the new tail. The rest of the batch is
        // already covered by that observation without any further publication.
        for (int expected = first; expected < first + 4; ++expected) {
            ASSERT_TRUE(queue.try_pop(out));
            EXPECT_EQ(out, expected);
        }
        EXPECT_FALSE(queue.try_pop(out));
        EXPECT_EQ(out, first + 3);
        EXPECT_TRUE(queue.empty());
    }
}

TEST(SpscCachedTest, ThrowingConstructionCanBeRetriedAfterHeadRefresh) {
    lowlat::SpscRingBufferCached<ThrowingCopy, 1> queue;
    const ThrowingCopy first(1);
    const ThrowingCopy bad(2, true);
    const ThrowingCopy last(3);
    ThrowingCopy out(0);

    ASSERT_TRUE(queue.try_push(first));
    EXPECT_FALSE(queue.try_push(bad));
    ASSERT_TRUE(queue.try_pop(out));
    EXPECT_EQ(out.value, 1);

    // The cached head still reports full. Refreshing it permits construction,
    // but the exception must leave the published tail and output untouched.
    EXPECT_THROW(queue.try_push(bad), std::runtime_error);
    EXPECT_EQ(queue.size_approx(), 0U);
    EXPECT_FALSE(queue.try_pop(out));
    EXPECT_EQ(out.value, 1);
    ASSERT_TRUE(queue.try_push(last));
    ASSERT_TRUE(queue.try_pop(out));
    EXPECT_EQ(out.value, 3);
    EXPECT_TRUE(queue.empty());
}

TEST(SpscCachedTest, ReservesOneRegionForEachWorkersIndices) {
    using lowlat::detail::SpscCachedConsumerIndices;
    using lowlat::detail::SpscCachedProducerIndices;
    using Queue = lowlat::SpscRingBufferCached<OverAligned, 4>;
    constexpr auto line = lowlat::kCacheLine;
    static_assert(alignof(Queue) >= alignof(OverAligned));
    static_assert(sizeof(Queue) >= 2 * line + 4 * sizeof(OverAligned));

    SpscCachedConsumerIndices consumer;
    SpscCachedProducerIndices producer;
    const auto head = reinterpret_cast<std::uintptr_t>(&consumer.head_);
    const auto cached_tail = reinterpret_cast<std::uintptr_t>(&consumer.cached_tail_);
    const auto tail = reinterpret_cast<std::uintptr_t>(&producer.tail_);
    const auto cached_head = reinterpret_cast<std::uintptr_t>(&producer.cached_head_);
    EXPECT_EQ(head % line, 0U);
    EXPECT_EQ(tail % line, 0U);
    EXPECT_EQ(head / line, cached_tail / line);
    EXPECT_EQ(tail / line, cached_head / line);
    EXPECT_NE(head / line, tail / line);
}

}  // namespace
