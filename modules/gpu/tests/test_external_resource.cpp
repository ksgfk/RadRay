#include <radray/gpu/external_resource.h>

#include <radray/platform.h>

#include <gtest/gtest.h>

namespace radray::gpu {

TEST(GpuContract, ExternalSystemHandleTagsDistinguishEmptyFromFdZero) {
    const BorrowedExternalHandle empty;
    EXPECT_EQ(empty.Kind, ExternalSystemHandleKind::None);
    EXPECT_EQ(empty.Value, 0u);
    EXPECT_FALSE(empty.IsValid());
    EXPECT_FALSE(BorrowedExternalHandle::Win32(nullptr).IsValid());
    EXPECT_FALSE(BorrowedExternalHandle::Fd(-1).IsValid());
    const auto fd = BorrowedExternalHandle::Fd(0);
    EXPECT_EQ(fd.Kind, ExternalSystemHandleKind::PosixFd);
    EXPECT_EQ(fd.Value, 0u);
    EXPECT_TRUE(fd.IsValid());
}

}  // namespace radray::gpu

#if defined(RADRAY_PLATFORM_WINDOWS)
#include <radray/platform/win32_headers.h>
#endif

#if defined(RADRAY_PLATFORM_WINDOWS)
namespace radray::gpu {
TEST(GpuContract, ExternalHandleTransfersOwnershipAndDuplicatesIndependently) {
    HANDLE event = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    ASSERT_NE(event, nullptr);
    OwnedExternalHandle original{BorrowedExternalHandle::Win32(event)};
    auto result = original.Duplicate();
    auto* duplicate = std::get_if<OwnedExternalHandle>(&result);
    ASSERT_NE(duplicate, nullptr);

    OwnedExternalHandle moved{std::move(original)};
    EXPECT_FALSE(original.IsValid());
    EXPECT_EQ(moved.Borrow().Value, reinterpret_cast<uintptr_t>(event));
    OwnedExternalHandle owner;
    owner = std::move(moved);
    EXPECT_FALSE(moved.IsValid());
    owner.Reset();
    EXPECT_FALSE(owner.IsValid());

    DWORD flags{};
    EXPECT_FALSE(GetHandleInformation(event, &flags));
    EXPECT_TRUE(GetHandleInformation(reinterpret_cast<HANDLE>(duplicate->Borrow().Value), &flags));
}
}  // namespace radray::gpu
#endif

#ifdef RADRAY_PLATFORM_LINUX
#include <cerrno>
#include <fcntl.h>
#include <unistd.h>
namespace radray::gpu {
TEST(GpuContract, PosixFileDescriptorZeroIsValid) {
    ASSERT_EXIT({
        close(STDIN_FILENO);
        int fd = open("/dev/null", O_RDONLY | O_CLOEXEC);
        if (fd != STDIN_FILENO) _exit(1);
        OwnedExternalHandle handle{BorrowedExternalHandle::Fd(fd)};
        auto copy = handle.Duplicate();
        if (!handle.IsValid() || !std::holds_alternative<OwnedExternalHandle>(copy)) _exit(2);
        handle.Reset();
        _exit(fcntl(fd, F_GETFD) == -1 && errno == EBADF ? 0 : 3); }, ::testing::ExitedWithCode(0), "");
}
TEST(GpuContract, PosixHandleOwnsAndDuplicatesFileDescriptors) {
    const int fd = open("/dev/null", O_RDONLY | O_CLOEXEC);
    ASSERT_GE(fd, 0);
    OwnedExternalHandle owner{BorrowedExternalHandle::Fd(fd)};
    auto result = owner.Duplicate();
    auto* copy = std::get_if<OwnedExternalHandle>(&result);
    ASSERT_NE(copy, nullptr);
    OwnedExternalHandle moved{std::move(owner)};
    EXPECT_FALSE(owner.IsValid());
    moved.Reset();
    EXPECT_EQ(fcntl(fd, F_GETFD), -1);
    EXPECT_EQ(errno, EBADF);
    EXPECT_EQ(fcntl(static_cast<int>(copy->Borrow().Value), F_GETFD), FD_CLOEXEC);
}
}  // namespace radray::gpu
#endif
