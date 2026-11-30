// SPDX-License-Identifier: Apache-2.0
//
// extension_host_probe: started by the launcher's tests in the place of the extension host process, it
// reports what it was started with, on the control channel it was handed, and exits once that channel ends.
//
//   extension_host_probe --report <helper arguments> [--check-handle=H]…
//   extension_host_probe --parent <helper arguments> <helper executable> [its extra arguments]…
//   extension_host_probe --receive-grant <helper arguments>
//   extension_host_probe --receive-grant [--sandboxed] [--outer-filter=K] [--sandbox-op=OP] <helper
//   arguments> extension_host_probe --mutate <helper arguments> --seed=N
//   extension_host_probe --contained <helper arguments> --profile-file=PATH --port=N   (Windows)
//
// Before it reports, it does to itself what the extension host does: it binds itself to its parent (exiting
// as the host does if that is not the process named), and caps its resources to its `--data-bytes`.
//
// With --parent, it is a hosting process of its own instead: bound to its parent likewise, it starts a
// supervisor and has it start the helper executable, as Contour does, and once the helper said Hello sends
// `helper=<pid>` and `end` lines on its control channel, and then waits for that channel to end -- or to be
// killed, which is what the tests of a helper outliving its parent do. If it cannot, it says on its stderr
// which step failed, and whatever the launcher and the connector logged of why (on Windows, the step and the
// Win32 error of a refused launch). Its parent must allow it children (ChildProcesses::Allowed): Windows'
// job of one process holds the helper's nested job too.
//
// With --receive-grant, it is the helper side of a handle grant: bound to its parent likewise, it reads one
// Instantiate off its control channel, claims the handle it names, maps it as the object it promises, and
// writes `probe` at its start. It reports `granted=ok`, or `granted=refused` if any of that failed, and `end`
// on its first lane; then `heard` and `end` there once another PDU arrives on control, and waits for its
// control channel to end.
//
// With any of --sandboxed, --outer-filter or --sandbox-op (Linux), it locks itself down as the host does and
// tries one operation from a thread started before: SandboxProbe.hpp says what it reports.
//
// With --contained (Windows), it tries what the extension host's AppContainer must refuse it, bound to its
// parent likewise, and reports on its control channel: `container=` `yes` or `no` (its token's word) or
// `unknown`; `profile-file=`, opening PATH (a file of the user's that the parent made) for reading;
// `connect=`, a TCP connection to 127.0.0.1:N (where the parent listens), given up on as
// `refused:connect:timeout` after two seconds unanswered; `spawn=`, starting the system's cmd.exe. Each is
// `ok`, or `refused:<what>:<error>` naming the call that failed and its Win32 error; `null-device=`, opening
// `NUL` for reading and writing, likewise; `stdin=` what its standard input is (as --report says it), and
// `stdin-access=` `read-write` where writing to it and reading from it succeed, else the refusal;
// `channel-pair=`, making a channel pair and moving a byte across it, `ok` or `refused:<step>`. Then,
// for each variable that names a container folder (ContainerVariables), `value-NAME=` its value; and
// `window-station=` the name of its window station, asked only uncontained (`not-asked` contained). Then
// `end`, and it waits for its control channel to end.
//
// With --mutate, it is a hostile extension host's memory: it takes the grant of one Instantiate as
// --receive-grant does, and flips bytes of the whole object at random on a thread of its own while Contour
// reads it. A Mersenne twister seeded with `--seed` picks each flip from its raw output, so a seed names the
// same flips on every standard library; how they interleave with Contour's reads is the scheduler's. It
// reports `mutating` and `end` on its first lane once the thread runs, or `granted=refused` and `end`; then,
// once its control channel ended, `mutations=N` (how many bytes it flipped) and `end`, and exits.
//
// The report is one `key=value` line each: `cwd=` its working directory, `env=NAME` per environment variable,
// `stdin=`, `stdout=` and `stderr=` each `null` if it is the null device, `terminal` if a terminal, else
// `other`; (POSIX) `pid=` its process id and `sid=` its session's; `caps=` `apply` or `skip` as
// the build caps, and (POSIX) `nproc=`, `data=` and `as=` its limits, a number or `unlimited`; and `fd=N` per
// open descriptor (POSIX) or `handle=H:valid|invalid` per --check-handle (Windows); then `end`.
#include <core/Clock.hpp>

#include <algorithm>
#include <array>
#include <bit>
#include <charconv>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <format>
#include <iterator>
#include <memory>
#include <optional>
#include <print>
#include <random>
#include <span>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <tuple>
#include <utility>
#include <variant>
#include <vector>

#include <vtextension/ExtensionError.hpp>
#include <vtextension/wasm/host/HostBootstrap.hpp>
#include <vtextension/wasm/host/HostProcess.hpp>
#include <vtextension/wasm/remote/HostRefusals.hpp>
#include <vtextension/wasm/remote/process/ExtensionHostSupervisor.hpp>
#include <vtextension/wasm/remote/process/ProcessHostConnector.hpp>
#include <vtextension/wasm/remote/process/ProcessLauncher.hpp>
#include <vtextension/wasm/remote/process/testing/RecordingLauncher.hpp>
#include <vtextension/wasm/remote/process/testing/SandboxProbe.hpp>
#include <vtextension/wasm/remote/proto/Pdu.hpp>
#include <vtextension/wasm/remote/transport/Channel.hpp>
#include <vtextension/wasm/remote/transport/HandleGrant.hpp>
#include <vtextension/wasm/remote/transport/HelperArguments.hpp>
#include <vtextension/wasm/remote/transport/PduStream.hpp>
#include <vtextension/wasm/remote/transport/SharedObject.hpp>

#ifdef _WIN32
    #include <vtextension/wasm/remote/process/AppContainer_win32.hpp>
    #include <vtextension/wasm/remote/process/LaunchSpelling_win32.hpp>
    #include <vtextension/wasm/remote/process/Process_win32.hpp>

    #define WIN32_LEAN_AND_MEAN
    #include <WinSock2.h>
    #include <Windows.h>
#else
    #include <sys/resource.h>
    #include <sys/stat.h>

    #include <ranges>

    #include <fcntl.h>
    #include <unistd.h>
#endif

using vtextension::wasm::remote::transport::Channel;
using vtextension::wasm::remote::transport::parseHelperArguments;

namespace
{

/// Exit codes, each a way the probe failed before it reported.
enum class ProbeExit : uint8_t
{
    Reported = 0,     ///< It reported, and its control channel ended.
    Usage = 2,        ///< Its command line is not what it takes.
    NoControl = 3,    ///< Its control channel cannot be adopted.
    ReportFailed = 4, ///< The report could not be sent.
    ParentGone = 5,   ///< It is not its parent's child: it exits as the host does then.
    NoHelper = 6,     ///< With --parent: no helper could be started.
};

/// The prefix of the option naming a handle whose validity is reported.
constexpr auto CheckHandle = std::string_view { "--check-handle=" };

/// @return The names of the variables of @p environment (POSIX: main's, null-terminated; Windows: this
///         process's), one line each.
[[nodiscard]] std::string environmentLines([[maybe_unused]] char const* const* environment)
{
    auto lines = std::string {};
#ifdef _WIN32
    auto* const block = ::GetEnvironmentStringsW();
    for (auto const* entry = block; *entry != L'\0'; entry += std::wstring_view { entry }.size() + 1)
    {
        auto const text = std::wstring_view { entry };
        // `=C:=C:\…`: the per-drive working directories, which are no variables.
        if (text.starts_with(L'='))
            continue;
        auto const name = std::filesystem::path { text.substr(0, text.find(L'=')) }.string();
        lines += std::format("env={}\n", name);
    }
    ::FreeEnvironmentStringsW(block);
#else
    for (auto const* const* entry = environment; *entry != nullptr; ++entry)
    {
        auto const text = std::string_view { *entry };
        lines += std::format("env={}\n", text.substr(0, text.find('=')));
    }
#endif
    return lines;
}

/// The standard streams the report names, as the system numbers them.
enum class StandardStream : uint8_t
{
    Input,
    Output,
    Error,
};

/// @return What @p stream is: `null` for the null device, `terminal` for a terminal (a console on Windows),
///         else `other`.
[[nodiscard]] std::string_view deviceOf(StandardStream stream)
{
#ifdef _WIN32
    constexpr auto Handles = std::array<DWORD, 3> { STD_INPUT_HANDLE, STD_OUTPUT_HANDLE, STD_ERROR_HANDLE };
    auto* const handle = ::GetStdHandle(Handles[std::to_underlying(stream)]);
    if (handle == nullptr || handle == INVALID_HANDLE_VALUE || ::GetFileType(handle) != FILE_TYPE_CHAR)
        return "other";
    // NUL is a character device, and unlike a console it has no console mode.
    auto mode = DWORD { 0 };
    return ::GetConsoleMode(handle, &mode) ? "terminal" : "null";
#else
    constexpr auto Descriptors = std::array { STDIN_FILENO, STDOUT_FILENO, STDERR_FILENO };
    auto const descriptor = Descriptors[std::to_underlying(stream)];
    struct stat opened {};
    struct stat nullDevice {};
    if (::fstat(descriptor, &opened) == 0 && ::stat("/dev/null", &nullDevice) == 0
        && opened.st_dev == nullDevice.st_dev && opened.st_ino == nullDevice.st_ino)
        return "null";
    return ::isatty(descriptor) == 1 ? "terminal" : "other";
#endif
}

/// @return Its process and session, one line each (POSIX); nothing on Windows, which has no sessions.
[[nodiscard]] std::string sessionLines()
{
#ifdef _WIN32
    return {};
#else
    return std::format("pid={}\nsid={}\n", ::getpid(), ::getsid(0));
#endif
}

/// @return The open handles, one line each: every descriptor (POSIX), or the validity of each of @p checked
///         (Windows).
[[nodiscard]] std::string handleLines([[maybe_unused]] std::span<std::string_view const> checked)
{
    auto lines = std::string {};
#ifdef _WIN32
    for (auto const value: checked)
    {
        auto number = uintptr_t {};
        std::from_chars(value.data(), value.data() + value.size(), number);
        auto flags = DWORD { 0 };
        auto const isValid = ::GetHandleInformation(std::bit_cast<HANDLE>(number), &flags) != FALSE;
        lines += std::format("handle={}:{}\n", value, isValid ? "valid" : "invalid");
    }
#else
    // Asked of each number rather than listed from /proc/self/fd or /dev/fd, whose listing holds a descriptor
    // of its own. The launcher's children start with few, and low, numbers; well below this bound.
    constexpr auto Highest = 4096L;
    auto const openMax = ::sysconf(_SC_OPEN_MAX);
    auto const limit = openMax > 0 ? std::min(openMax, Highest) : Highest;
    for (auto const descriptor: std::views::iota(0, static_cast<int>(limit)))
        if (::fcntl(descriptor, F_GETFD) != -1)
            lines += std::format("fd={}\n", descriptor);
#endif
    return lines;
}

/// @return The caps it runs under, one line each.
[[nodiscard]] std::string capLines()
{
    namespace host = vtextension::wasm::host;
    auto lines = std::format("caps={}\n", host::BuildCapPolicy == host::CapPolicy::Apply ? "apply" : "skip");
#ifndef _WIN32
    auto const limitText = [](int resource) {
        struct rlimit limit {};
        if (::getrlimit(resource, &limit) != 0)
            return std::string { "unknown" };
        return limit.rlim_cur == RLIM_INFINITY ? std::string { "unlimited" } : std::to_string(limit.rlim_cur);
    };
    lines += std::format(
        "nproc={}\ndata={}\nas={}\n", limitText(RLIMIT_NPROC), limitText(RLIMIT_DATA), limitText(RLIMIT_AS));
#endif
    return lines;
}

/// Reports what the probe was started with, then waits for its control channel to end.
[[nodiscard]] ProbeExit report(std::span<std::string_view const> arguments, char const* const* environment)
{
    auto helperArguments = std::vector<std::string_view> {};
    auto checked = std::vector<std::string_view> {};
    for (auto const argument: arguments)
        if (argument.starts_with(CheckHandle))
            checked.push_back(argument.substr(CheckHandle.size()));
        else
            helperArguments.push_back(argument);
    auto const parsed = parseHelperArguments(helperArguments);
    if (!parsed)
        return ProbeExit::Usage;
    if (!vtextension::wasm::host::bindToParent(parsed->parentProcessId))
        return ProbeExit::ParentGone;
    // Listed before the control channel is adopted: adopting it opens what its end needs beside the socket
    // (a kqueue on macOS), which the child was not started with.
    auto const handles = handleLines(checked);
    auto control = Channel::adopt(parsed->control);
    if (!control)
        return ProbeExit::NoControl;
    std::ignore =
        vtextension::wasm::host::capResources(parsed->dataBytes, vtextension::wasm::host::BuildCapPolicy);

    auto const text = std::format("cwd={}\nstdin={}\nstdout={}\nstderr={}\n{}{}{}{}end\n",
                                  std::filesystem::current_path().string(),
                                  deviceOf(StandardStream::Input),
                                  deviceOf(StandardStream::Output),
                                  deviceOf(StandardStream::Error),
                                  sessionLines(),
                                  environmentLines(environment),
                                  capLines(),
                                  handles);
    auto const bytes = std::span { reinterpret_cast<uint8_t const*>(text.data()), text.size() };
    if (!control->send(bytes))
        return ProbeExit::ReportFailed;

    // Whatever arrives is ignored; the end of the stream ends the probe.
    auto buffer = std::array<uint8_t, 64> {};
    while (control->receiveSome(buffer))
    {
    }
    return ProbeExit::Reported;
}

/// Says on stderr that the --parent mode failed at @p step, so that a test that only sees no helper reported
/// can say why.
/// @return @p exit.
[[nodiscard]] ProbeExit parentFailed(ProbeExit exit, std::string_view step)
{
    std::println(stderr, "extension_host_probe --parent: {}", step);
    return exit;
}

/// Says @p line on stderr: where the launcher and the connector log why no helper started.
void sayOnStandardError(std::string_view line)
{
    std::println(stderr, "extension_host_probe --parent: {}", line);
}

/// @return The system's launcher, which says on stderr what it logs.
[[nodiscard]] std::shared_ptr<vtextension::wasm::remote::process::IProcessLauncher> parentLauncher()
{
    namespace process = vtextension::wasm::remote::process;
#ifdef _WIN32
    return process::makeWin32ProcessLauncher(process::systemAppContainerApi(), &sayOnStandardError);
#else
    return process::makeSystemProcessLauncher();
#endif
}

/// Starts a helper as Contour does, says which process it is, then waits for its control channel to end.
[[nodiscard]] ProbeExit parent(std::span<std::string_view const> arguments)
{
    namespace process = vtextension::wasm::remote::process;
    // The helper arguments are the `--name=value` ones; the helper executable is the first that is not.
    auto const firstOther = std::ranges::find_if(
        arguments, [](std::string_view argument) { return !argument.starts_with("--"); });
    if (firstOther == arguments.end())
        return parentFailed(ProbeExit::Usage, "no helper executable");
    auto const parsed = parseHelperArguments({ arguments.begin(), firstOther });
    if (!parsed)
        return parentFailed(ProbeExit::Usage, "its helper arguments do not parse");
    if (!vtextension::wasm::host::bindToParent(parsed->parentProcessId))
        return parentFailed(ProbeExit::ParentGone, "it could not bind itself to its parent");
    auto control = Channel::adopt(parsed->control);
    if (!control)
        return parentFailed(ProbeExit::NoControl, "its control channel cannot be adopted");

    auto const recording = std::make_shared<process::testing::RecordingLauncher>(parentLauncher());
    auto supervisor = process::ExtensionHostSupervisor::start(process::SupervisorConfig {
        .launcher = recording, .clock = &core::defaultSteadyClock(), .teardownGrace = {} });
    if (!supervisor)
        return parentFailed(ProbeExit::NoHelper, "its supervisor did not start");
    auto connector = process::ProcessHostConnector {
        (*supervisor)->mailbox(),
        process::ProcessHostConfig { .helper = std::filesystem::path { *firstOther },
                                     .environment = process::defaultHelperEnvironment(),
                                     .extraArguments = { std::next(firstOther), arguments.end() },
                                     .caps = {},
                                     .standardError = std::nullopt,
                                     // What is proved here is the parent's end, not the helper's confinement;
                                     // an uncontained helper starts under wine too.
                                     .isolation = process::ProcessIsolation::None },
        [](vtextension::wasm::remote::LineSeverity /*severity*/, std::string_view line) {
            sayOnStandardError(line);
        }
    };
    auto connection = connector.connect();
    if (!connection)
        return parentFailed(
            ProbeExit::NoHelper,
            std::format("no helper connected: {}", vtextension::errorText(connection.error())));
    if (recording->processIds().empty())
        return parentFailed(ProbeExit::NoHelper, "a helper connected, but none was launched");
    // Told only once the helper bound itself to this process: it says Hello after that, never before.
    auto helperControl = vtextension::wasm::remote::transport::PduStream {
        std::move(connection->control),
        vtextension::wasm::remote::proto::ChannelKind::Control,
        vtextension::wasm::remote::proto::Direction::ToParent,
        vtextension::wasm::remote::proto::PduLimits {}
    };
    auto const hello = helperControl.receive();
    if (!hello)
        return parentFailed(ProbeExit::NoHelper, "its helper's control channel ended before Hello");
    if (!std::holds_alternative<vtextension::wasm::remote::proto::Hello>(*hello))
        return parentFailed(ProbeExit::NoHelper, "its helper's first PDU is not Hello");

    auto const text = std::format("helper={}\nend\n", recording->processIds().front());
    if (!control->send(std::span { reinterpret_cast<uint8_t const*>(text.data()), text.size() }))
        return parentFailed(ProbeExit::ReportFailed, "the helper's process id could not be sent");
    auto buffer = std::array<uint8_t, 64> {};
    while (control->receiveSome(buffer))
    {
    }
    return ProbeExit::Reported;
}

/// What the probe writes at the start of a granted object.
constexpr auto GrantMark = std::string_view { "probe" };

/// Claims the handle @p request names off @p control, and maps it as the object @p request promises.
/// @return The mapping, which keeps the object; nothing if the grant is refused.
[[nodiscard]] std::optional<vtextension::wasm::remote::transport::SharedMapping> claimGrant(
    vtextension::wasm::remote::transport::PduStream& control,
    vtextension::wasm::remote::proto::Instantiate const& request)
{
    namespace transport = vtextension::wasm::remote::transport;
    auto handle = transport::claimGrantedHandle(control, request.memory.handle);
    if (!handle)
        return std::nullopt;
    auto mapping = transport::SharedMapping::map(
        handle->get(), request.memory.objectBytes, transport::MapAccess::ReadWrite);
    // A claim that is not the object is let go as the claim lets go: on Windows never closed, as it may name
    // a handle of this process's own.
    if (!mapping)
        return std::nullopt;
    // The object, proved: the mapping keeps it, and the handle is closed.
    std::ignore = std::move(*handle).adopt();
    return *std::move(mapping);
}

/// Claims and maps the object @p request grants (claimGrant()), and marks it.
/// @return The mapping, which keeps the object; nothing if the grant is refused.
[[nodiscard]] std::optional<vtextension::wasm::remote::transport::SharedMapping> takeGrant(
    vtextension::wasm::remote::transport::PduStream& control,
    vtextension::wasm::remote::proto::Instantiate const& request)
{
    auto mapping = claimGrant(control, request);
    if (!mapping)
        return std::nullopt;
    auto const first =
        std::min<uint64_t>(request.memory.objectBytes, vtextension::wasm::remote::proto::WasmPageBytes);
    if (GrantMark.size() > first || !mapping->commit(0, first))
        return std::nullopt;
    std::ranges::copy(std::as_bytes(std::span { GrantMark }), mapping->bytes().begin());
    return mapping;
}

/// Takes one grant, reports how it went on the first lane, then waits for its control channel to end.
[[nodiscard]] ProbeExit receiveGrant(std::span<std::string_view const> arguments)
{
    namespace remote = vtextension::wasm::remote;
    auto const parsed = parseHelperArguments(arguments);
    if (!parsed)
        return ProbeExit::Usage;
    if (!vtextension::wasm::host::bindToParent(parsed->parentProcessId))
        return ProbeExit::ParentGone;
    auto controlEnd = Channel::adopt(parsed->control);
    if (!controlEnd)
        return ProbeExit::NoControl;
    auto lane = Channel::adopt(parsed->lanes.front());
    if (!lane)
        return ProbeExit::NoControl;
    auto control = remote::transport::PduStream { *std::move(controlEnd),
                                                  remote::proto::ChannelKind::Control,
                                                  remote::proto::Direction::ToHelper,
                                                  remote::proto::PduLimits {} };

    auto const request = control.receive();
    auto const* const instantiate = request ? std::get_if<remote::proto::Instantiate>(&*request) : nullptr;
    auto const mapping =
        instantiate ? takeGrant(control, *instantiate) : std::optional<remote::transport::SharedMapping> {};
    auto const text = std::format("granted={}\nend\n", mapping ? "ok" : "refused");
    if (!lane->send(std::span { reinterpret_cast<uint8_t const*>(text.data()), text.size() }))
        return ProbeExit::ReportFailed;
    // Mapped until the parent is done with it. The first PDU that arrives next is reported as heard: the
    // control channel survived the grant, whatever it named.
    if (control.receive())
    {
        constexpr auto Heard = std::string_view { "heard\nend\n" };
        if (!lane->send(std::span { reinterpret_cast<uint8_t const*>(Heard.data()), Heard.size() }))
            return ProbeExit::ReportFailed;
        while (control.receive())
        {
        }
    }
    return ProbeExit::Reported;
}

/// Sends @p text on @p channel.
/// @return Whether it was sent.
[[nodiscard]] bool sendText(Channel& channel, std::string_view text)
{
    return channel.send(std::span { reinterpret_cast<uint8_t const*>(text.data()), text.size() }).has_value();
}

/// The prefix of the option naming what --mutate seeds its random flips with.
constexpr auto Seed = std::string_view { "--seed=" };

/// Takes one grant, flips bytes of it at random until its control channel ends, then reports how many.
[[nodiscard]] ProbeExit mutate(std::span<std::string_view const> arguments)
{
    namespace remote = vtextension::wasm::remote;
    auto helperArguments = std::vector<std::string_view> {};
    auto seed = std::optional<std::mt19937::result_type> {};
    for (auto const argument: arguments)
    {
        if (!argument.starts_with(Seed))
        {
            helperArguments.push_back(argument);
            continue;
        }
        auto const digits = argument.substr(Seed.size());
        auto value = std::mt19937::result_type {};
        if (std::from_chars(digits.data(), digits.data() + digits.size(), value).ec != std::errc {})
            return ProbeExit::Usage;
        seed = value;
    }
    auto const parsed = parseHelperArguments(helperArguments);
    if (!parsed || !seed)
        return ProbeExit::Usage;
    if (!vtextension::wasm::host::bindToParent(parsed->parentProcessId))
        return ProbeExit::ParentGone;
    auto controlEnd = Channel::adopt(parsed->control);
    if (!controlEnd)
        return ProbeExit::NoControl;
    auto lane = Channel::adopt(parsed->lanes.front());
    if (!lane)
        return ProbeExit::NoControl;
    auto control = remote::transport::PduStream { *std::move(controlEnd),
                                                  remote::proto::ChannelKind::Control,
                                                  remote::proto::Direction::ToHelper,
                                                  remote::proto::PduLimits {} };

    auto const request = control.receive();
    auto const* const instantiate = request ? std::get_if<remote::proto::Instantiate>(&*request) : nullptr;
    auto mapping =
        instantiate ? claimGrant(control, *instantiate) : std::optional<remote::transport::SharedMapping> {};
    if (!mapping || mapping->bytes().empty() || !mapping->commit(0, mapping->bytes().size()))
        return sendText(*lane, "granted=refused\nend\n") ? ProbeExit::Reported : ProbeExit::ReportFailed;

    auto mutations = uint64_t { 0 };
    {
        auto const bytes = mapping->bytes();
        auto mutator = std::jthread { [bytes, seed = *seed, &mutations](std::stop_token const& stop) {
            // The engine's raw output, which the standard fixes, rather than a distribution, which each
            // standard library implements its own way: a seed names one sequence of flips everywhere.
            auto random = std::mt19937 { seed };
            while (!stop.stop_requested())
            {
                auto const offset = random() % bytes.size();
                auto const mask = static_cast<uint8_t>((random() % 0xFF) + 1);
                bytes[offset] ^= std::byte { mask };
                ++mutations;
            }
        } };
        if (!sendText(*lane, "mutating\nend\n"))
            return ProbeExit::ReportFailed;
        while (control.receive())
        {
        }
    }
    return sendText(*lane, std::format("mutations={}\nend\n", mutations)) ? ProbeExit::Reported
                                                                          : ProbeExit::ReportFailed;
}

#ifdef _WIN32
/// The prefix of the option naming the user's file --contained tries to open.
constexpr auto ProfileFile = std::string_view { "--profile-file=" };

/// The prefix of the option naming the loopback port --contained tries to connect to.
constexpr auto Port = std::string_view { "--port=" };

/// How long --contained waits for its loopback connection: one the container's filter drops is never
/// answered.
constexpr auto ConnectPatience = std::chrono::seconds { 2 };

/// What --contained reports for a connection still unanswered after ConnectPatience.
constexpr auto ConnectTimedOut = std::string_view { "refused:connect:timeout" };

/// @return `refused:<what>:<error>`: the call @p what failed with the Win32 error @p error.
[[nodiscard]] std::string refusedBy(std::string_view what, DWORD error)
{
    return std::format("refused:{}:{}", what, error);
}

/// @return Whether this process's token is an AppContainer's: `yes`, `no`, or `unknown`.
[[nodiscard]] std::string_view containerOf()
{
    auto isAppContainer = DWORD { 0 };
    auto length = DWORD { 0 };
    if (!::GetTokenInformation(::GetCurrentProcessToken(),
                               TokenIsAppContainer,
                               &isAppContainer,
                               sizeof(isAppContainer),
                               &length))
        return "unknown";
    return isAppContainer != 0 ? "yes" : "no";
}

/// @return What opening @p path for reading came to.
[[nodiscard]] std::string openFile(std::string_view path)
{
    auto const wide = std::filesystem::path { std::u8string { path.begin(), path.end() } };
    auto* const file = ::CreateFileW(
        wide.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file == INVALID_HANDLE_VALUE)
        return refusedBy("CreateFileW", ::GetLastError());
    ::CloseHandle(file);
    return "ok";
}

/// @return What opening the null device for reading and writing came to.
[[nodiscard]] std::string openNullDevice()
{
    auto* const device = ::CreateFileW(L"NUL",
                                       GENERIC_READ | GENERIC_WRITE,
                                       FILE_SHARE_READ | FILE_SHARE_WRITE,
                                       nullptr,
                                       OPEN_EXISTING,
                                       0,
                                       nullptr);
    if (device == INVALID_HANDLE_VALUE)
        return refusedBy("CreateFileW", ::GetLastError());
    ::CloseHandle(device);
    return "ok";
}

/// @return What writing a byte to its standard input, then reading one from it, came to: `read-write` where
///         both succeed, as they do on the null device the launcher gives it.
[[nodiscard]] std::string standardInputAccess()
{
    auto* const input = ::GetStdHandle(STD_INPUT_HANDLE);
    auto written = DWORD { 0 };
    if (::WriteFile(input, "x", 1, &written, nullptr) == FALSE)
        return refusedBy("WriteFile", ::GetLastError());
    auto buffer = std::array<char, 1> {};
    auto read = DWORD { 0 };
    if (::ReadFile(input, buffer.data(), static_cast<DWORD>(buffer.size()), &read, nullptr) == FALSE)
        return refusedBy("ReadFile", ::GetLastError());
    return "read-write";
}

/// @return What connecting to 127.0.0.1:@p port came to.
[[nodiscard]] std::string connectLoopback(uint16_t port)
{
    auto data = WSADATA {};
    if (auto const error = ::WSAStartup(MAKEWORD(2, 2), &data); error != 0)
        return refusedBy("WSAStartup", static_cast<DWORD>(error));
    auto const result = [port] {
        auto const socket = ::socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
        if (std::cmp_equal(socket, INVALID_SOCKET))
            return refusedBy("socket", static_cast<DWORD>(::WSAGetLastError()));
        auto const connected = [&] {
            // Not blocking, so that a connection the container's filter drops silently -- which a blocking
            // connect waits out for some twenty seconds before WSAETIMEDOUT -- is given up on after
            // ConnectPatience, and every row after it is still reported.
            auto nonBlocking = u_long { 1 };
            if (::ioctlsocket(socket, FIONBIO, &nonBlocking) != 0)
                return refusedBy("ioctlsocket", static_cast<DWORD>(::WSAGetLastError()));
            auto address = sockaddr_in {};
            address.sin_family = AF_INET;
            address.sin_port = ::htons(port);
            address.sin_addr.s_addr = ::htonl(INADDR_LOOPBACK);
            if (::connect(socket, reinterpret_cast<sockaddr const*>(&address), sizeof(address)) == 0)
                return std::string { "ok" };
            if (auto const error = ::WSAGetLastError(); error != WSAEWOULDBLOCK)
                return refusedBy("connect", static_cast<DWORD>(error));
            auto writable = fd_set {};
            FD_ZERO(&writable);
            FD_SET(socket, &writable);
            auto failed = writable;
            auto timeout = timeval { .tv_sec = static_cast<long>(ConnectPatience.count()), .tv_usec = 0 };
            auto const ready = ::select(0, nullptr, &writable, &failed, &timeout);
            if (ready == SOCKET_ERROR)
                return refusedBy("select", static_cast<DWORD>(::WSAGetLastError()));
            if (ready == 0)
                return std::string { ConnectTimedOut };
            if (FD_ISSET(socket, &writable))
                return std::string { "ok" };
            auto error = 0;
            auto length = static_cast<int>(sizeof(error));
            if (::getsockopt(socket, SOL_SOCKET, SO_ERROR, reinterpret_cast<char*>(&error), &length) != 0)
                return refusedBy("getsockopt", static_cast<DWORD>(::WSAGetLastError()));
            return refusedBy("connect", static_cast<DWORD>(error));
        }();
        ::closesocket(socket);
        return connected;
    }();
    ::WSACleanup();
    return result;
}

/// @return What starting the system's cmd.exe came to; a child that started is ended at once.
[[nodiscard]] std::string spawnProcess()
{
    auto directory = std::wstring(MAX_PATH, L'\0');
    auto const length = ::GetSystemDirectoryW(directory.data(), static_cast<UINT>(directory.size()));
    if (length == 0 || length >= directory.size())
        return refusedBy("GetSystemDirectoryW", ::GetLastError());
    directory.resize(length);
    auto const program = directory + L"\\cmd.exe";
    auto commandLine = std::wstring { L"cmd.exe /c exit 0" };
    auto startup = STARTUPINFOW {};
    startup.cb = sizeof(startup);
    auto info = PROCESS_INFORMATION {};
    if (!::CreateProcessW(program.c_str(),
                          commandLine.data(),
                          nullptr,
                          nullptr,
                          FALSE,
                          CREATE_NO_WINDOW,
                          nullptr,
                          nullptr,
                          &startup,
                          &info))
        return refusedBy("CreateProcessW", ::GetLastError());
    ::TerminateProcess(info.hProcess, 0);
    ::CloseHandle(info.hThread);
    ::CloseHandle(info.hProcess);
    return "ok";
}

/// @return The name of this process's window station; `not-asked` contained, `unknown` where the system named
///         none. user32 is loaded only here, at run time, and only uncontained: a contained process may be
///         refused the window station, and user32 imported would end it before its main()
///         (STATUS_DLL_INIT_FAILED) -- which is what this tells a CI run about.
[[nodiscard]] std::string windowStationOf(std::string_view container)
{
    if (container != "no")
        return "not-asked";
    auto* const user32 = ::LoadLibraryExW(L"user32.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
    if (user32 == nullptr)
        return refusedBy("LoadLibraryExW", ::GetLastError());
    auto const getStation = reinterpret_cast<decltype(&::GetProcessWindowStation)>(
        ::GetProcAddress(user32, "GetProcessWindowStation"));
    auto const getInformation = reinterpret_cast<decltype(&::GetUserObjectInformationW)>(
        ::GetProcAddress(user32, "GetUserObjectInformationW"));
    if (getStation == nullptr || getInformation == nullptr)
        return "unknown";
    auto* const station = getStation();
    auto name = std::wstring(256, L'\0');
    auto length = DWORD { 0 };
    if (station == nullptr
        || !getInformation(
            station, UOI_NAME, name.data(), static_cast<DWORD>(name.size() * sizeof(wchar_t)), &length))
        return "unknown";
    name.resize(::wcsnlen(name.c_str(), name.size()));
    auto const utf8 = std::filesystem::path { name }.u8string();
    return std::string { utf8.begin(), utf8.end() };
}

/// @return What making a channel pair in this process, and moving a byte from one end to the other, came
///         to: `ok`, or `refused:<what>` naming the step that failed. The hostile test host relays through
///         such a pair from inside the extension host's container.
[[nodiscard]] std::string channelPairReport()
{
    auto pair = vtextension::wasm::remote::transport::makeChannelPair();
    if (!pair)
        return "refused:makeChannelPair";
    auto const sent = std::array<uint8_t, 1> { 0x2A };
    if (!pair->helper.send(sent))
        return "refused:send";
    auto received = std::array<uint8_t, 1> {};
    auto const count = pair->parent.receiveSome(received);
    if (!count || *count != received.size() || received != sent)
        return "refused:receive";
    return "ok";
}

/// @return One report line per ContainerVariables row: `value-NAME=` its value, empty if it has none. Where
///         it should point is the parent's to know, not this process's to judge.
[[nodiscard]] std::string containerVariablesReport()
{
    auto text = std::string {};
    for (auto const& variable: vtextension::wasm::remote::process::ContainerVariables)
    {
        auto const name = std::wstring { variable.name.begin(), variable.name.end() };
        auto value = std::wstring(::GetEnvironmentVariableW(name.c_str(), nullptr, 0), L'\0');
        auto const length =
            ::GetEnvironmentVariableW(name.c_str(), value.data(), static_cast<DWORD>(value.size()));
        value.resize(length < value.size() ? length : 0);
        auto const utf8 = std::filesystem::path { value }.u8string();
        text += std::format("value-{}={}\n", variable.name, std::string { utf8.begin(), utf8.end() });
    }
    return text;
}

/// Tries what an AppContainer must refuse, reports how each went, then waits for its control channel to end.
[[nodiscard]] ProbeExit contained(std::span<std::string_view const> arguments)
{
    auto helperArguments = std::vector<std::string_view> {};
    auto profileFile = std::optional<std::string_view> {};
    auto port = std::optional<uint16_t> {};
    for (auto const argument: arguments)
    {
        if (argument.starts_with(ProfileFile))
            profileFile = argument.substr(ProfileFile.size());
        else if (argument.starts_with(Port))
        {
            auto const digits = argument.substr(Port.size());
            auto value = uint16_t {};
            if (std::from_chars(digits.data(), digits.data() + digits.size(), value).ec != std::errc {})
                return ProbeExit::Usage;
            port = value;
        }
        else
            helperArguments.push_back(argument);
    }
    auto const parsed = parseHelperArguments(helperArguments);
    if (!parsed || !profileFile || !port)
        return ProbeExit::Usage;
    if (!vtextension::wasm::host::bindToParent(parsed->parentProcessId))
        return ProbeExit::ParentGone;
    auto control = Channel::adopt(parsed->control);
    if (!control)
        return ProbeExit::NoControl;
    auto const container = containerOf();
    auto const text =
        std::format("container={}\nprofile-file={}\nconnect={}\nspawn={}\nnull-device={}\nstdin={}\n"
                    "stdin-access={}\nchannel-pair={}\n{}window-station={}\nend\n",
                    container,
                    openFile(*profileFile),
                    connectLoopback(*port),
                    spawnProcess(),
                    openNullDevice(),
                    deviceOf(StandardStream::Input),
                    standardInputAccess(),
                    channelPairReport(),
                    containerVariablesReport(),
                    windowStationOf(container));
    if (!sendText(*control, text))
        return ProbeExit::ReportFailed;
    auto buffer = std::array<uint8_t, 64> {};
    while (control->receiveSome(buffer))
    {
    }
    return ProbeExit::Reported;
}
#endif

} // namespace

// The third parameter is what POSIX systems pass and Windows' C runtime passes too: the environment, read
// without a global.
int main(int argc, char const* argv[], char const* envp[])
{
    auto const arguments = std::vector<std::string_view>(argv + 1, argv + argc);
    if (arguments.empty())
        return static_cast<int>(ProbeExit::Usage);
    auto const rest = std::span { arguments }.subspan(1);
    auto const exit = [&] {
        if (arguments.front() == "--report")
            return report(rest, envp);
        if (arguments.front() == "--parent")
            return parent(rest);
        if (arguments.front() == "--receive-grant")
        {
// Where this build has the Linux, the FreeBSD or the macOS sandbox (PlatformSandbox::Linux, ::FreeBSD,
// ::MacOS): what the sandboxed mode is made of.
#if CONTOUR_PLATFORM_SANDBOX == 1 || CONTOUR_PLATFORM_SANDBOX == 2 || CONTOUR_PLATFORM_SANDBOX == 3
            namespace testing = vtextension::wasm::remote::process::testing;
            if (testing::asksForSandboxProbe(rest))
                return static_cast<ProbeExit>(testing::runSandboxProbe(rest));
#endif
            return receiveGrant(rest);
        }
        if (arguments.front() == "--mutate")
            return mutate(rest);
#ifdef _WIN32
        if (arguments.front() == "--contained")
            return contained(rest);
#endif
        return ProbeExit::Usage;
    }();
    if (exit == ProbeExit::ParentGone)
        return vtextension::wasm::host::exitCodeOf(vtextension::wasm::host::HostProcessExit::ParentGone);
    return static_cast<int>(exit);
}
