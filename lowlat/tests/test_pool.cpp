#include <lowlat/memory_pool.hpp>

#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <csignal>
#include <cstdint>
#include <iostream>
#include <memory>
#include <random>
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

#if !defined(NDEBUG) && defined(GTEST_HAS_DEATH_TEST)
class MemoryPoolDeathTest : public testing::Test {
protected:
    void SetUp() override { GTEST_FLAG_SET(death_test_style, "threadsafe"); }
};

// Require the pool's assertion diagnostic as well as the expected exit.
// Sanitizer reports, including the CI TSan exit code 66, must fail the test.
#if defined(__linux__)
using testing::KilledBySignal;
#define EXPECT_POOL_ASSERT(statement, diagnostic) \
    EXPECT_EXIT(statement, KilledBySignal(SIGABRT), diagnostic)
#else
#define EXPECT_POOL_ASSERT(statement, diagnostic) EXPECT_DEATH(statement, diagnostic)
#endif

TEST_F(MemoryPoolDeathTest, RejectsDoubleFreeBeforeReuse) {
    Pool pool;
    auto* value = pool.create(17);
    ASSERT_NE(value, nullptr);
    pool.destroy(value);
    EXPECT_POOL_ASSERT(pool.destroy(value), "slot is free");
}

TEST_F(MemoryPoolDeathTest, RejectsPointerFromAnotherPool) {
    Pool pool;
    Pool other;
    auto* value = other.create(17);
    ASSERT_NE(value, nullptr);
    EXPECT_POOL_ASSERT(pool.destroy(value), "pointer is not a slot start in this pool");
}

TEST_F(MemoryPoolDeathTest, RejectsStackPointer) {
    Pool pool;
    int value = 17;
    EXPECT_POOL_ASSERT(pool.destroy(&value), "pointer is not a slot start in this pool");
}

TEST_F(MemoryPoolDeathTest, RejectsHeapPointer) {
    Pool pool;
    auto value = std::make_unique<int>(17);
    EXPECT_POOL_ASSERT(pool.destroy(value.get()), "pointer is not a slot start in this pool");
}

TEST_F(MemoryPoolDeathTest, RejectsInteriorAddress) {
    struct Bytes {
        char data[8];
    };
    static_assert(alignof(Bytes) == 1);
    MemoryPool<Bytes, 2> pool;
    auto* value = pool.create();
    ASSERT_NE(value, nullptr);
    // The byte is inside a live object. The resulting pointer is only
    // compared as an address by the pool and is never dereferenced.
    auto* interior = reinterpret_cast<Bytes*>(&value->data[1]);
    EXPECT_POOL_ASSERT(pool.destroy(interior), "pointer is not a slot start in this pool");
}

TEST_F(MemoryPoolDeathTest, RejectsFreeSlotWhileNeighborsAreOccupied) {
    Pool pool;
    ASSERT_NE(pool.create(1), nullptr);
    auto* middle = pool.create(2);
    ASSERT_NE(middle, nullptr);
    ASSERT_NE(pool.create(3), nullptr);
    pool.destroy(middle);
    EXPECT_EQ(pool.available(), 1U);
    EXPECT_POOL_ASSERT(pool.destroy(middle), "slot is free");
}

#undef EXPECT_POOL_ASSERT
#endif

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

    int live() const noexcept { return constructions - destructions; }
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

struct Reconstructed {
    Reconstructed(Counts& counts, int& source, int identity, std::unique_ptr<int>&& owned) noexcept
        : counts(counts), source(source), identity(identity), owned(std::move(owned)) {
        ++counts.constructions;
    }

    Reconstructed(const Reconstructed&) = delete;
    Reconstructed(Reconstructed&& other) noexcept
        : Reconstructed(other.counts, other.source, other.identity, std::move(other.owned)) {}
    ~Reconstructed() noexcept { ++counts.destructions; }

    Counts& counts;
    int& source;
    const int identity;
    std::unique_ptr<int> owned;
};

static_assert(!std::is_standard_layout_v<Reconstructed>);
static_assert(!std::is_default_constructible_v<Reconstructed>);
static_assert(!std::is_copy_constructible_v<Reconstructed>);
static_assert(std::is_move_constructible_v<Reconstructed>);

TEST(MemoryPoolLifetimeTest, ReconstructsNonStandardLayoutValueInSameSlot) {
    constexpr int cycles = 100'000;
    Counts counts;
    std::array<int, 2> sources{17, 29};
    std::uintptr_t slot_address = 0;
    {
        MemoryPool<Reconstructed, 1> pool;
        for (int i = 0; i < cycles; ++i) {
            int& source = sources[i % 2];
            auto resource = std::make_unique<int>(i + 1);
            auto* object = pool.create(counts, source, i, std::move(resource));
            ASSERT_NE(object, nullptr);
            const auto address = reinterpret_cast<std::uintptr_t>(object);
            if (i == 0) {
                slot_address = address;
            }
            ASSERT_EQ(address, slot_address);
            ASSERT_EQ(&object->source, &source);
            ASSERT_EQ(object->identity, i);
            ASSERT_EQ(resource, nullptr);
            ASSERT_NE(object->owned, nullptr);
            ASSERT_EQ(*object->owned, i + 1);
            ASSERT_EQ(counts.live(), 1);
            pool.destroy(object);
            ASSERT_EQ(counts.destructions, i + 1);
            ASSERT_EQ(counts.live(), 0);
            ASSERT_EQ(pool.available(), 1U);
        }
    }
    EXPECT_EQ(counts.constructions, cycles);
    EXPECT_EQ(counts.destructions, cycles);
    EXPECT_EQ(counts.live(), 0);
    std::cout << "capacity-one cycles=" << cycles << " constructed=" << counts.constructions
              << " destroyed=" << counts.destructions << " live=" << counts.live() << '\n';
}

TEST(MemoryPoolLifetimeTest, CleansUpPartiallyOccupiedPoolAfterNonFifoReuse) {
    Counts counts;
    {
        MemoryPool<Tracked, 7> pool;
        std::array<Tracked*, 5> objects{};
        for (std::size_t i = 0; i < objects.size(); ++i) {
            objects[i] = pool.create(counts, static_cast<int>(i));
            ASSERT_NE(objects[i], nullptr);
        }
        pool.destroy(objects[3]);
        pool.destroy(objects[0]);
        pool.destroy(objects[4]);
        auto* replacement = pool.create(counts, 99);
        ASSERT_NE(replacement, nullptr);
        EXPECT_EQ(replacement->value, 99);
        EXPECT_EQ(objects[1]->value, 1);
        EXPECT_EQ(objects[2]->value, 2);
        EXPECT_EQ(pool.available(), 4U);
        EXPECT_EQ(counts.constructions, 6);
        EXPECT_EQ(counts.destructions, 3);
        EXPECT_EQ(counts.live(), 3);
    }
    EXPECT_EQ(counts.constructions, 6);
    EXPECT_EQ(counts.destructions, 6);
    EXPECT_EQ(counts.live(), 0);
}

template <std::size_t Alignment>
struct alignas(Alignment) AlignedByte {
    unsigned char value;
};

template <typename T>
void check_slot_alignment() {
    constexpr std::size_t capacity = 5;
    constexpr std::size_t rounds = 16;
    using TestPool = MemoryPool<T, capacity>;
    static_assert(alignof(TestPool) >= alignof(T));
    TestPool pool;
    EXPECT_EQ(reinterpret_cast<std::uintptr_t>(&pool) % alignof(T), 0U);
    std::array<std::uintptr_t, capacity> original{};

    for (std::size_t round = 0; round < rounds; ++round) {
        std::array<T*, capacity> objects{};
        std::array<std::uintptr_t, capacity> addresses{};
        for (std::size_t i = 0; i < capacity; ++i) {
            objects[i] = pool.create();
            ASSERT_NE(objects[i], nullptr);
            addresses[i] = reinterpret_cast<std::uintptr_t>(objects[i]);
            EXPECT_EQ(addresses[i] % alignof(T), 0U);
        }
        EXPECT_EQ(pool.available(), 0U);
        std::sort(addresses.begin(), addresses.end());
        for (std::size_t i = 1; i < capacity; ++i) {
            EXPECT_GE(addresses[i] - addresses[i - 1], std::max(sizeof(T), sizeof(void*)));
        }
        if (round == 0) {
            original = addresses;
        }
        EXPECT_EQ(addresses, original);
        for (std::size_t index : {3U, 0U, 4U, 1U, 2U}) {
            pool.destroy(objects[index]);
        }
        EXPECT_EQ(pool.available(), capacity);
    }
    std::cout << "alignment=" << alignof(T) << " slots=" << capacity
              << " fill_and_release_rounds=" << rounds << '\n';
}

TEST(MemoryPoolLifetimeTest, PreservesAlignmentAndDistinctSlotsAcrossReuse) {
    check_slot_alignment<char>();
    check_slot_alignment<AlignedByte<8>>();
    check_slot_alignment<AlignedByte<16>>();
    check_slot_alignment<AlignedByte<32>>();
    check_slot_alignment<AlignedByte<64>>();
    check_slot_alignment<AlignedByte<128>>();
    check_slot_alignment<AlignedByte<256>>();
}

struct ConstructionFailure {
    int value;
};

struct PartiallyConstructible {
    PartiallyConstructible(Counts& objects, Counts& resources, int& attempts, int value)
        : resource(resources, value), objects(objects) {
        ++attempts;
        if (value < 0) {
            throw ConstructionFailure{value};
        }
        ++objects.constructions;
    }

    ~PartiallyConstructible() noexcept { ++objects.destructions; }

    Tracked resource;
    Counts& objects;
};

TEST(MemoryPoolLifetimeTest, RepeatedExceptionsPreserveLastSlotAndUnwindMembers) {
    constexpr int failures = 64;
    Counts objects;
    Counts resources;
    int attempts = 0;
    {
        MemoryPool<PartiallyConstructible, 3> pool;
        auto* first = pool.create(objects, resources, attempts, 1);
        auto* middle = pool.create(objects, resources, attempts, 2);
        auto* last = pool.create(objects, resources, attempts, 3);
        ASSERT_NE(first, nullptr);
        ASSERT_NE(middle, nullptr);
        ASSERT_NE(last, nullptr);
        const auto address = reinterpret_cast<std::uintptr_t>(middle);
        pool.destroy(middle);

        for (int i = 1; i <= failures; ++i) {
            try {
                static_cast<void>(pool.create(objects, resources, attempts, -i));
                FAIL() << "Expected ConstructionFailure";
            } catch (const ConstructionFailure& error) {
                EXPECT_EQ(error.value, -i);
            }
            ASSERT_EQ(pool.available(), 1U);
            EXPECT_EQ(first->resource.value, 1);
            EXPECT_EQ(last->resource.value, 3);
            EXPECT_EQ(objects.constructions, 3);
            EXPECT_EQ(objects.destructions, 1);
            EXPECT_EQ(objects.live(), 2);
            EXPECT_EQ(resources.constructions, 3 + i);
            EXPECT_EQ(resources.destructions, 1 + i);
            EXPECT_EQ(resources.live(), 2);
        }

        auto* recovered = pool.create(objects, resources, attempts, 99);
        ASSERT_NE(recovered, nullptr);
        EXPECT_EQ(reinterpret_cast<std::uintptr_t>(recovered), address);
        EXPECT_EQ(recovered->resource.value, 99);
        EXPECT_EQ(pool.available(), 0U);
        EXPECT_EQ(pool.create(objects, resources, attempts, -999), nullptr);
        EXPECT_EQ(attempts, failures + 4);
        EXPECT_EQ(objects.live(), 3);
    }
    EXPECT_EQ(objects.constructions, 4);
    EXPECT_EQ(objects.destructions, 4);
    EXPECT_EQ(objects.live(), 0);
    EXPECT_EQ(resources.constructions, failures + 4);
    EXPECT_EQ(resources.destructions, failures + 4);
    EXPECT_EQ(resources.live(), 0);
    std::cout << "constructor_attempts=" << attempts << " failed_constructions=" << failures
              << " objects_constructed=" << objects.constructions
              << " objects_destroyed=" << objects.destructions
              << " members_constructed=" << resources.constructions
              << " members_destroyed=" << resources.destructions << '\n';
}

TEST(MemoryPoolLifetimeTest, DeterministicMillionOperationStress) {
    constexpr std::size_t capacity = 17;
    constexpr int operations = 1'000'000;
    constexpr std::uint32_t seed = 0x4C4F574C;
    struct LiveEntry {
        Tracked* pointer;
        int value;
    };
    std::array<LiveEntry, capacity> model{};
    std::array<std::uintptr_t, capacity> known_addresses{};
    std::size_t live = 0;
    std::size_t known = 0;
    int created = 0;
    int destroyed = 0;
    int exhausted = 0;
    std::mt19937 random(seed);
    Counts counts;

    {
        MemoryPool<Tracked, capacity> pool;
        for (int operation = 0; operation < operations; ++operation) {
            const bool create = random() % 100 < 55;
            if (create || live == 0) {
                auto* value = pool.create(counts, operation);
                if (live == capacity) {
                    ASSERT_EQ(value, nullptr);
                    ++exhausted;
                } else {
                    ASSERT_NE(value, nullptr);
                    const auto address = reinterpret_cast<std::uintptr_t>(value);
                    ASSERT_EQ(address % alignof(Tracked), 0U);
                    for (std::size_t i = 0; i < live; ++i) {
                        ASSERT_NE(value, model[i].pointer);
                    }
                    const auto end = known_addresses.begin() + known;
                    if (std::find(known_addresses.begin(), end, address) == end) {
                        ASSERT_LT(known, capacity);
                        known_addresses[known++] = address;
                    }
                    model[live++] = {value, operation};
                    ++created;
                }
            } else {
                const auto index = random() % live;
                pool.destroy(model[index].pointer);
                --live;
                if (index != live) {
                    model[index] = model[live];
                }
                ++destroyed;
            }
            ASSERT_EQ(pool.available(), capacity - live);
            ASSERT_EQ(counts.constructions, created);
            ASSERT_EQ(counts.destructions, destroyed);
            ASSERT_EQ(static_cast<std::size_t>(counts.live()), live);
            for (std::size_t i = 0; i < live; ++i) {
                ASSERT_EQ(model[i].pointer->value, model[i].value);
            }
        }

        ASSERT_GT(exhausted, 0);
        ASSERT_EQ(known, capacity);
        EXPECT_EQ(created + destroyed + exhausted, operations);
        const auto drain = live;
        while (live != 0) {
            pool.destroy(model[--live].pointer);
        }
        ASSERT_EQ(pool.available(), capacity);

        std::array<Tracked*, capacity> refill{};
        std::array<std::uintptr_t, capacity> refilled_addresses{};
        for (std::size_t i = 0; i < capacity; ++i) {
            refill[i] = pool.create(counts, -1);
            ASSERT_NE(refill[i], nullptr);
            refilled_addresses[i] = reinterpret_cast<std::uintptr_t>(refill[i]);
        }
        std::sort(known_addresses.begin(), known_addresses.end());
        std::sort(refilled_addresses.begin(), refilled_addresses.end());
        ASSERT_EQ(refilled_addresses, known_addresses);
        for (auto* value : refill) {
            pool.destroy(value);
        }
        EXPECT_EQ(pool.available(), capacity);
        EXPECT_EQ(counts.constructions, created + static_cast<int>(capacity));
        EXPECT_EQ(counts.destructions, destroyed + static_cast<int>(drain + capacity));
        EXPECT_EQ(counts.live(), 0);
        std::cout << "seed=" << seed << " random_operations=" << operations
                  << " total_operations=" << operations + drain + 2 * capacity
                  << " random_created=" << created << " random_destroyed=" << destroyed
                  << " exhausted=" << exhausted << " drain=" << drain
                  << " refill=" << capacity << " constructed=" << counts.constructions
                  << " destroyed=" << counts.destructions << " live=" << counts.live() << '\n';
    }
    EXPECT_EQ(counts.constructions, counts.destructions);
    EXPECT_EQ(counts.live(), 0);
}

}  // namespace
