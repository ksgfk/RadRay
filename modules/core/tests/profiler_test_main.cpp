#include <gtest/gtest.h>
#include <radray/profiler.h>

int main(int argc, char** argv) {
    radray::ScopedProfiler profiler;
    testing::InitGoogleTest(&argc, argv);
    return RUN_ALL_TESTS();
}
