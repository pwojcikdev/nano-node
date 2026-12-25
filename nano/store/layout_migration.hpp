#pragma once

#include <nano/lib/fwd.hpp>
#include <nano/store/common.hpp>
#include <nano/store/fwd.hpp>

#include <chrono>
#include <cstdint>
#include <deque>
#include <filesystem>
#include <string>

namespace nano::store
{
// Settings of a block layout migration
struct layout_migration_config
{
	nano::store::block_layout layout{ nano::store::block_layout::position }; // Layout the destination holds its blocks in
	std::filesystem::path scratch; // Directory for the sort runs, removed again at the end
	size_t threads{ 8 }; // Threads reading the source
	size_t sort_memory{ 2ULL * 1024 * 1024 * 1024 }; // Bytes of entries held in memory while sorting, across all threads
	uint64_t sort_threshold{ 1'000'000 }; // Tables with more entries than this are read in parallel and sorted, smaller ones are read in key order
	bool compute_topology{ false }; // Derives every block's topology height and the topology index from the blocks instead of copying what the source has
};

// What one step of a migration did
struct layout_migration_step
{
	std::string name;
	std::chrono::milliseconds duration{ 0 };
	uint64_t entries{ 0 };
	uint64_t bytes{ 0 }; // Key and value bytes written
};

// Outcome of a migration
struct layout_migration_result
{
	std::deque<layout_migration_step> steps;
	uint64_t blocks{ 0 };
	uint64_t accounts{ 0 }; // Account chains the blocks were grouped into, zero when the blocks were copied as they are
};

/**
 * Copies the ledger held by `source` into the empty `destination`, loading every table in key order.
 * The blocks are written in the layout the config asks for; a source in the position layout can only be copied to that same layout.
 * Computing the topology needs a source in the hash layout that was never pruned, and memory for twelve bytes per block.
 * Both backends must be open with the current ledger schema, the source at the current version.
 */
layout_migration_result migrate_block_layout (nano::store::backend & source, nano::store::backend & destination, layout_migration_config const &, nano::logger &);
}
