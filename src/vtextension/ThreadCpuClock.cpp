// SPDX-License-Identifier: Apache-2.0
#include <vtextension/ThreadCpuClock.hpp>

#include <chrono>
#include <cstdint>
#include <optional>
#include <ratio>

#ifdef _WIN32
    #include <windows.h>
#else
    #include <pthread.h>
#endif

#ifdef __APPLE__
    #include <array>
    #include <cstring>

    #include <mach/mach.h>
#elifndef _WIN32
    #include <ctime>
#endif

namespace vtextension
{

namespace
{
#ifdef _WIN32
    /// @return The 100-nanosecond intervals @p time holds.
    [[nodiscard]] std::uint64_t intervalsOf(FILETIME const& time) noexcept
    {
        return (std::uint64_t { time.dwHighDateTime } << 32U) | time.dwLowDateTime;
    }

    /// @return The CPU time, user and system, the thread @p handle names has consumed; nothing if it cannot
    /// be
    ///         read. @p handle needs THREAD_QUERY_LIMITED_INFORMATION.
    [[nodiscard]] std::optional<std::chrono::nanoseconds> cpuTimeOf(HANDLE handle) noexcept
    {
        auto creation = FILETIME {};
        auto exit = FILETIME {};
        auto kernel = FILETIME {};
        auto user = FILETIME {};
        if (::GetThreadTimes(handle, &creation, &exit, &kernel, &user) == 0)
            return std::nullopt;
        using Intervals = std::chrono::duration<std::uint64_t, std::ratio<1, 10'000'000>>;
        return std::chrono::duration_cast<std::chrono::nanoseconds>(
            Intervals { intervalsOf(kernel) + intervalsOf(user) });
    }

    /// A real handle on the calling thread, duplicated once and closed when the thread ends: what names the
    /// thread to a reading from another thread, which then opens and closes nothing per reading.
    class OwnThreadHandle
    {
      public:
        OwnThreadHandle() noexcept
        {
            if (::DuplicateHandle(::GetCurrentProcess(),
                                  ::GetCurrentThread(),
                                  ::GetCurrentProcess(),
                                  &_handle,
                                  THREAD_QUERY_LIMITED_INFORMATION,
                                  FALSE,
                                  0)
                == 0)
                _handle = nullptr;
        }

        OwnThreadHandle(OwnThreadHandle const&) = delete;
        OwnThreadHandle(OwnThreadHandle&&) = delete;
        OwnThreadHandle& operator=(OwnThreadHandle const&) = delete;
        OwnThreadHandle& operator=(OwnThreadHandle&&) = delete;

        ~OwnThreadHandle()
        {
            if (_handle != nullptr)
                ::CloseHandle(_handle);
        }

        /// @return The handle; null if it could not be duplicated.
        [[nodiscard]] HANDLE get() const noexcept { return _handle; }

      private:
        HANDLE _handle = nullptr;
    };

    /// Names a thread by a handle of its own, which the thread keeps open while it lives.
    class NativeThreadCpuClock final: public IThreadCpuClock
    {
      public:
        [[nodiscard]] std::optional<ThreadCpuId> currentThread() const noexcept override
        {
            thread_local auto const own = OwnThreadHandle {};
            if (own.get() == nullptr)
                return std::nullopt;
            return ThreadCpuId { .value = reinterpret_cast<std::uintptr_t>(own.get()) };
        }

        [[nodiscard]] std::optional<std::chrono::nanoseconds> consumed(
            ThreadCpuId thread) const noexcept override
        {
            return cpuTimeOf(reinterpret_cast<HANDLE>(static_cast<std::uintptr_t>(thread.value)));
        }

        [[nodiscard]] std::optional<std::chrono::nanoseconds> consumedByCurrentThread()
            const noexcept override
        {
            // The pseudo handle needs no access right, and no closing.
            return cpuTimeOf(::GetCurrentThread());
        }
    };
#elifdef __APPLE__
    /// Names a thread by its Mach port, which needs no release while the thread lives.
    class NativeThreadCpuClock final: public IThreadCpuClock
    {
      public:
        [[nodiscard]] std::optional<ThreadCpuId> currentThread() const noexcept override
        {
            return ThreadCpuId { .value = ::pthread_mach_thread_np(::pthread_self()) };
        }

        [[nodiscard]] std::optional<std::chrono::nanoseconds> consumed(
            ThreadCpuId thread) const noexcept override
        {
            // thread_info() fills an integer_t buffer; the record is copied out of it, not cast onto it.
            auto buffer = std::array<integer_t, THREAD_BASIC_INFO_COUNT> {};
            auto count = mach_msg_type_number_t { THREAD_BASIC_INFO_COUNT };
            if (::thread_info(
                    static_cast<thread_act_t>(thread.value), THREAD_BASIC_INFO, buffer.data(), &count)
                != KERN_SUCCESS)
                return std::nullopt;
            auto info = thread_basic_info_data_t {};
            std::memcpy(&info, buffer.data(), sizeof(info));
            auto const timeOf = [](time_value_t const& time) {
                return std::chrono::seconds { time.seconds }
                       + std::chrono::microseconds { time.microseconds };
            };
            return std::chrono::duration_cast<std::chrono::nanoseconds>(timeOf(info.user_time)
                                                                        + timeOf(info.system_time));
        }

        [[nodiscard]] std::optional<std::chrono::nanoseconds> consumedByCurrentThread()
            const noexcept override
        {
            return consumed(ThreadCpuId { .value = ::pthread_mach_thread_np(::pthread_self()) });
        }
    };
#else
    /// Names a thread by its POSIX CPU-time clock.
    class NativeThreadCpuClock final: public IThreadCpuClock
    {
      public:
        [[nodiscard]] std::optional<ThreadCpuId> currentThread() const noexcept override
        {
            auto clock = clockid_t {};
            if (::pthread_getcpuclockid(::pthread_self(), &clock) != 0)
                return std::nullopt;
            return ThreadCpuId { .value = static_cast<std::uint64_t>(clock) };
        }

        [[nodiscard]] std::optional<std::chrono::nanoseconds> consumed(
            ThreadCpuId thread) const noexcept override
        {
            auto time = timespec {};
            if (::clock_gettime(static_cast<clockid_t>(thread.value), &time) != 0)
                return std::nullopt;
            return std::chrono::seconds { time.tv_sec } + std::chrono::nanoseconds { time.tv_nsec };
        }

        [[nodiscard]] std::optional<std::chrono::nanoseconds> consumedByCurrentThread()
            const noexcept override
        {
            auto time = timespec {};
            if (::clock_gettime(CLOCK_THREAD_CPUTIME_ID, &time) != 0)
                return std::nullopt;
            return std::chrono::seconds { time.tv_sec } + std::chrono::nanoseconds { time.tv_nsec };
        }
    };
#endif
} // namespace

IThreadCpuClock const& nativeThreadCpuClock() noexcept
{
    static auto const clock = NativeThreadCpuClock {};
    return clock;
}

} // namespace vtextension
