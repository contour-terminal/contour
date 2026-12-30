// SPDX-License-Identifier: Apache-2.0
#include <crispy/ReadSelector.hpp>

#include <catch2/catch_test_macros.hpp>

#ifndef _WIN32
    #include <sys/resource.h>
    #include <sys/select.h>

    #include <algorithm>
    #include <array>
    #include <atomic>
    #include <chrono>
    #include <future>
    #include <iterator>
    #include <memory>
    #include <optional>
    #include <ranges>
    #include <thread>
    #include <tuple>
    #include <vector>

    #include <fcntl.h>
    #include <unistd.h>

using crispy::ReadSelector;
using namespace std::chrono_literals;

namespace
{

/// RAII pair of pipe file descriptors used to feed real, kernel-backed fds into a ReadSelector.
///
/// The read-end is what gets registered with the selector; writing to the write-end makes the
/// read-end readable, which is how the tests drive waitOne() deterministically.
struct PipeFds
{
    int reader = -1;
    int writer = -1;

    PipeFds()
    {
        std::array<int, 2> fds {};
        REQUIRE(::pipe(fds.data()) == 0);
        reader = fds[0];
        writer = fds[1];
    }

    PipeFds(PipeFds const&) = delete;
    PipeFds& operator=(PipeFds const&) = delete;
    PipeFds(PipeFds&&) = delete;
    PipeFds& operator=(PipeFds&&) = delete;

    ~PipeFds()
    {
        if (reader != -1)
            ::close(reader);
        if (writer != -1)
            ::close(writer);
    }

    /// Makes the read-end readable by writing a single byte to the write-end.
    void makeReadable() const { REQUIRE(::write(writer, "x", 1) == 1); }
};

} // namespace

TEST_CASE("ReadSelector.size_accounting")
{
    // Guards the _size bookkeeping that underflowed to 0 in the GUI-tab-close crash: wantRead must
    // grow the count and cancelRead must shrink it back, including all the way down to empty.
    auto const made = ReadSelector::create();
    REQUIRE(made);
    auto& selector = **made;
    auto a = PipeFds {};
    auto b = PipeFds {};

    REQUIRE(selector.size() == 0);

    selector.wantRead(a.reader);
    REQUIRE(selector.size() == 1);

    selector.wantRead(b.reader);
    REQUIRE(selector.size() == 2);

    selector.cancelRead(a.reader);
    REQUIRE(selector.size() == 1);

    selector.cancelRead(b.reader);
    REQUIRE(selector.size() == 0);
}

TEST_CASE("ReadSelector.wait_one_returns_ready_fd")
{
    // A readable fd is returned by waitOne(); this is the happy path the read loop relies on.
    auto const made = ReadSelector::create();
    REQUIRE(made);
    auto& selector = **made;
    auto a = PipeFds {};
    selector.wantRead(a.reader);
    a.makeReadable();

    auto const fd = selector.waitOne(1000ms);
    REQUIRE(fd.has_value());
    REQUIRE(*fd == a.reader);
}

TEST_CASE("ReadSelector.cancel_during_wait_wakes_via_wakeup")
{
    // Reproduces the close()-during-read() interleaving that crashed: a thread is blocked in
    // waitOne() on a selector whose fds are NOT readable, while another thread cancels one fd and
    // wakes the selector. The waiter must unblock (woken by the independent eventfd/break-pipe, not by
    // any registered fd becoming readable), the size accounting must end correct, and -- crucially --
    // the process must not abort.
    auto const made = ReadSelector::create();
    REQUIRE(made);
    auto& selector = **made;
    auto a = PipeFds {};
    auto b = PipeFds {};
    selector.wantRead(a.reader);
    selector.wantRead(b.reader);
    REQUIRE(selector.size() == 2);

    std::atomic<bool> waiterReturned { false };

    // The waiter blocks: neither pipe is readable, so only a wakeup() (or the timeout) can return it.
    auto waiter = std::thread([&] {
        std::ignore = selector.waitOne(5000ms);
        waiterReturned.store(true);
    });

    // Give the waiter a moment to actually enter the blocking epoll_wait/select before mutating.
    std::this_thread::sleep_for(100ms);

    selector.cancelRead(a.reader);
    selector.wakeup();

    waiter.join();

    REQUIRE(waiterReturned.load());
    REQUIRE(selector.size() == 1);

    // The selector is still usable afterwards: the surviving fd can still be waited on and returned.
    b.makeReadable();
    auto const fd = selector.waitOne(1000ms);
    REQUIRE(fd.has_value());
    REQUIRE(*fd == b.reader);
}

TEST_CASE("PosixReadSelector.cancel_read_lets_no_wait_poll_the_descriptor_on")
{
    // A wait polls the descriptor, which nothing makes readable, with no timeout: the cancelRead() of it
    // returns only once that poll() let go of it, so that the descriptor can be closed at once -- macOS can
    // keep the close() of a PTY master another thread polls waiting for good.
    auto const made = crispy::PosixReadSelector::create();
    REQUIRE(made);
    auto& selector = **made;
    auto a = PipeFds {};
    selector.wantRead(a.reader);
    auto waiting = std::async(std::launch::async, [&selector] { return selector.waitOne(std::nullopt); });
    // The wait has taken its snapshot: it polls the descriptor, or is about to.
    auto const deadline = std::chrono::steady_clock::now() + 5s;
    while (selector.pollGeneration() % 2 == 0 && std::chrono::steady_clock::now() < deadline)
        std::this_thread::yield();
    REQUIRE(selector.pollGeneration() % 2 == 1);

    auto cancelling = std::async(std::launch::async, [&selector, &a] { selector.cancelRead(a.reader); });
    auto const cancelled = cancelling.wait_for(5s) == std::future_status::ready;
    // What the cancel promises: once it returned, no wait polls the descriptor, which may now be closed.
    auto const polledAfterCancel = cancelled && selector.pollGeneration() % 2 == 1;
    auto const woken = waiting.wait_for(5s) == std::future_status::ready;
    if (!woken)
        selector.wakeup(); // so that the test ends, failed
    cancelling.get();
    CHECK(cancelled);
    CHECK_FALSE(polledAfterCancel);
    CHECK(woken);
    CHECK_FALSE(waiting.get().has_value()); // woken, with nothing to read
    CHECK(selector.size() == 0);
}

TEST_CASE("ReadSelector.is_wanted_tracks_registration")
{
    // isWanted() is the read-path's re-validation after waitOne() returned: it must report the CURRENT
    // registration so a concurrent cancelRead()/close() is detected and the caller does not ::read() a
    // fd that is no longer registered (and may have been closed/recycled). The old stale-handle guard it
    // replaced could never observe this.
    auto const made = ReadSelector::create();
    REQUIRE(made);
    auto& selector = **made;
    auto a = PipeFds {};
    auto b = PipeFds {};

    REQUIRE_FALSE(selector.isWanted(a.reader));

    selector.wantRead(a.reader);
    REQUIRE(selector.isWanted(a.reader));
    REQUIRE_FALSE(selector.isWanted(b.reader));

    selector.cancelRead(a.reader);
    REQUIRE_FALSE(selector.isWanted(a.reader));
}

TEST_CASE("ReadSelector.wait_on_empty_blocks_until_timeout")
{
    // The read loop calls waitOne() even when nothing is registered (master closed + fastpipe EOF). It
    // must BLOCK on the wakeup channel until the timeout instead of returning instantly: an instant
    // nullopt makes the caller's read loop busy-spin a CPU core on session teardown. A wakeup() must still
    // return it early so a concurrent close() is not delayed by the full timeout.
    auto const made = ReadSelector::create();
    REQUIRE(made);
    auto& selector = **made;
    REQUIRE(selector.size() == 0);

    // Empty selector, short timeout: waitOne() blocks for ~the timeout, then returns nullopt.
    auto const beforeTimeout = std::chrono::steady_clock::now();
    auto const timedOut = selector.waitOne(120ms);
    auto const elapsed = std::chrono::steady_clock::now() - beforeTimeout;
    REQUIRE_FALSE(timedOut.has_value());
    REQUIRE(elapsed >= 80ms); // did not spin-return; allow slack below the 120ms request

    // wakeup() returns a blocked wait early even on an empty selector (the teardown wake path).
    std::atomic<bool> returned { false };
    auto waiter = std::thread([&] {
        std::ignore = selector.waitOne(5000ms);
        returned.store(true);
    });
    std::this_thread::sleep_for(50ms);
    REQUIRE_FALSE(returned.load()); // still blocked, not spinning
    selector.wakeup();
    waiter.join();
    REQUIRE(returned.load());
}

TEST_CASE("PosixReadSelector.concurrent_cancel_during_wait_is_race_free")
{
    // Regression for the data race on PosixReadSelector::_fds: waitOne() iterates _fds (building the
    // fd_set) while a concurrent cancelRead() erases from the same vector. On Linux ReadSelector aliases
    // EpollReadSelector (kernel-synchronized), so this race can ONLY be exercised by naming the posix
    // type explicitly -- which is what makes it reachable in CI. The internal _fdsMutex must serialize the
    // two so no torn read / dangling fd / crash occurs, and the accounting must stay consistent. Repeated
    // many times to widen the interleaving window (and to give ThreadSanitizer, if enabled, a shot at the
    // race). Runs on every platform because PosixReadSelector is unconditionally defined.
    for (auto const _: std::views::iota(0, 200))
    {
        std::ignore = _;
        auto const made = crispy::PosixReadSelector::create();
        REQUIRE(made);
        auto& selector = **made;
        auto a = PipeFds {};
        auto b = PipeFds {};
        selector.wantRead(a.reader);
        selector.wantRead(b.reader);

        std::atomic<bool> ready { false };
        auto waiter = std::thread([&] {
            ready.store(true);
            // Neither pipe is readable: only wakeup()/timeout returns this. The timeout bounds the test
            // if the interleaving misses the wakeup.
            std::ignore = selector.waitOne(500ms);
        });

        // Spin until the waiter thread is live, then race a cancelRead()+wakeup() against waitOne()'s
        // _fds iteration.
        while (!ready.load())
            std::this_thread::yield();
        selector.cancelRead(a.reader);
        selector.wakeup();

        waiter.join();
        REQUIRE(selector.size() == 1);
        REQUIRE(selector.isWanted(b.reader));
        REQUIRE_FALSE(selector.isWanted(a.reader));
    }
}

namespace
{

/// @return Every descriptor below 1024 this process has open.
[[nodiscard]] std::vector<int> openDescriptors()
{
    auto open = std::vector<int> {};
    for (auto const fd: std::views::iota(0, 1024))
        if (::fcntl(fd, F_GETFD) >= 0)
            open.push_back(fd);
    return open;
}

/// Checks that every descriptor @p make opens, kept open while it lives, is close-on-exec and non-blocking.
template <typename Make>
void checkOpensOnlyCloseOnExecDescriptors(Make make)
{
    auto const before = openDescriptors();
    auto const selector = make();
    auto opened = std::vector<int> {};
    std::ranges::set_difference(openDescriptors(), before, std::back_inserter(opened));
    REQUIRE_FALSE(opened.empty());
    for (auto const fd: opened)
    {
        INFO("descriptor " << fd);
        CHECK((::fcntl(fd, F_GETFD) & FD_CLOEXEC) != 0);
        CHECK((::fcntl(fd, F_GETFL) & O_NONBLOCK) != 0);
    }
}

} // namespace

TEST_CASE("PosixReadSelector.break_pipe_is_close_on_exec")
{
    // A daemon's live upgrade execs itself: a descriptor that is not close-on-exec leaks into the new image,
    // two per session per upgrade.
    checkOpensOnlyCloseOnExecDescriptors([] { return crispy::PosixReadSelector::create(); });
}

TEST_CASE("ReadSelector.create_makes_a_working_selector")
{
    auto selector = ReadSelector::create();
    REQUIRE(selector.has_value());
    auto pipe = PipeFds {};
    (*selector)->wantRead(pipe.reader);
    REQUIRE(::write(pipe.writer, "x", 1) == 1);
    CHECK((*selector)->waitOne(std::chrono::milliseconds { 1000 }) == pipe.reader);
}

TEST_CASE("ReadSelector.create_reports_running_out_of_descriptors")
{
    auto original = rlimit {};
    REQUIRE(::getrlimit(RLIMIT_NOFILE, &original) == 0);
    auto const lowestFree = ::dup(STDIN_FILENO);
    REQUIRE(lowestFree >= 0);
    ::close(lowestFree);
    auto exhausted = original;
    exhausted.rlim_cur = static_cast<rlim_t>(lowestFree);
    REQUIRE(::setrlimit(RLIMIT_NOFILE, &exhausted) == 0);
    auto const selector = ReadSelector::create();
    ::setrlimit(RLIMIT_NOFILE, &original); // before any assertion can unwind past it
    REQUIRE_FALSE(selector.has_value());
    CHECK(selector.error() == std::errc::too_many_files_open);
}

TEST_CASE("PosixReadSelector.descriptor_beyond_fd_setsize")
{
    // An fd_set holds only descriptors below FD_SETSIZE; FD_SET() on a larger one writes past the set
    // into the heap. The selector must wait on such descriptors like on any other.
    auto original = rlimit {};
    REQUIRE(::getrlimit(RLIMIT_NOFILE, &original) == 0);
    auto constexpr Needed = static_cast<rlim_t>(FD_SETSIZE + 64);
    if (original.rlim_cur < Needed)
    {
        auto raised = original;
        raised.rlim_cur = original.rlim_max < Needed ? original.rlim_max : Needed;
        if (raised.rlim_cur < Needed || ::setrlimit(RLIMIT_NOFILE, &raised) != 0)
            SKIP("cannot raise RLIMIT_NOFILE above FD_SETSIZE");
    }

    auto pipe = std::array<int, 2> { -1, -1 };
    REQUIRE(::pipe(pipe.data()) == 0);
    // Move the read end above FD_SETSIZE.
    auto const high = ::fcntl(pipe[0], F_DUPFD, FD_SETSIZE + 8);
    REQUIRE(high >= FD_SETSIZE);
    ::close(pipe[0]);

    auto selector = crispy::PosixReadSelector::create();
    REQUIRE(selector.has_value());
    (*selector)->wantRead(high);
    REQUIRE(::write(pipe[1], "x", 1) == 1);
    CHECK((*selector)->waitOne(std::chrono::milliseconds { 1000 }) == high);

    (*selector)->cancelRead(high);
    ::close(high);
    ::close(pipe[1]);
    ::setrlimit(RLIMIT_NOFILE, &original);
}

#endif // !_WIN32
