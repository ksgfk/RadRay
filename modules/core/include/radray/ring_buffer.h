#pragma once

#include <algorithm>
#include <cstddef>
#include <limits>
#include <memory>
#include <span>
#include <utility>

#include <radray/logger.h>
#include <radray/nullable.h>
#include <radray/scope_guard.h>
#include <radray/types.h>

namespace radray {

// FIFO storage. Growth invalidates references. Removing elements retains capacity.
template <class T>
class RingBuffer {
public:
    RingBuffer() noexcept = default;
    RingBuffer(const RingBuffer&) = delete;
    RingBuffer& operator=(const RingBuffer&) = delete;
    RingBuffer(RingBuffer&& other) noexcept { Swap(other); }
    RingBuffer& operator=(RingBuffer&& other) noexcept {
        RingBuffer replacement{std::move(other)};
        Swap(replacement);
        return *this;
    }
    ~RingBuffer() noexcept {
        Clear();
        if (_capacity) allocator<T>{}.deallocate(_data.Get(), _capacity);
    }

    bool Empty() const noexcept { return _count == 0; }
    size_t Size() const noexcept { return _count; }
    size_t Capacity() const noexcept { return _capacity; }

    T& operator[](size_t index) noexcept {
        RADRAY_ASSERT(index < _count);
        return _data.Get()[Slot(index)];
    }
    const T& operator[](size_t index) const noexcept {
        RADRAY_ASSERT(index < _count);
        return _data.Get()[Slot(index)];
    }
    T& Front() noexcept { return (*this)[0]; }
    const T& Front() const noexcept { return (*this)[0]; }
    T& Back() noexcept { return (*this)[_count - 1]; }
    const T& Back() const noexcept { return (*this)[_count - 1]; }

    void PushBack(const T& value) { EmplaceBack(value); }
    void PushBack(T&& value) { EmplaceBack(std::move(value)); }

    template <class... Args>
    T& EmplaceBack(Args&&... args) {
        if (_count == _capacity) {
            constexpr size_t limit = std::numeric_limits<std::ptrdiff_t>::max() / sizeof(T);
            if (_capacity > limit / 2 || limit < 8) RADRAY_ABORT("RingBuffer capacity overflow");
            RingBuffer next;
            const size_t capacity = _capacity ? _capacity * 2 : 8;
            next._data = allocator<T>{}.allocate(capacity);
            next._capacity = capacity;
            // Arguments may refer to an element in this ring. Construct the tail first.
            auto* tail = std::construct_at(next._data.Get() + _count, std::forward<Args>(args)...);
            auto cleanup = MakeScopeGuard([tail]() noexcept { std::destroy_at(tail); });
            for (; next._count < _count; ++next._count) {
                std::construct_at(next._data.Get() + next._count, std::move_if_noexcept((*this)[next._count]));
            }
            cleanup.Dismiss();
            ++next._count;
            Swap(next);
        } else {
            std::construct_at(_data.Get() + Slot(_count), std::forward<Args>(args)...);
            ++_count;
        }
        return Back();
    }

    void PopFront() noexcept { PopFrontN(1); }
    void PopFrontN(size_t count) noexcept {
        RADRAY_ASSERT(count <= _count);
        for (size_t i = 0; i < count; ++i) std::destroy_at(_data.Get() + Slot(i));
        _count -= count;
        _head = _count ? Slot(count) : 0;
    }
    void Clear() noexcept { PopFrontN(_count); }

    template <class Fn>
    void ForEachSpan(Fn&& fn) const {
        if (Empty()) return;
        const size_t first = std::min(_count, _capacity - _head);
        fn(std::span<const T>{_data.Get() + _head, first});
        if (_count > first) fn(std::span<const T>{_data.Get(), _count - first});
    }

private:
    size_t Slot(size_t index) const noexcept { return (_head + index) & (_capacity - 1); }
    void Swap(RingBuffer& other) noexcept {
        std::swap(_data, other._data);
        std::swap(_capacity, other._capacity);
        std::swap(_head, other._head);
        std::swap(_count, other._count);
    }

    Nullable<T*> _data{nullptr};
    size_t _capacity{};
    size_t _head{};
    size_t _count{};
};

}  // namespace radray
