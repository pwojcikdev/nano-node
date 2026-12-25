#include <nano/lib/assert.hpp>
#include <nano/lib/blocks.hpp>
#include <nano/store/backend.hpp>
#include <nano/store/ledger/block_iterator.hpp>
#include <nano/store/ledger/block_row.hpp>
#include <nano/store/ledger/position_layout.hpp>

#include <algorithm>
#include <cstring>

namespace
{
using nano::store::ledger::block_position;

// Positions of the blocks a thread touched last, each is only a guess until the block read there has the hash
class position_hints final
{
public:
	std::optional<block_position> find (void const * layout, nano::block_hash const & hash) const;
	void remember (void const * layout, nano::block_hash const & hash, block_position const & position);

private:
	struct entry
	{
		void const * layout{ nullptr };
		nano::block_hash hash{ 0 };
		block_position position{};
	};

	std::array<entry, 16> entries{};
	size_t next{ 0 };
};

std::optional<block_position> position_hints::find (void const * layout, nano::block_hash const & hash) const
{
	for (auto const & entry : entries)
	{
		if (entry.layout == layout && entry.hash == hash)
		{
			return entry.position;
		}
	}
	return std::nullopt;
}

void position_hints::remember (void const * layout, nano::block_hash const & hash, block_position const & position)
{
	for (auto & entry : entries)
	{
		if (entry.layout == layout && entry.hash == hash)
		{
			entry.position = position;
			return;
		}
	}
	entries[next] = { layout, hash, position };
	next = (next + 1) % entries.size ();
}

thread_local position_hints hints;

void write_uint40 (uint8_t * target, uint64_t value)
{
	for (size_t i = 0; i < 5; ++i)
	{
		target[i] = static_cast<uint8_t> (value >> (8 * (4 - i)));
	}
}

uint64_t read_uint40 (uint8_t const * source)
{
	uint64_t result = 0;
	for (size_t i = 0; i < 5; ++i)
	{
		result = (result << 8) | source[i];
	}
	return result;
}
}

/*
 * block_position
 */

auto nano::store::ledger::block_position::bytes () const -> std::array<uint8_t, size>
{
	release_assert (ordinal <= max_ordinal);
	release_assert (height <= max_height);
	std::array<uint8_t, size> result;
	write_uint40 (result.data (), ordinal);
	write_uint40 (result.data () + 5, height);
	return result;
}

auto nano::store::ledger::block_position::from_bytes (std::span<uint8_t const, size> bytes) -> block_position
{
	return { read_uint40 (bytes.data ()), read_uint40 (bytes.data () + 5) };
}

/*
 * position_layout
 */

nano::store::ledger::position_layout::position_layout (nano::store::backend & backend_a) :
	backend{ backend_a }
{
}

void nano::store::ledger::position_layout::enable ()
{
	active = true;
}

bool nano::store::ledger::position_layout::enabled () const
{
	return active;
}

void nano::store::ledger::position_layout::put (nano::store::write_transaction const & txn, nano::block_hash const & hash, nano::block const & block)
{
	auto const data = serialize_block_row (block);
	nano::store::db_val const value{ data.size (), data.data () };

	// A block that is already stored keeps its position, only its row is rewritten
	auto const existing = locate (txn, hash);
	auto const position = existing ? existing->position : next_position (txn, block);

	release_assert (existing || read (txn, position) == nullptr, "another block is stored where this block goes", hash.to_string ());

	auto const key = position.bytes ();
	auto const status = backend.put (txn, nano::store::table::chain_blocks, nano::store::db_val{ std::span<uint8_t const>{ key } }, value);
	backend.release_assert_success (status);

	if (!existing)
	{
		index_add (txn, hash, position);
		hints.remember (this, hash, position);
	}
}

std::shared_ptr<nano::block> nano::store::ledger::position_layout::get (nano::store::transaction const & txn, nano::block_hash const & hash) const
{
	auto const located = locate (txn, hash);
	return located ? located->block : nullptr;
}

void nano::store::ledger::position_layout::del (nano::store::write_transaction const & txn, nano::block_hash const & hash)
{
	auto const existing = locate (txn, hash);
	if (!existing)
	{
		return;
	}
	auto const key = existing->position.bytes ();
	auto const status = backend.del (txn, nano::store::table::chain_blocks, nano::store::db_val{ std::span<uint8_t const>{ key } });
	backend.release_assert_success (status);
	index_remove (txn, hash, existing->position);
}

std::optional<nano::block_hash> nano::store::ledger::position_layout::successor (nano::store::transaction const & txn, nano::block_hash const & hash) const
{
	auto const located = locate (txn, hash);
	if (!located)
	{
		return std::nullopt;
	}
	block_position const next{ located->position.ordinal, located->position.height + 1 };
	if (next.height > block_position::max_height)
	{
		return std::nullopt;
	}
	// The block one height up is the successor only when it names this block as its predecessor
	auto const block = read (txn, next);
	if (!block || block->previous () != hash)
	{
		return std::nullopt;
	}
	auto const result = block->hash ();
	hints.remember (this, result, next);
	return result;
}

uint64_t nano::store::ledger::position_layout::count (nano::store::transaction const & txn) const
{
	return backend.count (txn, nano::store::table::chain_blocks);
}

auto nano::store::ledger::position_layout::begin (nano::store::transaction const & txn) const -> block_iterator
{
	return block_iterator{ backend.begin (txn, nano::store::table::block_positions), [this, &txn] (block_position const & position) { return read (txn, position); } };
}

auto nano::store::ledger::position_layout::begin (nano::store::transaction const & txn, nano::block_hash const & hash) const -> block_iterator
{
	auto const prefix = hash_prefix (hash);
	block_iterator result{ backend.begin (txn, nano::store::table::block_positions, nano::store::db_val{ std::span<uint8_t const>{ prefix } }), [this, &txn] (block_position const & position) { return read (txn, position); } };

	// Blocks sharing the prefix of the hash can still sort below it
	while (!result.is_end () && result->first < hash)
	{
		++result;
	}
	return result;
}

auto nano::store::ledger::position_layout::end (nano::store::transaction const & txn) const -> block_iterator
{
	return block_iterator{ backend.end (txn, nano::store::table::block_positions), [this, &txn] (block_position const & position) { return read (txn, position); } };
}

std::vector<uint8_t> nano::store::ledger::position_layout::index_value (std::span<block_position const> positions)
{
	std::vector<uint8_t> result;
	result.reserve (positions.size () * block_position::size);
	for (auto const & position : positions)
	{
		auto const bytes = position.bytes ();
		result.insert (result.end (), bytes.begin (), bytes.end ());
	}
	return result;
}

auto nano::store::ledger::position_layout::hash_prefix (nano::block_hash const & hash) -> std::array<uint8_t, hash_prefix_size>
{
	std::array<uint8_t, hash_prefix_size> result;
	std::memcpy (result.data (), hash.bytes.data (), hash_prefix_size);
	return result;
}

auto nano::store::ledger::position_layout::locate (nano::store::transaction const & txn, nano::block_hash const & hash) const -> std::optional<located_block>
{
	// A block's predecessor is stored right below it, so finding a block tells where its predecessor should be
	auto const hint_predecessor = [this] (nano::block const & block, block_position const & position) {
		if (position.height > 1 && !block.previous ().is_zero ())
		{
			hints.remember (this, block.previous (), { position.ordinal, position.height - 1 });
		}
	};

	// A hinted position costs one read of a row that is usually next to the ones just touched
	auto const hinted = hints.find (this, hash);
	if (hinted)
	{
		auto block = read (txn, hinted.value ());
		if (block && block->hash () == hash)
		{
			hint_predecessor (*block, hinted.value ());
			return located_block{ hinted.value (), std::move (block) };
		}
	}

	// Blocks sharing the hash prefix are told apart by reading them
	for (auto const & candidate : index_get (txn, hash))
	{
		if (hinted && candidate == hinted.value ())
		{
			continue;
		}
		auto block = read (txn, candidate);
		if (block && block->hash () == hash)
		{
			hints.remember (this, hash, candidate);
			hint_predecessor (*block, candidate);
			return located_block{ candidate, std::move (block) };
		}
	}
	return std::nullopt;
}

std::shared_ptr<nano::block> nano::store::ledger::position_layout::read (nano::store::transaction const & txn, block_position const & position) const
{
	auto const key = position.bytes ();
	nano::store::db_val value;
	auto const status = backend.get (txn, nano::store::table::chain_blocks, nano::store::db_val{ std::span<uint8_t const>{ key } }, value);
	release_assert (backend.success (status) || backend.not_found (status), backend.error_string (status));
	if (!backend.success (status))
	{
		return nullptr;
	}
	return deserialize_block_row (value.span_view);
}

auto nano::store::ledger::position_layout::next_position (nano::store::transaction const & txn, nano::block const & block) const -> block_position
{
	auto const height = block.sideband ().height;

	// A block continues the chain of its predecessor when the predecessor is stored one height below in the same account
	if (!block.previous ().is_zero ())
	{
		auto const previous = locate (txn, block.previous ());
		if (previous && previous->position.height + 1 == height && previous->block->account () == block.account ())
		{
			return { previous->position.ordinal, height };
		}
	}

	// Any other block starts a chain of its own
	return { unused_ordinal (txn), height };
}

uint64_t nano::store::ledger::position_layout::unused_ordinal (nano::store::transaction const & txn) const
{
	// Ordinals are handed out in order, so the last stored block belongs to the highest one in use
	// It is read under the caller's transaction, which for a writer is the one that excludes every other writer
	auto last = backend.end (txn, nano::store::table::chain_blocks);
	--last;
	if (last.is_end ())
	{
		return 0;
	}
	auto const key = (*last).first;
	release_assert (key.size () == block_position::size);
	return block_position::from_bytes (key.first<block_position::size> ()).ordinal + 1;
}

auto nano::store::ledger::position_layout::index_get (nano::store::transaction const & txn, nano::block_hash const & hash) const -> std::vector<block_position>
{
	auto const prefix = hash_prefix (hash);
	nano::store::db_val value;
	auto const status = backend.get (txn, nano::store::table::block_positions, nano::store::db_val{ std::span<uint8_t const>{ prefix } }, value);
	release_assert (backend.success (status) || backend.not_found (status), backend.error_string (status));

	std::vector<block_position> result;
	if (backend.success (status))
	{
		auto const bytes = value.span_view;
		release_assert (bytes.size () % block_position::size == 0);
		result.reserve (bytes.size () / block_position::size);
		for (size_t offset = 0; offset < bytes.size (); offset += block_position::size)
		{
			result.push_back (block_position::from_bytes (bytes.subspan (offset).first<block_position::size> ()));
		}
	}
	return result;
}

void nano::store::ledger::position_layout::index_add (nano::store::write_transaction const & txn, nano::block_hash const & hash, block_position const & position)
{
	auto positions = index_get (txn, hash);
	if (std::find (positions.begin (), positions.end (), position) != positions.end ())
	{
		return;
	}
	positions.push_back (position);

	auto const prefix = hash_prefix (hash);
	auto const data = index_value (positions);
	auto const status = backend.put (txn, nano::store::table::block_positions, nano::store::db_val{ std::span<uint8_t const>{ prefix } }, nano::store::db_val{ data.size (), data.data () });
	backend.release_assert_success (status);
}

void nano::store::ledger::position_layout::index_remove (nano::store::write_transaction const & txn, nano::block_hash const & hash, block_position const & position)
{
	auto positions = index_get (txn, hash);
	std::erase (positions, position);

	auto const prefix = hash_prefix (hash);
	nano::store::db_val const key{ std::span<uint8_t const>{ prefix } };
	if (positions.empty ())
	{
		auto const status = backend.del (txn, nano::store::table::block_positions, key);
		backend.release_assert_success (status);
	}
	else
	{
		auto const data = index_value (positions);
		auto const status = backend.put (txn, nano::store::table::block_positions, key, nano::store::db_val{ data.size (), data.data () });
		backend.release_assert_success (status);
	}
}
