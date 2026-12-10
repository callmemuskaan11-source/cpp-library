#include <mutex_ring_buffer.hpp>

#include <gtest/gtest.h>

#include <array>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <iostream>
#include <limits>
#include <memory>
#include <stdexcept>
#include <thread>
#include <type_traits>
#include <utility>

namespace {

using lowlat::benchmark_support::MutexRingBuffer;
using Sequence = std::uint64_t;
using Clock = std::chrono::steady_clock;

using IntQueue = MutexRingBuffer<int, 4>;
static_assert(!std::is_copy_constructible_v<IntQueue>);
static_assert(!std::is_copy_assignable_v<IntQueue>);
static_assert(!std::is_move_constructible_v<IntQueue>);
static_assert(!std::is_move_assignable_v<IntQueue>);
static_assert(!noexcept(std::declval<IntQueue&>().try_push(1)));
static_assert(!noexcept(std::declval<IntQueue&>().try_push(std::declval<const int&>())));
static_assert(!noexcept(std::declval<IntQueue&>().try_pop(std::declval<int&>())));
static_assert(!noexcept(std::declval<const IntQueue&>().size_approx()));
static_assert(!noexcept(std::declval<const IntQueue&>().empty()));

TEST(MutexRingBufferTest, StartsEmptyAndTransfersOneValue) {
    IntQueue queue;
    int out = -1;
    EXPECT_TRUE(queue.empty());
    EXPECT_EQ(queue.size_approx(), 0U);
    EXPECT_FALSE(queue.try_pop(out));
    EXPECT_EQ(out, -1);
    const int input = 42;
    ASSERT_TRUE(queue.try_push(input));
    EXPECT_EQ(queue.size_approx(), 1U);
    EXPECT_FALSE(queue.empty());
    ASSERT_TRUE(queue.try_pop(out));
    EXPECT_EQ(out, input);
    EXPECT_TRUE(queue.empty());
}

TEST(MutexRingBufferTest, UsesAllSlotsAndPreservesFifoAcrossWraparound) {
    IntQueue queue;
    int out = -1;
    for (int value = 0; value < 4; ++value) {
        ASSERT_TRUE(queue.try_push(value));
    }
    for (int expected = 0; expected < 100; ++expected) {
        EXPECT_EQ(queue.size_approx(), 4U);
        EXPECT_FALSE(queue.try_push(-1));
        ASSERT_TRUE(queue.try_pop(out));
        EXPECT_EQ(out, expected);
        ASSERT_TRUE(queue.try_push(expected + 4));
    }
    for (int expected = 100; expected < 104; ++expected) {
        ASSERT_TRUE(queue.try_pop(out));
        EXPECT_EQ(out, expected);
    }
    EXPECT_TRUE(queue.empty());
}

TEST(MutexRingBufferTest, CapacityOnePreservesArgumentsOnFailure) {
    MutexRingBuffer<std::unique_ptr<int>, 1> queue;
    ASSERT_TRUE(queue.try_push(std::make_unique<int>(1)));
    auto input = std::make_unique<int>(2);
    const auto* address = input.get();
    EXPECT_FALSE(queue.try_push(std::move(input)));
    EXPECT_EQ(input.get(), address);

    std::unique_ptr<int> out;
    ASSERT_TRUE(queue.try_pop(out));
    ASSERT_NE(out, nullptr);
    EXPECT_EQ(*out, 1);
    ASSERT_TRUE(queue.try_push(std::move(input)));
    EXPECT_EQ(input, nullptr);
    ASSERT_TRUE(queue.try_pop(out));
    EXPECT_EQ(out.get(), address);
    EXPECT_FALSE(queue.try_pop(out));
    EXPECT_EQ(out.get(), address);
}

struct ThrowingCopy {
    int value;
    bool fail;

    explicit ThrowingCopy(int value, bool fail = false) noexcept : value(value), fail(fail) {}

    ThrowingCopy(const ThrowingCopy& other) : ThrowingCopy(other.value, other.fail) {
        if (fail) {
            throw std::runtime_error("copy failed");
        }
    }

    ThrowingCopy& operator=(ThrowingCopy&&) noexcept = default;
};

TEST(MutexRingBufferTest, ThrowingConstructionLeavesTailAndUnlocksMutex) {
    MutexRingBuffer<ThrowingCopy, 2> queue;
    const ThrowingCopy first(1);
    const ThrowingCopy bad(2, true);
    const ThrowingCopy last(3);
    ASSERT_TRUE(queue.try_push(first));
    EXPECT_THROW(queue.try_push(bad), std::runtime_error);
    // This snapshot and the next push must both be able to reacquire the mutex.
    EXPECT_EQ(queue.size_approx(), 1U);
    ASSERT_TRUE(queue.try_push(last));
    ThrowingCopy out(0);
    ASSERT_TRUE(queue.try_pop(out));
    EXPECT_EQ(out.value, 1);
    ASSERT_TRUE(queue.try_pop(out));
    EXPECT_EQ(out.value, 3);
    EXPECT_TRUE(queue.empty());
}

struct alignas(128) AlignedValue {
    explicit AlignedValue(int value) noexcept : value(value) {}
    AlignedValue(const AlignedValue&) = default;

    AlignedValue& operator=(AlignedValue&& other) noexcept {
        value = other.value;
        source_aligned = reinterpret_cast<std::uintptr_t>(&other) % alignof(AlignedValue) == 0;
        return *this;
    }

    int value;
    bool source_aligned = false;
};

TEST(MutexRingBufferTest, AlignsEachSlotForOverAlignedValues) {
    static_assert(alignof(MutexRingBuffer<AlignedValue, 4>) >= alignof(AlignedValue));
    MutexRingBuffer<AlignedValue, 4> queue;
    for (int value = 0; value < 4; ++value) {
        ASSERT_TRUE(queue.try_push(AlignedValue(value)));
    }
    AlignedValue out(-1);
    for (int expected = 0; expected < 4; ++expected) {
        ASSERT_TRUE(queue.try_pop(out));
        EXPECT_EQ(out.value, expected);
        EXPECT_TRUE(out.source_aligned);
    }
}

constexpr auto kInitialOutput = std::numeric_limits<Sequence>::max();
enum class StartOrder { together, producer_first, consumer_first };

template <typename T, std::size_t Capacity, typename MakeValue, typename Matches>
void stress_transfer(Sequence count, MakeValue make_value, Matches matches,
                     StartOrder order = StartOrder::together, bool observe = false) {
    MutexRingBuffer<T, Capacity> queue;
    const auto deadline = Clock::now() + std::chrono::seconds(90);
    std::atomic<bool> start{false};
    std::atomic<bool> first_retry{false};
    std::atomic<bool> cancelled{false};
    std::atomic<unsigned> finished{0};

    // Each worker owns its results. The test thread reads them after joining.
    Sequence sent = 0;
    Sequence received = 0;
    std::size_t full_retries = 0;
    std::size_t empty_retries = 0;
    bool values_match = true;
    bool failed_pops_preserved_output = true;
    std::exception_ptr producer_error;
    std::exception_ptr consumer_error;

    const auto should_stop = [&] {
        // Cancellation carries no data. The deadline also bounds stale reads.
        if (cancelled.load(std::memory_order_relaxed)) {
            return true;
        }
        if (Clock::now() < deadline) {
            return false;
        }
        cancelled.store(true, std::memory_order_relaxed);
        return true;
    };

    const auto wait_for_retry = [&] {
        // This gate controls who gets the first attempt without publishing
        // any element writes to the other worker.
        while (!first_retry.load(std::memory_order_relaxed)) {
            if (should_stop()) {
                return false;
            }
            std::this_thread::yield();
        }
        return true;
    };

    const auto run_worker = [&](auto work, std::exception_ptr& error) {
        try {
            // Acquire the shared start signal before either worker begins.
            while (!start.load(std::memory_order_acquire)) {
                if (should_stop()) {
                    return;
                }
                std::this_thread::yield();
            }
            work();
        } catch (...) {
            error = std::current_exception();
            // The join, rather than cancellation, publishes the exception.
            cancelled.store(true, std::memory_order_relaxed);
        }
        // The observer only needs a completion count. Results use join.
        finished.fetch_add(1, std::memory_order_relaxed);
    };

    const auto produce = [&] {
        if (order == StartOrder::consumer_first && !wait_for_retry()) {
            return;
        }
        for (; sent < count; ++sent) {
            auto value = make_value(sent);
            while (!queue.try_push(std::move(value))) {
                ++full_retries;
                if (order == StartOrder::producer_first && full_retries == 1) {
                    // Open the startup gate after a full push has been observed.
                    first_retry.store(true, std::memory_order_relaxed);
                }
                if (should_stop()) {
                    return;
                }
            }
        }
    };

    const auto consume = [&] {
        if (order == StartOrder::producer_first && !wait_for_retry()) {
            return;
        }
        auto out = make_value(kInitialOutput);
        for (; received < count; ++received) {
            while (!queue.try_pop(out)) {
                ++empty_retries;
                if (order == StartOrder::consumer_first) {
                    const auto previous = received == 0 ? kInitialOutput : received - 1;
                    failed_pops_preserved_output &= matches(out, previous);
                    if (empty_retries == 1) {
                        // Open the startup gate after checking the untouched output.
                        first_retry.store(true, std::memory_order_relaxed);
                    }
                }
                if (should_stop()) {
                    return;
                }
            }
            values_match &= matches(out, received);
        }
    };

    std::thread producer([&] { run_worker(produce, producer_error); });
    std::thread consumer;
    try {
        consumer = std::thread([&] { run_worker(consume, consumer_error); });
    } catch (...) {
        // Wake or cancel the existing worker before propagating launch failure.
        cancelled.store(true, std::memory_order_relaxed);
        producer.join();
        throw;
    }

    // Release both workers together after both threads have been created.
    start.store(true, std::memory_order_release);
    std::size_t snapshots = 0;
    std::size_t empty_estimates = 0;
    bool estimates_in_range = true;
    std::exception_ptr observer_error;
    try {
        if (observe) {
            // Completion is independent of the queue's observers.
            while (finished.load(std::memory_order_relaxed) != 2 && !should_stop()) {
                estimates_in_range &= queue.size_approx() <= Capacity;
                empty_estimates += queue.empty();
                ++snapshots;
                std::this_thread::yield();
            }
        }
    } catch (...) {
        observer_error = std::current_exception();
        // Cancel retries if an observer fails. The flag carries no data.
        cancelled.store(true, std::memory_order_relaxed);
    }

    producer.join();
    consumer.join();
    std::cout << "capacity=" << Capacity << " sent=" << sent << " received=" << received
              << " sequence_and_payload_valid=" << values_match
              << " full_retries=" << full_retries << " empty_retries=" << empty_retries
              << " failed_pops_preserved_output=" << failed_pops_preserved_output
              << " observer_snapshots=" << snapshots << " empty_estimates=" << empty_estimates
              << " estimates_in_range=" << estimates_in_range << '\n';

    if (observer_error) {
        std::rethrow_exception(observer_error);
    }
    if (producer_error) {
        std::rethrow_exception(producer_error);
    }
    if (consumer_error) {
        std::rethrow_exception(consumer_error);
    }
    // Joins make worker writes visible. This flag only records cancellation.
    EXPECT_FALSE(cancelled.load(std::memory_order_relaxed));
    EXPECT_EQ(sent, count);
    EXPECT_EQ(received, count);
    EXPECT_TRUE(values_match);
    EXPECT_TRUE(queue.empty());
    EXPECT_TRUE(estimates_in_range);
    if (observe) {
        EXPECT_GT(snapshots, 0U);
    }
    if (order == StartOrder::producer_first) {
        EXPECT_GT(full_retries, 0U);
    }
    if (order == StartOrder::consumer_first) {
        EXPECT_GT(empty_retries, 0U);
        EXPECT_TRUE(failed_pops_preserved_output);
    }
}

template <std::size_t Capacity>
void stress_integers(Sequence count, StartOrder order = StartOrder::together,
                     bool observe = false) {
    stress_transfer<Sequence, Capacity>(
        count, [](Sequence value) { return value; },
        [](Sequence value, Sequence expected) { return value == expected; }, order, observe);
}

TEST(MutexRingBufferStressTest, TransfersTenMillionIntegers) {
    stress_integers<1024>(10'000'000);
}

TEST(MutexRingBufferStressTest, ReusesSingleSlot) {
    stress_integers<1>(100'000);
}

TEST(MutexRingBufferStressTest, ProducerLeadForcesFullQueue) {
    stress_integers<8>(100'000, StartOrder::producer_first);
}

TEST(MutexRingBufferStressTest, ConsumerLeadForcesEmptyQueue) {
    stress_integers<8>(100'000, StartOrder::consumer_first);
}

struct Payload {
    Sequence sequence;
    Sequence complement;
    std::array<Sequence, 8> words;
};

Payload make_payload(Sequence sequence) {
    Payload result{sequence, ~sequence, {}};
    for (std::size_t index = 0; index < result.words.size(); ++index) {
        result.words[index] = (sequence * 0x9e3779b97f4a7c15ULL) ^ (Sequence{1} << index);
    }
    return result;
}

TEST(MutexRingBufferStressTest, PublishesEveryPayloadField) {
    stress_transfer<Payload, 64>(
        250'000, make_payload, [](const Payload& value, Sequence expected) {
            const auto reference = make_payload(expected);
            return value.sequence == reference.sequence &&
                   value.complement == reference.complement && value.words == reference.words;
        });
}

struct LifetimeCounts {
    std::atomic<Sequence> constructed{0};
    std::atomic<Sequence> destroyed{0};

    void verify(Sequence expected) const {
        // All worker operations happen before verification through join.
        const auto constructions = constructed.load(std::memory_order_relaxed);
        const auto destructions = destroyed.load(std::memory_order_relaxed);
        std::cout << "constructed=" << constructions << " destroyed=" << destructions << '\n';
        EXPECT_EQ(constructions, expected);
        EXPECT_EQ(destructions, expected);
    }
};

struct Tracked {
    LifetimeCounts& counts;
    Sequence sequence;

    Tracked(LifetimeCounts& counts, Sequence sequence) noexcept
        : counts(counts), sequence(sequence) {
        // Counters record events only and never publish object state.
        counts.constructed.fetch_add(1, std::memory_order_relaxed);
    }

    Tracked(Tracked&& other) noexcept : Tracked(other.counts, other.sequence) {}

    Tracked& operator=(Tracked&& other) noexcept {
        sequence = other.sequence;
        return *this;
    }

    ~Tracked() noexcept {
        // The test reads the totals after join. No ordering is needed here.
        counts.destroyed.fetch_add(1, std::memory_order_relaxed);
    }
};

TEST(MutexRingBufferStressTest, TransfersMoveOnlyOwnership) {
    constexpr Sequence count = 100'000;
    LifetimeCounts counts;
    stress_transfer<std::unique_ptr<Tracked>, 64>(
        count, [&](Sequence sequence) { return std::make_unique<Tracked>(counts, sequence); },
        [](const std::unique_ptr<Tracked>& value, Sequence expected) {
            return value && value->sequence == expected;
        });
    // One pointee per produced value plus the consumer's initial output.
    counts.verify(count + 1);
}

TEST(MutexRingBufferStressTest, BalancesNonTrivialObjectLifetimes) {
    constexpr Sequence count = 100'000;
    LifetimeCounts counts;
    stress_transfer<Tracked, 64>(
        count, [&](Sequence sequence) { return Tracked(counts, sequence); },
        [](const Tracked& value, Sequence expected) { return value.sequence == expected; });
    // One local and one slot construction per push, plus the consumer output.
    counts.verify(2 * count + 1);
}

TEST(MutexRingBufferStressTest, ObservesQueueDuringTransfer) {
    stress_integers<64>(250'000, StartOrder::together, true);
}

TEST(MutexRingBufferTest, DestroysUnconsumedNonDefaultConstructibleElements) {
    static_assert(!std::is_default_constructible_v<Tracked>);
    LifetimeCounts counts;
    {
        MutexRingBuffer<Tracked, 2> queue;
        ASSERT_TRUE(queue.try_push(Tracked(counts, 1)));
        ASSERT_TRUE(queue.try_push(Tracked(counts, 2)));
        // Single-threaded here. Only the two producer temporaries are gone.
        EXPECT_EQ(counts.destroyed.load(std::memory_order_relaxed), 2U);
        EXPECT_EQ(queue.size_approx(), 2U);
    }
    counts.verify(4);
}

}  // namespace
