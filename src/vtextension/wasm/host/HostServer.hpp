// SPDX-License-Identifier: Apache-2.0
#pragma once

/// @file
/// The extension host's side of the protocol: serves runtimes, modules and instances of one engine to the
/// parent at the other end of its channels.
///
/// The control channel creates and releases runtimes, modules and instances, on the thread that runs the
/// server; each lane runs one parent thread's calls, host calls and memory accesses, on an executor thread of
/// its own. A host call a guest makes is sent on the lane the call came in on, and the parent may call back
/// in, on that lane, before it answers. Ids are the parent's: one the parent never created, or creates twice,
/// is a protocol violation, as is any PDU out of place. A violation ends the connection.
///
/// An engine that shares memory (MemoryMode::Shared) runs each instance in the object its Instantiate grants:
/// the server maps it before instantiating, and a grant it cannot map as that object is a violation. Growing
/// that memory asks the parent first, with a Grow answered by exactly one Grown: on the lane whose call grows
/// it, or on control while a start function runs. An engine that copies memory is granted nothing.

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <functional>
#include <memory>
#include <optional>
#include <system_error>
#include <vector>

#include <vtextension/ThreadCpuClock.hpp>
#include <vtextension/wasm/host/ExecutorThread.hpp>
#include <vtextension/wasm/host/IHostedEngine.hpp>
#include <vtextension/wasm/host/Sandbox.hpp>
#include <vtextension/wasm/remote/proto/Pdu.hpp>
#include <vtextension/wasm/remote/transport/Channel.hpp>
#include <vtextension/wasm/remote/transport/GuestMemoryMapping.hpp>

namespace vtextension::wasm::host
{

/// What one guest call on a lane may take of its thread's stack besides the guest's own: the engine's entry,
/// the host call's way out and the server's frames serving the lane meanwhile, sanitizers included.
inline constexpr std::size_t HostFrameBytes = std::size_t { 256 } * 1024;

/// The stack each lane's executor thread runs on: MaxCallDepth guest calls at their largest.
inline constexpr std::size_t ExecutorStackBytes =
    remote::proto::MaxCallDepth * (remote::proto::MaxRuntimeStackBytes + HostFrameBytes);

/// Opens a guest memory mapping's first bytes, as GuestMemoryMapping::open() does.
using GuestMemoryOpener = std::function<std::expected<void, remote::transport::MappingError>(
    remote::transport::GuestMemoryMapping& memory, uint64_t bytes)>;

/// How far a host confined itself, as its Hello states it.
struct Confinement
{
    remote::proto::LockdownState state = remote::proto::LockdownState::Failed; ///< How far.
    /// A step this system lacks, which the host went without: confined all the same, but by less than the
    /// sandbox could. `None` when it lacks none.
    remote::proto::LockdownStep unavailableStep = remote::proto::LockdownStep::None;

    bool operator==(Confinement const&) const = default;
};

/// How a host server runs.
struct HostServerConfig
{
    remote::proto::PduLimits limits {}; ///< The caps of the PDUs it receives, and sends.
    /// How far the host confined itself, as its Hello states, when there is no confine.
    remote::proto::LockdownState lockdown = remote::proto::LockdownState::Unsandboxed;
    /// Confines the host: called once every lane's thread started and every thread that runs guests was
    /// prepared (IHostedEngine::prepareThread()), before Hello. What it returns is what Hello states: how far
    /// the host is confined, or `Failed` with the step that failed. Null: nothing is confined, and Hello
    /// states `lockdown`. Not called where a thread could not be prepared: Hello then states `Failed` with
    /// `Priming` and what the engine said.
    std::function<std::expected<Confinement, ConfinementFailure>()> confine {};
    /// How each lane's executor thread is started: the operating system's threads, but in a test that
    /// records or fails each start.
    ExecutorStarter startExecutor = &ExecutorThread::start;
    /// Whether an interrupt slot is raised on the interrupt page, as interruptSlot() asks before it
    /// interrupts: what tells the instance a slot was raised for from one that holds the slot since. Null:
    /// every interruptSlot() interrupts.
    std::function<bool(uint32_t slot)> isInterruptRaised {};
    /// How the bytes a guest's memory grew into, once the parent granted them, are opened: the operating
    /// system's way, but in a test that makes it fail.
    GuestMemoryOpener openGuestMemory = &remote::transport::GuestMemoryMapping::open;
    /// Told the kind of every PDU a lane receives, on the lane's thread, before it is served: what a test
    /// counts a call's round trips by. Null: nobody is told.
    std::function<void(remote::proto::PduKind kind)> onLaneReceived {};
    /// Reads the calling lane thread's CPU time (IThreadCpuClock::consumedByCurrentThread()), which each
    /// CallHost and CallResult reports what was spent of since the last report (guestCpuNanoseconds), so that
    /// the parent charges a guest call's deadline with it: nativeThreadCpuClock() in a host that runs guests
    /// for a parent. It also reads a lane thread from another thread (HostServer::laneCpuTime()). Must
    /// outlive the server. Null, or a clock that cannot read: nothing is reported, and the parent's real-time
    /// bound alone holds a guest that never calls its host.
    IThreadCpuClock const* cpuClock = nullptr;
};

/// Why a host server stopped serving.
enum class ServerExit : uint8_t
{
    ProtocolViolation,   ///< The parent sent what the protocol does not allow, on any channel.
    PeerClosed,          ///< The parent closed a channel, or a channel failed.
    Stopped,             ///< stop() was called.
    ExecutorUnavailable, ///< A lane's executor thread could not be started, or a thread not be prepared.
    MemoryUnusable,      ///< Guest memory the parent granted to grow into could not be opened.
};

/// Serves one engine over a control channel and its lanes.
class HostServer
{
  public:
    /// @param engine What runtimes are created on; must outlive the server.
    /// @param lanes The helper's ends of the lanes, each served by an executor thread of its own.
    /// @param control The helper's end of the control channel.
    /// @param config How it runs.
    HostServer(IHostedEngine& engine,
               std::vector<remote::transport::Channel> lanes,
               remote::transport::Channel control,
               HostServerConfig config);
    ~HostServer();
    HostServer(HostServer const&) = delete;
    HostServer(HostServer&&) = delete;
    HostServer& operator=(HostServer const&) = delete;
    HostServer& operator=(HostServer&&) = delete;

    /// Starts one executor thread per lane (of ExecutorStackBytes), each of which prepares itself
    /// (IHostedEngine::prepareThread()) before it serves; prepares the calling thread, which runs start
    /// functions, too; waits until every one is prepared; confines the host (HostServerConfig::confine),
    /// sends Hello, serves control on the calling thread until EOF, a violation or stop(); then stops, joins
    /// the executors, releases every instance, module, runtime. Called once.
    /// @return Why it stopped serving: the first of the reasons that came up, on any channel;
    ///         `ExecutorUnavailable` if a lane's thread could not be started or a thread not prepared,
    ///         neither confining nor sending anything then.
    [[nodiscard]] ServerExit run();

    /// Thread-safe, idempotent: interrupts every live instance, shuts every channel down. Callable before,
    /// during and after run(); run() then returns `Stopped`, unless it had stopped for another reason first.
    void stop() noexcept;

    /// Interrupts the live instance instantiated with an interrupt slot, if the slot is still raised
    /// (HostServerConfig::isInterruptRaised); a brief mutex over the instance map, no I/O. A slot no live
    /// instance holds is ignored.
    /// @param slot The slot, as Instantiate named it.
    void interruptSlot(uint32_t slot) noexcept;

    /// Thread-safe: what lane @p lane's executor thread has spent of CPU time, by HostServerConfig::cpuClock,
    /// as a host in its parent's process tells it (remote::IHostHandle::readCpu()). Racy by design: the
    /// lane's thread may exit between this loading its name and the clock reading it, and the name may by
    /// then be another thread's (a reused Linux thread id, a recycled Windows handle), so that the reading is
    /// that thread's, or none. Only a host in the parent's process reads this, which only tests run, and a
    /// wrong reading charges a waiting call no more than the real time between two looks
    /// (remote::RemoteKindState::awaitHost()).
    /// @param lane The lane's index.
    /// @return The thread's CPU time; nothing without a clock, for a lane whose thread does not serve, or
    ///         where the clock cannot read it.
    [[nodiscard]] std::optional<std::chrono::nanoseconds> laneCpuTime(std::size_t lane) const noexcept;

  private:
    class Impl;
    std::unique_ptr<Impl> _impl;
};

} // namespace vtextension::wasm::host
