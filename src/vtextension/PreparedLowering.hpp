// SPDX-License-Identifier: Apache-2.0
//
// Lowering a host function's result before the call that asks for it: into blocks of bytes laid out apart
// from any guest memory, which whoever answers the host call places there (wasm::PreparedResult). What a
// backend in another process answers this way costs no round trip to the parent.
#pragma once

#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <vector>

#include <vtextension/CanonicalAbi.hpp>
#include <vtextension/wasm/WasmRuntime.hpp>

namespace vtextension::abi
{

/// A guest memory that only lowers: every allocation becomes a block of its own, at an address of a space of
/// its own, and every address the codec stores (IGuestMemory::storeAddress()) that names a block is recorded,
/// so that whoever places the blocks can store the guest's addresses in their place. Its root block is what
/// the value itself is stored into, at RootAddress.
class PreparedLowering final: public IGuestMemory
{
  public:
    /// Where the root block starts: above every address allocateContents() gives empty contents (their
    /// alignment), so that a stored address is never mistaken for one of those, nor they for a block.
    static constexpr Address RootAddress = 0x1'0000;

    /// @param rootSize How many bytes the root block spans: the size of the value stored into it.
    explicit PreparedLowering(uint32_t rootSize);

    /// Lifting reads nothing here. @return `Trapped`, always.
    [[nodiscard]] Result<void> read(Address address, std::span<std::byte> into) override;

    /// @return The bytes of the block holding all of [@p address, @p address + @p size); `Trapped` if no
    ///         block holds them all.
    [[nodiscard]] Result<std::span<std::byte>> writable(Address address, uint32_t size) override;

    /// Makes a block of @p size bytes, zeroed, after the last one and aligned to @p alignment.
    /// @return Its address; `OutOfMemory` once the blocks would run past the 32-bit address space.
    [[nodiscard]] Result<Address> allocate(uint32_t size, uint32_t alignment) override;

    /// Records that the four bytes at @p at hold the address of the block starting at @p address; stores
    /// @p address as a plain number where no block starts there (the address of empty contents).
    [[nodiscard]] Result<void> storeAddress(Address at, Address address) override;

    /// Lifting spends nothing here. @return Nothing.
    [[nodiscard]] Result<void> chargeLift(uint64_t bytes) override;

    /// @param allocator The guest's `cabi_realloc`, which allocates every block but the root.
    /// @return What was lowered, the root block first; the lowering is left empty.
    [[nodiscard]] wasm::PreparedResult take(wasm::ExportFunction allocator);

  private:
    /// @return The index of the block whose bytes hold @p address; nothing if none does.
    [[nodiscard]] std::optional<std::size_t> blockAt(Address address) const noexcept;

    std::vector<Address> _bases; ///< Where each block starts, in increasing order; the root first.
    std::vector<wasm::PreparedBlock> _blocks;
    std::vector<wasm::PreparedAddress> _addresses;
};

/// Lowers @p value as a host function stores its result, ahead of the call (wasm::HostDelivery::Prepared).
/// @param allocator The guest's `cabi_realloc`.
/// @param value The result.
/// @return The prepared result; why it could not be lowered.
template <typename T>
[[nodiscard]] Result<wasm::PreparedResult> prepareStore(wasm::ExportFunction allocator, T const& value)
{
    auto lowering = PreparedLowering { Codec<T>::Size };
    return Codec<T>::store(lowering, PreparedLowering::RootAddress, value).transform([&] {
        return lowering.take(allocator);
    });
}

} // namespace vtextension::abi
