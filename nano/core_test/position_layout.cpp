#include <nano/lib/block_sideband.hpp>
#include <nano/lib/blockbuilders.hpp>
#include <nano/lib/blocks.hpp>
#include <nano/lib/files.hpp>
#include <nano/lib/keypair.hpp>
#include <nano/lib/numbers.hpp>
#include <nano/store/ledger/block.hpp>
#include <nano/store/ledger/position_layout.hpp>
#include <nano/store/ledger/successor.hpp>
#include <nano/store/ledger_store.hpp>
#include <nano/test_common/common.hpp>
#include <nano/test_common/make_store.hpp>
#include <nano/test_common/testutil.hpp>

#include <gtest/gtest.h>

#include <algorithm>
#include <thread>
#include <vector>

namespace
{
// Store whose blocks are kept in the position layout, a new one unless the path already holds a database
std::unique_ptr<nano::store::ledger_store> make_position_store (std::filesystem::path const & path)
{
	nano::store::ledger_store_params params;
	params.block_layout = nano::store::block_layout::position;
	return std::make_unique<nano::store::ledger_store> (nano::test::make_backend (path), nano::store::open_mode::read_write, nano::test::default_stats (), nano::test::default_logger (), params);
}

// Block of the account at the given height, `salt` tells blocks with the same predecessor apart
std::shared_ptr<nano::block> make_block (nano::keypair const & key, nano::block_hash const & previous, uint64_t height, uint64_t salt = 0)
{
	nano::block_builder builder;
	auto block = builder.state ()
				 .account (key.pub)
				 .previous (previous)
				 .representative (key.pub)
				 .balance (1000 + salt)
				 .link (0)
				 .sign (key.prv, key.pub)
				 .work (0)
				 .build ();
	block->sideband_set (nano::block_sideband{ key.pub, 1000 + salt, height, /* timestamp */ 0, nano::block_details{}, nano::epoch::epoch_0 });
	return block;
}

// Chain of `length` blocks of one account, each stored as it is made
std::vector<std::shared_ptr<nano::block>> put_chain (nano::store::ledger_store & store, nano::store::write_transaction const & txn, nano::keypair const & key, size_t length)
{
	std::vector<std::shared_ptr<nano::block>> result;
	nano::block_hash previous{ 0 };
	for (size_t height = 1; height <= length; ++height)
	{
		auto block = make_block (key, previous, height);
		store.block.put (txn, block->hash (), *block);
		previous = block->hash ();
		result.push_back (block);
	}
	return result;
}

// Raw row of the hash index that the hash falls under
std::vector<uint8_t> index_row (nano::store::ledger_store & store, nano::store::transaction const & txn, nano::block_hash const & hash)
{
	auto const prefix = nano::store::ledger::position_layout::hash_prefix (hash);
	nano::store::db_val value;
	auto const status = store.backend.get (txn, nano::store::table::block_positions, nano::store::db_val{ std::span<uint8_t const>{ prefix } }, value);
	if (!store.backend.success (status))
	{
		return {};
	}
	return { value.span_view.begin (), value.span_view.end () };
}
}

/*
 * Blocks of several accounts put in an interleaved order are found by hash with their sideband,
 * and each block's successor is the next block of its own account
 */
TEST (position_layout, chain_roundtrip)
{
	auto store = make_position_store (nano::unique_path ());
	ASSERT_EQ (nano::store::block_layout::position, store->get_block_layout ());

	// Two accounts grow in turns, so their blocks arrive interleaved
	nano::keypair key1, key2;
	std::vector<std::shared_ptr<nano::block>> chain1, chain2;
	{
		auto txn = store->tx_begin_write ();
		nano::block_hash previous1{ 0 }, previous2{ 0 };
		for (uint64_t height = 1; height <= 5; ++height)
		{
			chain1.push_back (make_block (key1, previous1, height));
			store->block.put (txn, chain1.back ()->hash (), *chain1.back ());
			previous1 = chain1.back ()->hash ();

			chain2.push_back (make_block (key2, previous2, height));
			store->block.put (txn, chain2.back ()->hash (), *chain2.back ());
			previous2 = chain2.back ()->hash ();
		}
	}

	// Every block reads back equal, with the height it was stored at
	auto txn = store->tx_begin_read ();
	ASSERT_EQ (10, store->block.count (txn));
	for (auto const & chain : { chain1, chain2 })
	{
		for (size_t i = 0; i < chain.size (); ++i)
		{
			auto const read = store->block.get (txn, chain[i]->hash ());
			ASSERT_NE (nullptr, read);
			ASSERT_EQ (*chain[i], *read);
			ASSERT_EQ (i + 1, read->sideband ().height);
			ASSERT_TRUE (store->block.exists (txn, chain[i]->hash ()));
		}
	}

	// Successors follow each account's own chain and end at its last block
	for (auto const & chain : { chain1, chain2 })
	{
		for (size_t i = 0; i + 1 < chain.size (); ++i)
		{
			ASSERT_EQ (chain[i + 1]->hash (), store->successor.get (txn, chain[i]->hash ()));
		}
		ASSERT_FALSE (store->successor.get (txn, chain.back ()->hash ()).has_value ());
	}

	// A hash that was never stored is neither found nor has a successor
	nano::block_hash const unknown{ 12345 };
	ASSERT_EQ (nullptr, store->block.get (txn, unknown));
	ASSERT_FALSE (store->block.exists (txn, unknown));
	ASSERT_FALSE (store->successor.get (txn, unknown).has_value ());
}

/*
 * Removing the last block of an account leaves the rest of the chain intact,
 * and a different block stored in its place is the one found afterwards
 */
TEST (position_layout, replaced_head)
{
	auto store = make_position_store (nano::unique_path ());

	// A chain of three blocks
	nano::keypair key;
	auto txn = store->tx_begin_write ();
	auto const chain = put_chain (*store, txn, key, 3);

	// Removing the head ends the chain one block earlier
	store->block.del (txn, chain[2]->hash ());
	ASSERT_EQ (nullptr, store->block.get (txn, chain[2]->hash ()));
	ASSERT_FALSE (store->successor.get (txn, chain[1]->hash ()).has_value ());
	ASSERT_EQ (2, store->block.count (txn));
	ASSERT_TRUE (index_row (*store, txn, chain[2]->hash ()).empty ());

	// Removing a hash that is not stored changes nothing
	store->block.del (txn, chain[2]->hash ());
	ASSERT_EQ (2, store->block.count (txn));

	// A competing block takes the freed height, the removed one stays gone
	auto const replacement = make_block (key, chain[1]->hash (), /* height */ 3, /* salt */ 7);
	ASSERT_NE (chain[2]->hash (), replacement->hash ());
	store->block.put (txn, replacement->hash (), *replacement);
	ASSERT_EQ (replacement->hash (), store->successor.get (txn, chain[1]->hash ()));
	ASSERT_NE (nullptr, store->block.get (txn, replacement->hash ()));
	ASSERT_EQ (nullptr, store->block.get (txn, chain[2]->hash ()));
	ASSERT_EQ (3, store->block.count (txn));
}

/*
 * Storing a block again under its hash rewrites its row in place: the new sideband is read back,
 * the block count and the block's place in its chain stay as they were
 */
TEST (position_layout, rewrite_keeps_position)
{
	auto store = make_position_store (nano::unique_path ());

	// A chain of three blocks
	nano::keypair key;
	auto txn = store->tx_begin_write ();
	auto const chain = put_chain (*store, txn, key, 3);

	// The first and the middle block are stored again with another topology height
	for (auto const index : { 0, 1 })
	{
		auto sideband = chain[index]->sideband ();
		sideband.topo_height = 42 + index;
		chain[index]->sideband_set (sideband);
		store->block.put (txn, chain[index]->hash (), *chain[index]);
	}

	// The rewritten sidebands are read back and the chain is unchanged
	ASSERT_EQ (3, store->block.count (txn));
	ASSERT_EQ (42, store->block.get (txn, chain[0]->hash ())->sideband ().topo_height);
	ASSERT_EQ (43, store->block.get (txn, chain[1]->hash ())->sideband ().topo_height);
	ASSERT_EQ (chain[1]->hash (), store->successor.get (txn, chain[0]->hash ()));
	ASSERT_EQ (chain[2]->hash (), store->successor.get (txn, chain[1]->hash ()));
}

/*
 * When two blocks share an index row, as blocks with the same leading hash bytes do,
 * each is still found by its full hash and removing one keeps the other's entry
 */
TEST (position_layout, shared_index_row)
{
	auto store = make_position_store (nano::unique_path ());

	// Two blocks of different accounts
	nano::keypair key1, key2;
	auto const block1 = make_block (key1, 0, /* height */ 1);
	auto const block2 = make_block (key2, 0, /* height */ 1);
	auto const prefix1 = nano::store::ledger::position_layout::hash_prefix (block1->hash ());
	{
		auto txn = store->tx_begin_write ();
		store->block.put (txn, block1->hash (), *block1);
		store->block.put (txn, block2->hash (), *block2);

		// The index row of the first block is made to list the second block's position ahead of its own
		auto const row1 = index_row (*store, txn, block1->hash ());
		auto row = index_row (*store, txn, block2->hash ());
		ASSERT_EQ (nano::store::ledger::block_position::size, row1.size ());
		ASSERT_EQ (nano::store::ledger::block_position::size, row.size ());
		row.insert (row.end (), row1.begin (), row1.end ());
		auto const status = store->backend.put (txn, nano::store::table::block_positions, nano::store::db_val{ std::span<uint8_t const>{ prefix1 } }, nano::store::db_val{ row.size (), row.data () });
		ASSERT_TRUE (store->backend.success (status));
	}

	// A thread that has seen neither block goes through the index and still finds each by its full hash
	std::thread reader{ [&store, &block1, &block2] {
		auto txn = store->tx_begin_read ();
		auto const read1 = store->block.get (txn, block1->hash ());
		auto const read2 = store->block.get (txn, block2->hash ());
		ASSERT_NE (nullptr, read1);
		ASSERT_NE (nullptr, read2);
		ASSERT_EQ (*block1, *read1);
		ASSERT_EQ (*block2, *read2);
	} };
	reader.join ();

	// Removing the first block leaves the other position in the shared row
	{
		auto txn = store->tx_begin_write ();
		store->block.del (txn, block1->hash ());
		ASSERT_EQ (index_row (*store, txn, block2->hash ()), index_row (*store, txn, block1->hash ()));
		ASSERT_EQ (nullptr, store->block.get (txn, block1->hash ()));
		ASSERT_NE (nullptr, store->block.get (txn, block2->hash ()));
	}
}

/*
 * A reopened database keeps its layout and gives a new account a place of its own,
 * so the blocks stored before stay where they were
 */
TEST (position_layout, reopen_keeps_chains_apart)
{
	auto const path = nano::unique_path ();

	// One account is stored, then the database is closed
	nano::keypair key1, key2;
	std::vector<std::shared_ptr<nano::block>> chain1;
	{
		auto store = make_position_store (path);
		auto txn = store->tx_begin_write ();
		chain1 = put_chain (*store, txn, key1, 3);
	}

	// Reopened without asking for a layout, the database is still in the position layout
	auto store = nano::test::make_store (path);
	ASSERT_EQ (nano::store::block_layout::position, store->get_block_layout ());

	// A second account stored after the reopen does not displace the first
	auto txn = store->tx_begin_write ();
	auto const chain2 = put_chain (*store, txn, key2, 2);
	ASSERT_EQ (5, store->block.count (txn));
	for (auto const & block : chain1)
	{
		auto const read = store->block.get (txn, block->hash ());
		ASSERT_NE (nullptr, read);
		ASSERT_EQ (*block, *read);
	}
	ASSERT_EQ (chain1[1]->hash (), store->successor.get (txn, chain1[0]->hash ()));
	ASSERT_EQ (chain2[1]->hash (), store->successor.get (txn, chain2[0]->hash ()));
	ASSERT_FALSE (store->successor.get (txn, chain1[2]->hash ()).has_value ());
}

/*
 * Iterating the blocks visits each one once in ascending hash order,
 * and starting from a hash begins at the first block not below it
 */
TEST (position_layout, hash_order_iteration)
{
	auto store = make_position_store (nano::unique_path ());

	// Blocks of three accounts
	std::vector<nano::block_hash> hashes;
	{
		auto txn = store->tx_begin_write ();
		for (auto i = 0; i < 3; ++i)
		{
			for (auto const & block : put_chain (*store, txn, nano::keypair{}, 4))
			{
				hashes.push_back (block->hash ());
			}
		}
	}
	std::sort (hashes.begin (), hashes.end ());

	// A full iteration gives every hash in order, each with its block
	auto txn = store->tx_begin_read ();
	std::vector<nano::block_hash> visited;
	for (auto it = store->block.begin (txn), end = store->block.end (txn); it != end; ++it)
	{
		ASSERT_EQ (it->first, it->second.block->hash ());
		visited.push_back (it->first);
	}
	ASSERT_EQ (hashes, visited);

	// Starting from a stored hash begins there, starting just above it begins at the next one
	auto const from_fifth = store->block.begin (txn, hashes[5]);
	ASSERT_EQ (hashes[5], from_fifth->first);
	auto const above_fifth = store->block.begin (txn, nano::block_hash{ hashes[5].number () + 1 });
	ASSERT_EQ (hashes[6], above_fifth->first);

	// Starting above the last hash is the end
	auto const past_last = store->block.begin (txn, nano::block_hash{ hashes.back ().number () + 1 });
	ASSERT_TRUE (past_last == store->block.end (txn));
}
