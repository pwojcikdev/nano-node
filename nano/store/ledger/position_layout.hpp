#pragma once

#include <nano/lib/fwd.hpp>
#include <nano/lib/numbers.hpp>
#include <nano/store/fwd.hpp>

#include <array>
#include <cstdint>
#include <memory>
#include <optional>
#include <span>
#include <vector>

namespace nano::store::ledger
{
class block_iterator;

// Where a block is stored: the ordinal of its account and its height in the account's chain
struct block_position
{
	static constexpr size_t size = 10;
	static constexpr uint64_t max_ordinal = (uint64_t{ 1 } << 40) - 1;
	static constexpr uint64_t max_height = (uint64_t{ 1 } << 40) - 1;

	uint64_t ordinal{ 0 };
	uint64_t height{ 0 };

	bool operator== (block_position const &) const = default;

	// Ordinal then height, five big endian bytes each, so positions sort by account and then by height
	[[nodiscard]] std::array<uint8_t, size> bytes () const;
	[[nodiscard]] static block_position from_bytes (std::span<uint8_t const, size>);
};

/**
 * Block layout that keys blocks by account ordinal and height, so the blocks of one account are stored next to each other.
 * A block is found by hash through an index from the first bytes of the hash to the positions of the blocks sharing them.
 * The successor of a block is the block at the next height and has no row of its own.
 */
class position_layout final
{
public:
	// Leading hash bytes the index is keyed by
	static constexpr size_t hash_prefix_size = 8;

	explicit position_layout (nano::store::backend &);

	// Switches the layout on, the tables of the layout must be open
	void enable ();
	[[nodiscard]] bool enabled () const;

	// Stores the block after its predecessor, or as the first block of a new account
	void put (nano::store::write_transaction const &, nano::block_hash const &, nano::block const &);
	// Block with its sideband, nullptr when the hash is not stored
	[[nodiscard]] std::shared_ptr<nano::block> get (nano::store::transaction const &, nano::block_hash const &) const;
	// Removes the block, a hash that is not stored is left alone
	void del (nano::store::write_transaction const &, nano::block_hash const &);
	// Hash of the block at the next height of the same account, nullopt when the hash is not stored or is the last of its account
	[[nodiscard]] std::optional<nano::block_hash> successor (nano::store::transaction const &, nano::block_hash const &) const;
	[[nodiscard]] uint64_t count (nano::store::transaction const &) const;

	// Iterates every block in hash order, each step reads one block from wherever its account is stored
	[[nodiscard]] block_iterator begin (nano::store::transaction const &) const;
	// Starts at the first block whose hash is not below the given one
	[[nodiscard]] block_iterator begin (nano::store::transaction const &, nano::block_hash const &) const;
	[[nodiscard]] block_iterator end (nano::store::transaction const &) const;

	// Index value holding the given positions
	[[nodiscard]] static std::vector<uint8_t> index_value (std::span<block_position const>);
	// Leading bytes of the hash that key the index
	[[nodiscard]] static std::array<uint8_t, hash_prefix_size> hash_prefix (nano::block_hash const &);

private:
	// A stored block together with where it is stored
	struct located_block
	{
		block_position position;
		std::shared_ptr<nano::block> block;
	};

	// Finds the block by hash, trying the position it was last seen at before the index
	[[nodiscard]] std::optional<located_block> locate (nano::store::transaction const &, nano::block_hash const &) const;
	// Block stored at the position, nullptr when the position is empty
	[[nodiscard]] std::shared_ptr<nano::block> read (nano::store::transaction const &, block_position const &) const;
	// Position a block that is not stored yet goes to: after its predecessor, or first in a chain of its own
	[[nodiscard]] block_position next_position (nano::store::transaction const &, nano::block const &) const;
	// Ordinal no stored block uses yet
	[[nodiscard]] uint64_t unused_ordinal (nano::store::transaction const &) const;
	// Positions the index holds for the prefix of the hash
	[[nodiscard]] std::vector<block_position> index_get (nano::store::transaction const &, nano::block_hash const &) const;
	void index_add (nano::store::write_transaction const &, nano::block_hash const &, block_position const &);
	void index_remove (nano::store::write_transaction const &, nano::block_hash const &, block_position const &);

private:
	nano::store::backend & backend;
	bool active{ false };
};
}
