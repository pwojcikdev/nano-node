#pragma once

#include <cstdint>
#include <string_view>

namespace nano::store
{
enum class open_mode
{
	read_only,
	read_write,
	create,
};

std::string_view to_string (open_mode);

// How the store keys its blocks
enum class block_layout
{
	hash, // Blocks are keyed by hash, successors are rows of their own
	position, // Blocks are keyed by account ordinal and height, a hash prefix index finds them
};

std::string_view to_string (block_layout);

using ledger_version = uint64_t;
}