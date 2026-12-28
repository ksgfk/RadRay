#include <radray/ring_buffer.h>

#include <gtest/gtest.h>

namespace radray {
namespace {

struct Entry {
    Entry(int& alive, int value) : Alive(alive), Value(value) { ++Alive; }
    Entry(Entry&& rhs) noexcept : Entry(rhs.Alive, rhs.Value) {}
    ~Entry() { --Alive; }

    int& Alive;
    int Value;
};

TEST(RingBufferTest, DestroysRemovedElementsAndGrowsAcrossWrap) {
    int alive = 0;
    {
        RingBuffer<Entry> ring;
        EXPECT_EQ(ring.Capacity(), 0u);
        for (int i = 0; i < 8; ++i) ring.EmplaceBack(alive, i);
        EXPECT_EQ(ring.Capacity(), 8u);
        ring.PopFront();
        EXPECT_EQ(alive, 7);
        ring.PopFrontN(4);
        EXPECT_EQ(alive, 3);
        for (int i = 8; i < 14; ++i) ring.PushBack(Entry{alive, i});
        EXPECT_EQ(ring.Capacity(), 16u);
        EXPECT_EQ(alive, 9);
        EXPECT_EQ(ring.Front().Value, 5);
        EXPECT_EQ(ring.Back().Value, 13);
        for (int i = 0; i < 9; ++i) EXPECT_EQ(ring[i].Value, i + 5);
        ring.Clear();
        EXPECT_EQ(alive, 0);
        EXPECT_TRUE(ring.Empty());
        EXPECT_EQ(ring.Capacity(), 16u);
        ring.EmplaceBack(alive, 42);
    }
    EXPECT_EQ(alive, 0);
}

TEST(RingBufferTest, VisitsPhysicalSpansInOrderAndHandlesAliasedPush) {
    RingBuffer<string> ring;
    ring.ForEachSpan([](std::span<const string>) { FAIL(); });
    for (int i = 0; i < 8; ++i) ring.EmplaceBack(1, static_cast<char>('a' + i));
    ring.PopFrontN(3);
    for (int i = 0; i < 3; ++i) ring.PushBack(ring[i]);
    vector<size_t> lengths;
    string sequence;
    std::as_const(ring).ForEachSpan([&](std::span<const string> span) {
        lengths.push_back(span.size());
        for (const auto& value : span) sequence += value;
    });
    EXPECT_EQ(lengths, (vector<size_t>{5, 3}));
    EXPECT_EQ(sequence, "defghdef");
    ring.PushBack(ring.Front());
    EXPECT_EQ(ring.Back(), "d");
    RingBuffer<string> moved{std::move(ring)};
    EXPECT_TRUE(ring.Empty());
    EXPECT_EQ(moved.Size(), 9u);
}

}  // namespace
}  // namespace radray
