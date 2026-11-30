// SPDX-License-Identifier: Apache-2.0
//
// extension_host_code_probe: makes code at run time as a compiling engine does -- maps memory writable,
// writes one instruction (a return) into it, turns it read-and-execute, and calls it -- and says how that
// went, with the code-signing flags the process runs under where the system has them (macOS). The macOS job
// signs it as the extension host is signed, with its entitlement and without, to learn what the hardened
// runtime does with such code there. Never installed.
//
// Its standard output, one `key=value` line each:
//   code-signing=<hex flags>|unknown   what csops() says of this process (macOS); unknown elsewhere
//   made-code-executable=ok            the code was made executable, and is about to run
//   made-code=ok|refused:<errno>       whether the made code ran, or which step the system refused
//   made-code=unsupported              on an architecture whose return instruction it does not know; it
//                                      then exits with UnsupportedExit, which its ctest reads as skipped
// A process the system kills as it runs the code says nothing more; its exit status tells.
#include <sys/mman.h>
#include <sys/types.h>

#include <array>
#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <print>
#include <span>

#include <unistd.h>

#ifdef __APPLE__
    #include <libkern/OSCacheControl.h>

extern "C"
{
    /// libsystem's code-signing query; `CS_OPS_STATUS` (0) writes the process's flags (`CS_RUNTIME`
    /// 0x10000, `CS_ENFORCEMENT` 0x1000, `CS_KILL` 0x200, `CS_HARD` 0x100, `CS_ADHOC` 0x2, ...).
    int csops(pid_t pid, unsigned int ops, void* userAddress, std::size_t userSize);
}
#endif

namespace
{

/// The exit status of a probe that knows no return instruction for this architecture: CTest's skip
/// (SKIP_RETURN_CODE in the CMakeLists.txt beside).
constexpr auto UnsupportedExit = 77;

/// The instruction made: a return, in this architecture's encoding; none where it knows none.
#ifdef __aarch64__
constexpr auto ReturnInstruction = std::array<uint8_t, 4> { 0xc0, 0x03, 0x5f, 0xd6 }; // ret
#elifdef __x86_64__
constexpr auto ReturnInstruction = std::array<uint8_t, 1> { 0xc3 }; // ret
#else
constexpr auto ReturnInstruction = std::array<uint8_t, 0> {};
#endif

/// Prints what the system says of this process's code signing.
void reportCodeSigning()
{
#ifdef __APPLE__
    auto flags = uint32_t { 0 };
    if (::csops(::getpid(), 0, &flags, sizeof(flags)) == 0)
    {
        std::println("code-signing={:#010x}", flags);
        return;
    }
#endif
    std::println("code-signing=unknown");
}

/// Makes the instruction cache see what was written to @p code, before it turns executable, as the
/// compiling engine does.
void clearInstructionCache(std::span<uint8_t> code) noexcept
{
#ifdef __APPLE__
    ::sys_icache_invalidate(code.data(), code.size());
#else
    __builtin___clear_cache(reinterpret_cast<char*>(code.data()),
                            reinterpret_cast<char*>(code.data() + code.size()));
#endif
}

/// @return 0 once the made code ran; the errno of the step the system refused otherwise.
[[nodiscard]] int runMadeCode()
{
    auto const pageBytes = static_cast<std::size_t>(::sysconf(_SC_PAGESIZE));
    auto* const mapped =
        ::mmap(nullptr, pageBytes, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (mapped == MAP_FAILED)
        return errno;
    auto const page = std::span { static_cast<uint8_t*>(mapped), pageBytes };
    std::memcpy(page.data(), ReturnInstruction.data(), ReturnInstruction.size());
    clearInstructionCache(page.first(ReturnInstruction.size()));
    if (::mprotect(mapped, pageBytes, PROT_READ | PROT_EXEC) != 0)
    {
        auto const error = errno;
        ::munmap(mapped, pageBytes);
        return error;
    }
    // Said before it runs: a kill at the first instruction leaves this line, and no answer, behind.
    std::println("made-code-executable=ok");
    std::fflush(stdout);
    reinterpret_cast<void (*)()>(mapped)();
    ::munmap(mapped, pageBytes);
    return 0;
}

} // namespace

int main()
{
    reportCodeSigning();
    // Out before anything runs: a kill keeps the flags line.
    std::fflush(stdout);
    if constexpr (ReturnInstruction.empty())
    {
        std::println("made-code=unsupported");
        return UnsupportedExit;
    }
    auto const refused = runMadeCode();
    if (refused == 0)
        std::println("made-code=ok");
    else
        std::println("made-code=refused:{}", refused);
    return refused == 0 ? 0 : 3;
}
