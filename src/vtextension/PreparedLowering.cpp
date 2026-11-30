// SPDX-License-Identifier: Apache-2.0
#include <vtextension/PreparedLowering.hpp>

#include <algorithm>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <iterator>
#include <limits>
#include <optional>
#include <span>
#include <utility>
#include <vector>

namespace vtextension::abi
{

PreparedLowering::PreparedLowering(uint32_t rootSize):
    _bases { RootAddress },
    _blocks { wasm::PreparedBlock { .alignment = 1, .bytes = std::vector<std::byte>(rootSize) } },
    _addresses {}
{
}

Result<void> PreparedLowering::read(Address /*address*/, std::span<std::byte> /*into*/)
{
    return std::unexpected(ExtensionError::Trapped);
}

std::optional<std::size_t> PreparedLowering::blockAt(Address address) const noexcept
{
    // The last block starting at or below the address, if its bytes reach it.
    auto const after = std::ranges::upper_bound(_bases, address);
    if (after == _bases.begin())
        return std::nullopt;
    auto const index = static_cast<std::size_t>(std::distance(_bases.begin(), after) - 1);
    if (uint64_t { address } - _bases[index] >= _blocks[index].bytes.size())
        return std::nullopt;
    return index;
}

Result<std::span<std::byte>> PreparedLowering::writable(Address address, uint32_t size)
{
    auto const index = blockAt(address);
    if (!index)
        return std::unexpected(ExtensionError::Trapped);
    auto const offset = std::size_t { address - _bases[*index] };
    auto& bytes = _blocks[*index].bytes;
    if (size > bytes.size() - offset)
        return std::unexpected(ExtensionError::Trapped);
    return std::span { bytes }.subspan(offset, size);
}

Result<Address> PreparedLowering::allocate(uint32_t size, uint32_t alignment)
{
    if (!std::has_single_bit(alignment))
        return std::unexpected(ExtensionError::Trapped);
    // One byte apart at least, so that no two blocks start at one address, whatever their sizes.
    auto const end = uint64_t { _bases.back() } + std::max<std::size_t>(_blocks.back().bytes.size(), 1);
    auto const base = (end + alignment - 1) & ~uint64_t { alignment - 1 };
    if (base + size > std::numeric_limits<Address>::max())
        return std::unexpected(ExtensionError::OutOfMemory);
    _bases.push_back(static_cast<Address>(base));
    _blocks.push_back(wasm::PreparedBlock { .alignment = alignment, .bytes = std::vector<std::byte>(size) });
    return static_cast<Address>(base);
}

Result<void> PreparedLowering::storeAddress(Address at, Address address)
{
    auto const holder = blockAt(at);
    auto const target = std::ranges::find(_bases, address);
    // An address stored is that of a block's start, or of no block at all (empty contents); one into a
    // block's middle, or into the root, which is not allocated, is no address lowering makes.
    if (target == _bases.begin() || (target == _bases.end() && blockAt(address)))
        return std::unexpected(ExtensionError::Trapped);
    if (target == _bases.end() || !holder)
        return IGuestMemory::storeAddress(at, address);
    return writable(at, 4).transform([&](std::span<std::byte>) {
        _addresses.push_back(
            wasm::PreparedAddress { .block = static_cast<uint32_t>(*holder),
                                    .offset = at - _bases[*holder],
                                    .target = static_cast<uint32_t>(std::distance(_bases.begin(), target)) });
    });
}

Result<void> PreparedLowering::chargeLift(uint64_t /*bytes*/)
{
    return {};
}

wasm::PreparedResult PreparedLowering::take(wasm::ExportFunction allocator)
{
    _bases.clear();
    return wasm::PreparedResult { .allocator = allocator,
                                  .blocks = std::exchange(_blocks, {}),
                                  .addresses = std::exchange(_addresses, {}) };
}

} // namespace vtextension::abi
