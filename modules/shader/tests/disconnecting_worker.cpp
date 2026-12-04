#include <array>
#include <cstdint>
#include <cstdio>
#ifdef _WIN32
#include <fcntl.h>
#include <io.h>
#endif

int main() {
#ifdef _WIN32
    _setmode(_fileno(stdin), _O_BINARY);
    _setmode(_fileno(stdout), _O_BINARY);
#endif
    std::array<uint32_t, 2> header{};
    if (std::fread(header.data(), sizeof(header), 1, stdin) != 1) return 1;
    const std::array<uint32_t, 10> reply{1, 32, 6, 10, 1, 10, 1, 2, 3, 4};
    if (std::fwrite(reply.data(), sizeof(reply), 1, stdout) != 1 || std::fflush(stdout)) return 1;
    // Terminate after the parent starts its next exchange.
    return std::fread(header.data(), sizeof(header), 1, stdin) == 1 ? 0 : 1;
}
