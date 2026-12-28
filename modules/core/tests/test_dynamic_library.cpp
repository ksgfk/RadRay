#include <initializer_list>

#include <gtest/gtest.h>

#include <radray/dynamic_library.h>

namespace radray {
namespace {

TEST(DynamicLibraryTest, PosixBareNamesResolveWithOrWithoutLibPrefixAndSuffix) {
    for (const char* name : {"radray_dynamic_library_fixture", "libradray_dynamic_library_fixture", RADRAY_DYNAMIC_LIBRARY_FIXTURE_NAME}) {
        SCOPED_TRACE(name);
        DynamicLibrary library{name};
        ASSERT_TRUE(library.IsValid());
        EXPECT_EQ(library.GetSymbol("missing_dynamic_library_symbol"), nullptr);
        const auto probe = library.GetFunction<int (*)()>("RadrayDynamicLibraryProbe");
        ASSERT_NE(probe, nullptr);
        EXPECT_EQ(probe(), 42);
    }
}

}  // namespace
}  // namespace radray
