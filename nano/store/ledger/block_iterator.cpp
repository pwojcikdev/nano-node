#include <nano/lib/assert.hpp>
#include <nano/lib/blocks.hpp>
#include <nano/store/db_val_templ.hpp>
#include <nano/store/ledger/block_iterator.hpp>

#include <algorithm>

nano::store::ledger::block_iterator::block_iterator (nano::store::iterator && rows) :
	iter{ std::move (rows) }
{
	load ();
}

nano::store::ledger::block_iterator::block_iterator (nano::store::iterator && index_a, position_reader reader_a) :
	iter{ std::move (index_a) },
	reader{ std::move (reader_a) }
{
	load ();
}

auto nano::store::ledger::block_iterator::operator++ () -> block_iterator &
{
	if (index + 1 < blocks.size ())
	{
		++index;
		return *this;
	}
	++iter;
	load ();
	index = 0;
	return *this;
}

auto nano::store::ledger::block_iterator::operator->() const -> const_pointer
{
	release_assert (!is_end ());
	return &blocks[index];
}

auto nano::store::ledger::block_iterator::operator* () const -> const_reference
{
	release_assert (!is_end ());
	return blocks[index];
}

bool nano::store::ledger::block_iterator::operator== (block_iterator const & other) const
{
	return iter == other.iter && index == other.index;
}

bool nano::store::ledger::block_iterator::is_end () const
{
	return iter.is_end ();
}

void nano::store::ledger::block_iterator::load ()
{
	blocks.clear ();
	if (iter.is_end ())
	{
		return;
	}
	auto const & [key, value] = *iter;
	if (!reader)
	{
		nano::store::db_val const key_val{ key };
		nano::store::db_val const value_val{ value };
		blocks.emplace_back (static_cast<nano::block_hash> (key_val), static_cast<nano::store::block_w_sideband> (value_val));
		return;
	}

	// An index row lists the positions of every block sharing its hash prefix
	release_assert (value.size () % block_position::size == 0 && !value.empty ());
	for (size_t offset = 0; offset < value.size (); offset += block_position::size)
	{
		auto const position = block_position::from_bytes (value.subspan (offset).first<block_position::size> ());
		auto const block = reader (position);
		release_assert (block != nullptr, "the hash index names a position without a block");
		blocks.emplace_back (block->hash (), nano::store::block_w_sideband{ block, block->sideband () });
	}
	std::sort (blocks.begin (), blocks.end (), [] (value_type const & first, value_type const & second) {
		return first.first < second.first;
	});
}
