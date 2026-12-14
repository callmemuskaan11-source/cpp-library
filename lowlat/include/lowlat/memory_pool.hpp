#pragma once

#include <bitset>
#include <cassert>
#include <cstddef>
#include <memory>
#include <new>
#include <type_traits>
#include <utility>

namespace lowlat {

// Single-threaded pool. Constructors and destructors of T must not call
// back into the same pool, including during pool teardown. Element operations
// may allocate or block.
// Use consistent NDEBUG settings across translation units that instantiate
// the same pool template specialization.
template <typename T, std::size_t N>
class MemoryPool {
    static_assert(N > 0, "MemoryPool capacity must be greater than zero");
    static_assert(std::is_nothrow_destructible_v<T>, "Element destruction must be noexcept");

    union Slot {
        using Link = Slot*;

        Link next;
        T value;

        Slot() noexcept : next(nullptr) {}
        ~Slot() noexcept {}  // The pool destroys live values explicitly.

        template <typename... Args>
        T* construct(Args&&... args) noexcept(std::is_nothrow_constructible_v<T, Args&&...>) {
            auto* address = const_cast<void*>(
                static_cast<const volatile void*>(std::addressof(value)));
            return ::new (address) T(std::forward<Args>(args)...);
        }

        void link_to(Link successor) noexcept {
            ::new (static_cast<void*>(std::addressof(next))) Link(successor);
        }
    };

public:
    MemoryPool() noexcept {
        for (std::size_t i = 1; i < N; ++i) {
            slots_[i - 1].next = &slots_[i];
        }
    }

    MemoryPool(const MemoryPool&) = delete;
    MemoryPool& operator=(const MemoryPool&) = delete;
    MemoryPool(MemoryPool&&) = delete;
    MemoryPool& operator=(MemoryPool&&) = delete;

    ~MemoryPool() noexcept {
        for (std::size_t i = 0; i < N; ++i) {
            if (occupied_[i]) {
                slots_[i].value.~T();
            }
        }
    }

    // Exhaustion returns nullptr without starting construction.
    template <typename... Args>
    T* create(Args&&... args) noexcept(std::is_nothrow_constructible_v<T, Args&&...>) {
        if (free_head_ == nullptr) {
            return nullptr;
        }

        Slot* slot = free_head_;
        free_head_ = slot->next;
        --available_;

        T* value;
        if constexpr (std::is_nothrow_constructible_v<T, Args&&...>) {
            value = slot->construct(std::forward<Args>(args)...);
        } else {
            try {
                value = slot->construct(std::forward<Args>(args)...);
            } catch (...) {
                release(slot);
                throw;
            }
        }
        occupied_[slot - slots_] = true;
        return value;
    }

    // nullptr is a no-op. Any other pointer must denote a currently live
    // object returned by this pool. Foreign, stale, and already-destroyed
    // pointers violate this precondition, including in Release. Debug builds
    // assert on invalid slot addresses and valid slots that are currently
    // free. A reused address cannot identify an earlier object lifetime
    // through a raw pointer. That requires a generation-tagged handle.
    void destroy(T* ptr) noexcept {
        if (ptr == nullptr) {
            return;
        }

#ifndef NDEBUG
        const std::size_t index = debug_slot_index(ptr);
        assert(index < N && "MemoryPool::destroy: pointer is not a slot start in this pool");
        assert(occupied_[index] && "MemoryPool::destroy: slot is free (possible double free)");
        Slot* slot = &slots_[index];
#else
        // The precondition ensures ptr denotes a member of a slot in this
        // array. The union and member are pointer-interconvertible.
        auto* slot = const_cast<Slot*>(reinterpret_cast<const volatile Slot*>(ptr));
        const auto index = slot - slots_;
#endif
        slot->value.~T();
        occupied_[index] = false;
        release(slot);
    }

    std::size_t available() const noexcept {
        return available_;
    }

private:
#ifndef NDEBUG
    // Compare only addresses of union objects. No member lifetime inspection
    // or arithmetic on the candidate address is needed. Debug cost is O(N).
    std::size_t debug_slot_index(const volatile void* candidate) const noexcept {
        for (std::size_t i = 0; i < N; ++i) {
            if (candidate == static_cast<const volatile void*>(&slots_[i])) {
                return i;
            }
        }
        return N;
    }
#endif

    void release(Slot* slot) noexcept {
        slot->link_to(free_head_);
        free_head_ = slot;
        ++available_;
    }

    Slot slots_[N == 0 ? 1 : N];
    std::bitset<N> occupied_;
    Slot* free_head_ = slots_;
    std::size_t available_ = N;
};

}  // namespace lowlat
