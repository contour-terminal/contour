// SPDX-License-Identifier: Apache-2.0
#pragma once

/// @file
/// Test-only: a host handle that does nothing, for a test double to derive from and override only what it
/// is about.

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <optional>

#include <vtextension/wasm/remote/HostConnector.hpp>
#include <vtextension/wasm/remote/transport/HandleGrant.hpp>

namespace vtextension::wasm::remote::testing
{

/// A host handle that does nothing: interrupts, teardown and attachments are dropped, no step is watched,
/// handles are granted to this process, and its CPU time cannot be read.
class NullHostHandle: public IHostHandle
{
  public:
    void interrupt(uint32_t /*interruptSlot*/) noexcept override {}
    void clearInterrupt(uint32_t /*interruptSlot*/) noexcept override {}
    void terminate() noexcept override {}
    void letGo() noexcept override {}

    /// @return An inert watch.
    [[nodiscard]] StepWatch watch(HostStep /*step*/, std::chrono::milliseconds /*budget*/) override
    {
        return StepWatch {};
    }

    void attach(HostAttachment /*attachment*/) override {}

    /// @return This process.
    [[nodiscard]] transport::HandleTarget const& handleTarget() const noexcept override { return _target; }

    /// @return Nothing: a host that is the test spends nothing it could tell.
    [[nodiscard]] std::optional<HostCpuReading> readCpu(std::size_t /*lane*/) noexcept override
    {
        return std::nullopt;
    }

  private:
    transport::HandleTarget _target = transport::HandleTarget::currentProcess();
};

} // namespace vtextension::wasm::remote::testing
