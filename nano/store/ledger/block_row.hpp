#pragma once

#include <nano/lib/fwd.hpp>

#include <cstdint>
#include <memory>
#include <span>
#include <vector>

namespace nano::store::ledger
{
// Bytes a block is stored as: the block followed by its sideband
std::vector<uint8_t> serialize_block_row (nano::block const &);

// Block with its sideband set, read back from the bytes it is stored as
std::shared_ptr<nano::block> deserialize_block_row (std::span<uint8_t const>);
}
