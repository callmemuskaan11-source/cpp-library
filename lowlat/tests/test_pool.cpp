#include <lowlat/memory_pool.hpp>

#include <gtest/gtest.h>

#include <array>
#include <cstdint>
#include <memory>
#include <stdexcept>
#include <string>
#include <type_traits>
#include <utility>

namespace {

using lowlat::MemoryPool;
using Pool = MemoryPool<int, 3>;
static_assert(!std::is_copy_constructible_v<Pool>);
static_assert(!std::is_copy_assignable_v<Pool>);
static_assert(!std::is_move_constructible_v<Pool>);
static_assert(!std::is_move_assignable_v<Pool>);
static_assert(noexcept(std::declval<const Pool&>().available()));
static_assert(noexcept(std::declval<Pool&>().create(1)));
static_assert(noexcept(std::declval<Pool&>().destroy(nullptr)));

TEST(MemoryPoolTest, TracksAvailableSlotsAndIgnoresNullptr) {
    Pool pool;
    EXPECT_EQ(pool.available(), 3U);
    pool.destroy(nullptr);
    EXPECT_EQ(pool.available(), 3U);

    auto* value = pool.create(42);
    ASSERT_NE(value, nullptr);
    EXPECT_EQ(*value, 42);
    EXPECT_EQ(pool.available(), 2U);
    pool.destroy(value);
    EXPECT_EQ(pool.available(), 3U);
}

struct Counts {
    int constructions = 0;
    int destructions = 0;
};

struct Tracked {
    Tracked(Counts& counts, int value) noexcept : counts(counts), value(value) {
        ++counts.constructions;
    }

    ~Tracked() noexcept { ++counts.destructions; }

    Counts& counts;
    int value;
};

static_assert(!std::is_default_constructible_v<Tracked>);

TEST(MemoryPoolTest, ExhaustsAllSlotsWithoutCallingAnotherConstructor) {
    Counts counts;
    MemoryPool<Tracked, 3> pool;
    auto* first = pool.create(counts, 1);
    ASSERT_NE(first, nullptr);
    ASSERT_NE(pool.create(counts, 2), nullptr);
    ASSERT_NE(pool.create(counts, 3), nullptr);
    EXPECT_EQ(pool.available(), 0U);
    EXPECT_EQ(pool.create(counts, 4), nullptr);
    EXPECT_EQ(counts.constructions, 3);

    pool.destroy(first);
    EXPECT_EQ(pool.available(), 1U);
    auto* replacement = pool.create(counts, 5);
    ASSERT_NE(replacement, nullptr);
    EXPECT_EQ(replacement->value, 5);
    EXPECT_EQ(pool.available(), 0U);
    EXPECT_EQ(counts.constructions, 4);
    EXPECT_EQ(counts.destructions, 1);
}

TEST(MemoryPoolTest, ReusesAllSmallSlotsInFreeListOrder) {
    MemoryPool<char, 5> pool;
    std::array<char*, 5> first{};
    std::array<std::uintptr_t, 5> addresses{};
    for (std::size_t i = 0; i < first.size(); ++i) {
        first[i] = pool.create('a');
        ASSERT_NE(first[i], nullptr);
        addresses[i] = reinterpret_cast<std::uintptr_t>(first[i]);
    }
    ASSERT_EQ(pool.create('b'), nullptr);
    for (auto* value : first) {
        EXPECT_EQ(*value, 'a');
        pool.destroy(value);
    }
    EXPECT_EQ(pool.available(), first.size());
    for (auto it = addresses.rbegin(); it != addresses.rend(); ++it) {
        auto* value = pool.create('c');
        ASSERT_NE(value, nullptr);
        EXPECT_EQ(reinterpret_cast<std::uintptr_t>(value), *it);
        EXPECT_EQ(*value, 'c');
    }
    EXPECT_EQ(pool.available(), 0U);
}

struct Forwarded {
    Forwarded(int& source, std::unique_ptr<int>&& owned)
        : source(source), owned(std::move(owned)) {}

    int& source;
    std::unique_ptr<int> owned;
};

TEST(MemoryPoolTest, PerfectlyForwardsLvaluesAndMoveOnlyArguments) {
    MemoryPool<Forwarded, 1> pool;
    int source = 7;
    auto owned = std::make_unique<int>(11);
    auto* value = pool.create(source, std::move(owned));
    ASSERT_NE(value, nullptr);
    EXPECT_EQ(&value->source, &source);
    EXPECT_EQ(owned, nullptr);
    ASSERT_NE(value->owned, nullptr);
    EXPECT_EQ(*value->owned, 11);
}

TEST(MemoryPoolTest, ReusesCapacityOneForNonTrivialMoveOnlyValues) {
    MemoryPool<std::unique_ptr<int>, 1> pool;
    auto* first = pool.create(std::make_unique<int>(7));
    ASSERT_NE(first, nullptr);
    ASSERT_NE(*first, nullptr);
    EXPECT_EQ(**first, 7);
    const auto address = reinterpret_cast<std::uintptr_t>(first);
    pool.destroy(first);

    auto* second = pool.create(std::make_unique<int>(9));
    ASSERT_NE(second, nullptr);
    EXPECT_EQ(reinterpret_cast<std::uintptr_t>(second), address);
    ASSERT_NE(*second, nullptr);
    EXPECT_EQ(**second, 9);
}

TEST(MemoryPoolTest, ConstructsStringsInPlace) {
    MemoryPool<std::string, 1> pool;
    auto* value = pool.create(128, 'x');
    ASSERT_NE(value, nullptr);
    EXPECT_EQ(*value, std::string(128, 'x'));
    pool.destroy(value);
    EXPECT_EQ(pool.available(), 1U);
}

TEST(MemoryPoolTest, DestroysOnlyLiveObjectsDuringFinalCleanup) {
    Counts counts;
    {
        MemoryPool<Tracked, 4> pool;
        auto* released = pool.create(counts, 1);
        ASSERT_NE(released, nullptr);
        ASSERT_NE(pool.create(counts, 2), nullptr);
        ASSERT_NE(pool.create(counts, 3), nullptr);
        pool.destroy(released);
        EXPECT_EQ(counts.constructions, 3);
        EXPECT_EQ(counts.destructions, 1);
    }
    EXPECT_EQ(counts.constructions, 3);
    EXPECT_EQ(counts.destructions, 3);
}

struct alignas(128) Aligned {
    explicit Aligned(int value) noexcept : value(value) {}
    int value;
};

TEST(MemoryPoolTest, AlignsEveryOverAlignedSlot) {
    MemoryPool<Aligned, 3> pool;
    for (int i = 0; i < 3; ++i) {
        auto* value = pool.create(i);
        ASSERT_NE(value, nullptr);
        EXPECT_EQ(reinterpret_cast<std::uintptr_t>(value) % alignof(Aligned), 0U);
        EXPECT_EQ(value->value, i);
    }
}

struct Throwing {
    Throwing(Counts& counts, bool fail) : counts(counts) {
        if (fail) {
            throw std::runtime_error("construction failed");
        }
        ++counts.constructions;
    }

    ~Throwing() noexcept { ++counts.destructions; }
    Counts& counts;
};

static_assert(!noexcept(std::declval<MemoryPool<Throwing, 2>&>().create(
    std::declval<Counts&>(), true)));

TEST(MemoryPoolTest, RestoresFreeListHeadAndCountAfterConstructorThrows) {
    Counts counts;
    {
        MemoryPool<Throwing, 2> pool;
        auto* first = pool.create(counts, false);
        ASSERT_NE(first, nullptr);
        const auto address = reinterpret_cast<std::uintptr_t>(first);
        pool.destroy(first);
        EXPECT_THROW(pool.create(counts, true), std::runtime_error);
        EXPECT_EQ(pool.available(), 2U);
        EXPECT_EQ(counts.constructions, 1);
        EXPECT_EQ(counts.destructions, 1);

        auto* replacement = pool.create(counts, false);
        ASSERT_NE(replacement, nullptr);
        EXPECT_EQ(reinterpret_cast<std::uintptr_t>(replacement), address);
        ASSERT_NE(pool.create(counts, false), nullptr);
        EXPECT_EQ(pool.available(), 0U);
    }
    EXPECT_EQ(counts.constructions, 3);
    EXPECT_EQ(counts.destructions, 3);
}

}  // namespace
