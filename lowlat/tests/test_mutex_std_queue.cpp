#include "mutex_std_queue.hpp"

#include <gtest/gtest.h>

#include <atomic>
#include <chrono>
#include <cstdint>
#include <future>
#include <memory>
#include <stdexcept>
#include <thread>

namespace {

using lowlat::benchmark_support::MutexStdQueue;

TEST(MutexStdQueueTest, UsesEverySlotAndPreservesFifoAcrossRefills) {
    MutexStdQueue<int, 3> queue;
    int out = -1;
    EXPECT_TRUE(queue.empty());
    EXPECT_FALSE(queue.try_pop(out));
    EXPECT_EQ(out, -1);
    for (int round = 0; round < 100; ++round) {
        const int first = round * 4;
        for (int i = 0; i < 3; ++i) {
            const int value = first + i;
            ASSERT_TRUE(queue.try_push(value));
        }
        EXPECT_FALSE(queue.try_push(first + 3));
        ASSERT_TRUE(queue.try_pop(out));
        EXPECT_EQ(out, first);
        ASSERT_TRUE(queue.try_push(first + 3));
        for (int i = 1; i <= 3; ++i) {
            ASSERT_TRUE(queue.try_pop(out));
            EXPECT_EQ(out, first + i);
        }
        EXPECT_TRUE(queue.empty());
        EXPECT_FALSE(queue.try_pop(out));
        EXPECT_EQ(out, first + 3);
    }
}

TEST(MutexStdQueueTest, CapacityOnePreservesMoveOnlyArgumentsOnRejection) {
    MutexStdQueue<std::unique_ptr<int>, 1> queue;
    auto accepted = std::make_unique<int>(1);
    auto rejected = std::make_unique<int>(2);
    ASSERT_TRUE(queue.try_push(std::move(accepted)));
    EXPECT_FALSE(accepted);
    EXPECT_FALSE(queue.try_push(std::move(rejected)));
    ASSERT_TRUE(rejected);
    EXPECT_EQ(*rejected, 2);
    ASSERT_TRUE(queue.try_pop(accepted));
    ASSERT_TRUE(accepted);
    EXPECT_EQ(*accepted, 1);
    EXPECT_FALSE(queue.try_pop(accepted));
    EXPECT_EQ(*accepted, 1);
    ASSERT_TRUE(queue.try_push(std::move(rejected)));
    ASSERT_TRUE(queue.try_pop(accepted));
    ASSERT_TRUE(accepted);
    EXPECT_EQ(*accepted, 2);
}

struct Payload {
    explicit Payload(unsigned& live) noexcept : live(live) { ++live; }
    Payload(const Payload& other) : live(other.live) {
        if (other.throw_on_copy) {
            throw std::runtime_error("test copy failure");
        }
        ++live;
    }
    Payload& operator=(Payload&& other) noexcept {
        value = other.value;
        return *this;
    }
    ~Payload() { --live; }

    unsigned& live;
    int value = 17;
    bool throw_on_copy = false;
};

TEST(MutexStdQueueTest, ReleasesElementsAndRecoversFromThrowingCopy) {
    unsigned live = 0;
    {
        Payload argument(live);
        Payload out(live);
        {
            MutexStdQueue<Payload, 2> queue;
            ASSERT_TRUE(queue.try_push(argument));
            EXPECT_EQ(live, 3U);
            argument.throw_on_copy = true;
            EXPECT_THROW(queue.try_push(argument), std::runtime_error);
            EXPECT_EQ(live, 3U);
            ASSERT_TRUE(queue.try_pop(out));
            EXPECT_EQ(out.value, 17);
            EXPECT_TRUE(queue.empty());
            EXPECT_EQ(live, 2U);
            argument.throw_on_copy = false;
            ASSERT_TRUE(queue.try_push(argument));
            EXPECT_EQ(live, 3U);
        }
        EXPECT_EQ(live, 2U);
    }
    EXPECT_EQ(live, 0U);
}

TEST(MutexStdQueueStressTest, TransfersOneMillionOrderedElements) {
    using Clock = std::chrono::steady_clock;
    constexpr std::uint64_t count = 1'000'000;
    MutexStdQueue<std::uint64_t, 1024> queue;
    const auto deadline = Clock::now() + std::chrono::seconds(45);
    std::atomic<bool> cancelled{false};
    const auto stop_waiting = [&] {
        std::this_thread::yield();
        return cancelled.load(std::memory_order_relaxed) || Clock::now() >= deadline;
    };
    std::uint64_t sent = 0;
    auto producer = std::async(std::launch::async, [&] {
        try {
            for (; sent < count; ++sent) {
                while (!queue.try_push(sent)) {
                    if (stop_waiting()) {
                        return;
                    }
                }
            }
        } catch (...) {
            cancelled.store(true, std::memory_order_relaxed);
            throw;
        }
    });
    std::uint64_t received = 0;
    bool valid = true;
    for (; received < count && valid;) {
        std::uint64_t value = 0;
        if (queue.try_pop(value)) {
            valid = value == received++;
        } else if (stop_waiting()) {
            break;
        }
    }
    cancelled.store(true, std::memory_order_relaxed);
    producer.get();
    EXPECT_EQ(sent, count);
    EXPECT_EQ(received, count);
    EXPECT_TRUE(valid);
    EXPECT_TRUE(queue.empty());
}

}  // namespace
