// SPDX-License-Identifier: Apache-2.0
#pragma once

/// @file
/// How Contour reaches an extension host process: a connector starts one, and hands back its channels and a
/// handle on it. A process supervisor implements it in production; tests connect to a host in this process.

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <functional>
#include <memory>
#include <optional>
#include <utility>
#include <vector>

#include <vtextension/ExtensionError.hpp>
#include <vtextension/wasm/remote/HostRefusals.hpp>
#include <vtextension/wasm/remote/LaneWatch.hpp>
#include <vtextension/wasm/remote/transport/Channel.hpp>
#include <vtextension/wasm/remote/transport/HandleGrant.hpp>
#include <vtextension/wasm/remote/transport/HelperArguments.hpp>

namespace vtextension::wasm::remote
{

/// One reading of what a host spent of CPU time (IHostHandle::readCpu()).
struct HostCpuReading
{
    std::chrono::nanoseconds spent {}; ///< What it spent so far: user and system time.
    /// Which sample the reading comes from: a later sample has a greater number, and two readings of one
    /// sample have the same. A reading taken anew each time is a sample of its own.
    uint64_t sample = 0;

    bool operator==(HostCpuReading const&) const = default;
};

/// A step of a host's that is not a call, each with its own budget (HostTimeouts).
enum class HostStep : uint8_t
{
    Handshake,   ///< From its start until its Hello is read and its runtime is created.
    Load,        ///< Loading a module.
    Instantiate, ///< Instantiating one, its start function included.
};

/// A host step's timeout, armed while it lives: a host that overstays it is stopped. Disarms its timeout when
/// destroyed. Move-only; default-constructed it is inert.
class StepWatch
{
  public:
    StepWatch() noexcept = default;

    /// @param disarm Called once, when the watch is destroyed; disarms its timeout.
    explicit StepWatch(std::function<void()> disarm) noexcept: _disarm { std::move(disarm) } {}

    StepWatch(StepWatch const&) = delete;
    StepWatch& operator=(StepWatch const&) = delete;

    StepWatch(StepWatch&& other) noexcept: _disarm { std::exchange(other._disarm, nullptr) } {}

    StepWatch& operator=(StepWatch&& other) noexcept
    {
        if (this != &other)
        {
            release();
            _disarm = std::exchange(other._disarm, nullptr);
        }
        return *this;
    }

    ~StepWatch() { release(); }

  private:
    /// Disarms the timeout, once.
    void release() noexcept
    {
        if (auto const disarm = std::exchange(_disarm, nullptr))
            disarm();
    }

    std::function<void()> _disarm;
};

/// What the parent wants to hear of a host's end, and what it wants watched while the host lives.
struct HostAttachment
{
    /// Called once when the host is gone or was stopped, from whichever thread observed it; at once if it was
    /// gone before it was attached. It must not block.
    std::function<void()> onDeath;
    /// The host's lanes, for the backstop: a host whose interrupted frame does not end within
    /// `interruptGrace` of the host's own time is stopped, and onDeath runs. Null: no backstop, as a host in
    /// this process has none.
    std::shared_ptr<LaneWatchSet const> lanes;
    /// How long an interrupted frame may run on in the host before it is stopped; the time the parent spends
    /// serving the frame's host call does not count.
    std::chrono::milliseconds interruptGrace { 50 };
};

/// One incarnation of a host process, as its parent holds it.
class IHostHandle
{
  public:
    IHostHandle() = default;
    IHostHandle(IHostHandle const&) = delete;
    IHostHandle(IHostHandle&&) = delete;
    IHostHandle& operator=(IHostHandle const&) = delete;
    IHostHandle& operator=(IHostHandle&&) = delete;
    /// Lets the host go: it is stopped if it still runs. A host in this process is waited for; a process is
    /// reaped by its supervisor, after the handle is gone.
    virtual ~IHostHandle() = default;

    /// Interrupts one instance's running call, for good: raises its interrupt slot, wakes the host to look,
    /// and has the backstop look at the lanes. Wait-free: no lock, no allocation, no I/O that waits. The slot
    /// names the instance: the host knows it by the slot alone, and the lanes' frames were armed by its id
    /// already (HelperIncarnation::interrupt()).
    /// @param interruptSlot The slot it was instantiated with; one the host has no instance at is ignored.
    virtual void interrupt(uint32_t interruptSlot) noexcept = 0;

    /// Lowers an interrupt slot, before it is handed to another instance. Wait-free.
    /// @param interruptSlot The slot, whose instance was released.
    virtual void clearInterrupt(uint32_t interruptSlot) noexcept = 0;

    /// Makes the host stop serving: its channels close, and every receive on the parent's ends fails. Does
    /// not wait for it to be gone.
    virtual void terminate() noexcept = 0;

    /// Lets the host go now, as destroying the handle would, while the handle stays usable to the threads
    /// that hold it: a process is given its teardown grace to exit on its own, then killed, and reaped by its
    /// supervisor; a host in this process stops serving. Does not wait. Later calls do nothing, nor does the
    /// handle's destruction once this ran.
    virtual void letGo() noexcept = 0;

    /// Arms @p step's timeout: should the host still be at it once @p budget passed, it is stopped, and the
    /// attachment's onDeath runs.
    /// @param step The step about to begin.
    /// @param budget How long it may take, from now.
    /// @return What disarms the timeout when destroyed; inert where no host can overstay.
    [[nodiscard]] virtual StepWatch watch(HostStep step, std::chrono::milliseconds budget) = 0;

    /// Tells the handle what the parent wants to hear of the host's end. Called once, right after the
    /// connection is made.
    /// @param attachment Its onDeath runs once the host is gone, at once if it is gone already.
    virtual void attach(HostAttachment attachment) = 0;

    /// @return What handles are granted to the host through (HandleGrant.hpp): the process the supervisor
    ///         started, or this process for a host serving in it. Thread-safe; valid while the handle lives.
    [[nodiscard]] virtual transport::HandleTarget const& handleTarget() const noexcept = 0;

    /// What the host has spent of CPU time serving lane @p lane, for a deadline's watchdog to charge a call
    /// that waits on the host with (RemoteKindState::awaitHost()). Read on the watchdog's thread, and only
    /// while a call outlives a share of its budget, never on a lane's round trip. Thread-safe.
    ///
    /// A host process tells only what all of it spent: the supervisor's latest sample of the process, which
    /// this asks it to renew, so that the next reading is younger. A host in this process tells the lane's
    /// own thread's time, read now.
    /// @param lane The lane's index, below MaxLaneChannels.
    /// @return The reading; nothing where the host's time cannot be read, and once it is gone.
    [[nodiscard]] virtual std::optional<HostCpuReading> readCpu(std::size_t lane) noexcept = 0;
};

/// How many bytes the memory objects of one host's live instances may take together, unless its connector
/// says otherwise: as much as a host process's data cap allows by default.
inline constexpr uint64_t DefaultObjectBytesCap = uint64_t { 1 } << 30;

/// A host process started and connected: the parent's ends of its channels, and the handle on it.
struct HostConnection
{
    transport::Channel control;            ///< The control channel's parent end.
    std::vector<transport::Channel> lanes; ///< The lanes' parent ends; MaxLaneChannels of them.
    std::unique_ptr<IHostHandle> handle;   ///< The host itself.
    /// How many bytes the memory objects the parent grants the host's live instances may take together: the
    /// most memory a host that shares it can dirty. An instantiation past it fails `OutOfMemory` before
    /// anything is made or sent. 0: no cap.
    uint64_t objectBytesCap = DefaultObjectBytesCap;
};

/// Starts host processes.
class IHostConnector
{
  public:
    IHostConnector() = default;
    IHostConnector(IHostConnector const&) = delete;
    IHostConnector(IHostConnector&&) = delete;
    IHostConnector& operator=(IHostConnector const&) = delete;
    IHostConnector& operator=(IHostConnector&&) = delete;
    virtual ~IHostConnector() = default;

    /// Starts a host and connects to it. The host's first control PDU is its Hello.
    /// @return The connection; `HostUnavailable` if no host could be started or connected to.
    [[nodiscard]] virtual std::expected<HostConnection, ExtensionError> connect() = 0;

    /// Told that the host of a connection it made was refused at the handshake (HelperIncarnation): a
    /// connector that starts processes keeps a reason whose refusalPersistence() is `Lasting`, which every
    /// host it would start again shares, and starts none.
    /// @param refusal Why the host was refused.
    virtual void refused(HostRefusal refusal) = 0;
};

} // namespace vtextension::wasm::remote
