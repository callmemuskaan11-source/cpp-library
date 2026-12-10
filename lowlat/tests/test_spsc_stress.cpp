#include <lowlat/spsc_ring_buffer.hpp>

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
#include <string>
#include <thread>
#include <utility>

namespace {

using Sequence = std::uint64_t;
using Clock = std::chrono::steady_clock;
constexpr auto kInitialOutput = std::numeric_limits<Sequence>::max();

enum class StartOrder { together, producer_first, consumer_first };

template <template <typename, std::size_t> class Implementation>
struct QueueVersion {
    template <typename T, std::size_t Capacity>
    using Queue = Implementation<T, Capacity>;
};

using Baseline = QueueVersion<lowlat::SpscRingBuffer>;
using Padded = QueueVersion<lowlat::SpscRingBufferPadded>;
using Cached = QueueVersion<lowlat::SpscRingBufferCached>;
using QueueVersions = testing::Types<Baseline, Padded, Cached>;

template <typename Version>
class SpscStressTest : public testing::Test {};

struct QueueVersionNames {
    template <typename Version>
    static std::string GetName(int index) {
        return "V" + std::to_string(index + 1);
    }
};

TYPED_TEST_SUITE(SpscStressTest, QueueVersions, QueueVersionNames);

template <typename Version, typename T, std::size_t Capacity, typename MakeValue,
          typename Matches>
void stress_transfer(Sequence count, MakeValue make_value, Matches matches,
                     StartOrder order = StartOrder::together, bool observe = false) {
    typename Version::template Queue<T, Capacity> queue;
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
    if (observe) {
        // Completion is independent of the queue's approximate observers.
        while (finished.load(std::memory_order_relaxed) != 2 && !should_stop()) {
            estimates_in_range &= queue.size_approx() <= Capacity;
            empty_estimates += queue.empty();
            ++snapshots;
            std::this_thread::yield();
        }
    }

    producer.join();
    consumer.join();
    std::cout << "capacity=" << Capacity << " sent=" << sent << " received=" << received
              << " sequence_and_payload_valid=" << values_match
              << " full_retries=" << full_retries << " empty_retries=" << empty_retries
              << " failed_pops_preserved_output=" << failed_pops_preserved_output
              << " observer_snapshots=" << snapshots << " empty_estimates=" << empty_estimates
              << " estimates_in_range=" << estimates_in_range << '\n';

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

template <typename Version, std::size_t Capacity>
void stress_integers(Sequence count, StartOrder order = StartOrder::together,
                     bool observe = false) {
    stress_transfer<Version, Sequence, Capacity>(
        count, [](Sequence value) { return value; },
        [](Sequence value, Sequence expected) { return value == expected; }, order, observe);
}

TYPED_TEST(SpscStressTest, TransfersTenMillionIntegers) {
    stress_integers<TypeParam, 1024>(10'000'000);
}

TYPED_TEST(SpscStressTest, ReusesSingleSlot) {
    stress_integers<TypeParam, 1>(100'000);
}

TYPED_TEST(SpscStressTest, WrapsAtMultipleCapacities) {
    stress_integers<TypeParam, 2>(250'000);
    stress_integers<TypeParam, 8>(250'000);
    stress_integers<TypeParam, 64>(250'000);
    stress_integers<TypeParam, 4096>(250'000);
}

TYPED_TEST(SpscStressTest, ProducerLeadForcesFullQueue) {
    stress_integers<TypeParam, 8>(100'000, StartOrder::producer_first);
}

TYPED_TEST(SpscStressTest, ConsumerLeadForcesEmptyQueue) {
    stress_integers<TypeParam, 8>(100'000, StartOrder::consumer_first);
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

TYPED_TEST(SpscStressTest, PublishesEveryPayloadField) {
    stress_transfer<TypeParam, Payload, 64>(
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

TYPED_TEST(SpscStressTest, TransfersMoveOnlyOwnership) {
    constexpr Sequence count = 100'000;
    LifetimeCounts counts;
    stress_transfer<TypeParam, std::unique_ptr<Tracked>, 64>(
        count, [&](Sequence sequence) { return std::make_unique<Tracked>(counts, sequence); },
        [](const std::unique_ptr<Tracked>& value, Sequence expected) {
            return value && value->sequence == expected;
        });
    // One pointee per produced value plus the consumer's initial output.
    counts.verify(count + 1);
}

TYPED_TEST(SpscStressTest, BalancesNonTrivialObjectLifetimes) {
    constexpr Sequence count = 100'000;
    LifetimeCounts counts;
    stress_transfer<TypeParam, Tracked, 64>(
        count, [&](Sequence sequence) { return Tracked(counts, sequence); },
        [](const Tracked& value, Sequence expected) { return value.sequence == expected; });
    // One local and one slot construction per push, plus the consumer output.
    counts.verify(2 * count + 1);
}

TYPED_TEST(SpscStressTest, ObservesQueueDuringTransfer) {
    stress_integers<TypeParam, 64>(250'000, StartOrder::together, true);
}

TEST(SpscStressTest, ModelsUnsignedRolloverWithEightBitCounters) {
    using Counter = std::uint8_t;
    constexpr unsigned modulus = 256;
    for (unsigned capacity = 1; capacity < modulus; capacity *= 2) {
        for (unsigned logical_head = 0; logical_head < modulus; ++logical_head) {
            for (unsigned occupancy = 0; occupancy <= capacity; ++occupancy) {
                const unsigned logical_tail = logical_head + occupancy;
                const auto head = static_cast<Counter>(logical_head);
                const auto tail = static_cast<Counter>(logical_tail);
                // Eight-bit operands promote to int. Narrow the difference
                // explicitly to model subtraction modulo 256.
                const auto difference = static_cast<Counter>(tail - head);
                ASSERT_EQ(difference, occupancy);
                ASSERT_EQ(head == tail, occupancy == 0);
                ASSERT_EQ(difference == capacity, occupancy == capacity);
                ASSERT_EQ(head & (capacity - 1), logical_head % capacity);
                ASSERT_EQ(tail & (capacity - 1), logical_tail % capacity);
            }
        }
    }
}

TEST(SpscStressTest, ModelsCachedBoundariesAcrossEightBitRollover) {
    using Counter = std::uint8_t;
    constexpr unsigned modulus = 256;
    for (unsigned capacity = 1; capacity < modulus; capacity *= 2) {
        // Start at a full counter epoch so cached heads can lag behind wrap.
        for (unsigned head = modulus; head < 2 * modulus; ++head) {
            for (unsigned live = 0; live <= capacity; ++live) {
                const unsigned tail = head + live;
                // The producer can advance at most capacity past its last
                // observed head. The consumer can advance at most to its
                // last observed tail.
                for (unsigned lag = 0; lag <= capacity - live; ++lag) {
                    const unsigned cached_head = head - lag;
                    const auto used = static_cast<Counter>(
                        static_cast<Counter>(tail) - static_cast<Counter>(cached_head));
                    ASSERT_EQ(used, live + lag);
                    ASSERT_TRUE(used == capacity || live < capacity);
                }
                for (unsigned seen = 0; seen <= live; ++seen) {
                    const unsigned cached_tail = head + seen;
                    const bool appears_empty =
                        static_cast<Counter>(head) == static_cast<Counter>(cached_tail);
                    ASSERT_EQ(appears_empty, seen == 0);
                    ASSERT_TRUE(appears_empty || live > 0);
                }
            }
        }
    }
}

}  // namespace
