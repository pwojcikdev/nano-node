#include <nano/lib/blockbuilders.hpp>
#include <nano/lib/blocks.hpp>
#include <nano/lib/files.hpp>
#include <nano/lib/keypair.hpp>
#include <nano/lib/lmdbconfig.hpp>
#include <nano/lib/rocksdbconfig.hpp>
#include <nano/lib/work.hpp>
#include <nano/secure/ledger.hpp>
#include <nano/secure/ledger_set_any.hpp>
#include <nano/store/layout_migration.hpp>
#include <nano/store/ledger/account.hpp>
#include <nano/store/ledger/block.hpp>
#include <nano/store/ledger/successor.hpp>
#include <nano/store/ledger_store.hpp>
#include <nano/store/lmdb/backend_lmdb.hpp>
#include <nano/store/rocksdb/backend_rocksdb.hpp>
#include <nano/test_common/common.hpp>
#include <nano/test_common/ledger_context.hpp>
#include <nano/test_common/make_store.hpp>
#include <nano/test_common/testutil.hpp>

#include <gtest/gtest.h>

#include <map>
#include <vector>

namespace
{
enum class engine
{
	lmdb,
	rocksdb,
};

using table_rows = std::vector<std::pair<std::vector<uint8_t>, std::vector<uint8_t>>>;

std::unique_ptr<nano::store::backend> make_backend (engine kind, std::filesystem::path const & directory)
{
	if (kind == engine::lmdb)
	{
		return std::make_unique<nano::store::lmdb::backend_lmdb> (directory / "data.ldb", nano::lmdb_config{}, nano::test::default_logger ());
	}
	return std::make_unique<nano::store::rocksdb::backend_rocksdb> (directory / "rocksdb", nano::rocksdb_config{}, nano::test::default_logger ());
}

std::unique_ptr<nano::store::ledger_store> make_store (engine kind, std::filesystem::path const & directory)
{
	return std::make_unique<nano::store::ledger_store> (make_backend (kind, directory), nano::store::open_mode::read_write, nano::test::default_stats (), nano::test::default_logger (), nano::store::ledger_store_params{});
}

// Fills a new hash layout ledger at the directory with all the blocks but the last, a receive whose send so stays receivable, and cements the first half of them
void build_source (engine kind, std::filesystem::path const & directory, std::deque<std::shared_ptr<nano::block>> const & blocks, nano::ledger_options const & options = {})
{
	auto store = make_store (kind, directory);
	ASSERT_EQ (nano::store::block_layout::hash, store->get_block_layout ());
	nano::ledger ledger{ *store, nano::dev::network_params, nano::test::default_stats (), nano::test::default_logger (), options };
	auto txn = ledger.tx_begin_write ();
	for (size_t index = 0; index + 1 < blocks.size (); ++index)
	{
		ASSERT_EQ (nano::block_status::progress, ledger.process (txn, blocks[index]));
	}
	ledger.cement (txn, blocks[blocks.size () / 2]->hash ());
}

// Every row of the table in key order
table_rows read_table (nano::store::backend & backend, nano::store::table table)
{
	table_rows result;
	auto const txn = backend.tx_begin_read ();
	for (auto it = backend.begin (txn, table), end = backend.end (txn, table); it != end; ++it)
	{
		auto const & [key, value] = *it;
		result.emplace_back (std::vector<uint8_t>{ key.begin (), key.end () }, std::vector<uint8_t>{ value.begin (), value.end () });
	}
	return result;
}

// Copies the ledger at `from` into a new one at `to`, reading with two threads through buffers that only hold a few blocks
nano::store::layout_migration_result migrate (engine from_kind, std::filesystem::path const & from, engine to_kind, std::filesystem::path const & to, nano::store::block_layout layout, bool compute_topology = false)
{
	auto source = make_backend (from_kind, from);
	source->open (nano::store::ledger_store::schema_current, nano::store::open_mode::read_only);
	auto destination = make_backend (to_kind, to);
	destination->open (nano::store::ledger_store::schema_current, nano::store::open_mode::read_write);

	nano::store::layout_migration_config config;
	config.layout = layout;
	config.scratch = to / "scratch";
	config.threads = 2;
	config.sort_memory = 4096;
	config.sort_threshold = 0;
	config.compute_topology = compute_topology;
	return nano::store::migrate_block_layout (*source, *destination, config, nano::test::default_logger ());
}

// Migrates a ledger between the two engines into the position layout and checks the result block by block and table by table
void check_position_migration (engine from_kind, engine to_kind)
{
	// A ledger of several accounts with a few blocks each
	auto context = nano::test::ledger_diamond (4);
	auto const blocks = context.blocks ();
	auto const from = nano::unique_path ();
	auto const to = nano::unique_path ();
	build_source (from_kind, from, blocks);

	// The migration reports every block and one chain per account
	auto const result = migrate (from_kind, from, to_kind, to, nano::store::block_layout::position);
	ASSERT_EQ (blocks.size (), result.blocks);
	ASSERT_FALSE (result.steps.empty ());

	// The destination opens as a position layout ledger of the same version
	auto source = make_store (from_kind, from);
	auto destination = make_store (to_kind, to);
	ASSERT_EQ (nano::store::block_layout::position, destination->get_block_layout ());
	ASSERT_EQ (source->get_version (), destination->get_version ());
	{
		auto const source_txn = source->tx_begin_read ();
		auto const destination_txn = destination->tx_begin_read ();
		ASSERT_EQ (source->account.count (source_txn), result.accounts);
		ASSERT_EQ (source->block.count (source_txn), destination->block.count (destination_txn));

		// Every block is found by hash with the sideband it had, and has the successor it had
		for (auto it = source->block.begin (source_txn), end = source->block.end (source_txn); it != end; ++it)
		{
			auto const & hash = it->first;
			auto const migrated = destination->block.get (destination_txn, hash);
			ASSERT_NE (nullptr, migrated);
			ASSERT_EQ (*it->second.block, *migrated);
			ASSERT_EQ (it->second.sideband.height, migrated->sideband ().height);
			ASSERT_EQ (it->second.sideband.topo_height, migrated->sideband ().topo_height);
			ASSERT_EQ (it->second.sideband.timestamp, migrated->sideband ().timestamp);
			ASSERT_EQ (it->second.block->account (), migrated->account ());
			ASSERT_EQ (source->successor.get (source_txn, hash), destination->successor.get (destination_txn, hash));
		}
	}

	// The tables the layout does not change are copied row for row
	for (auto const table : { nano::store::table::accounts, nano::store::table::pending, nano::store::table::confirmation_height, nano::store::table::rep_weights, nano::store::table::topology })
	{
		auto const expected = read_table (source->backend, table);
		ASSERT_FALSE (expected.empty ());
		ASSERT_EQ (expected, read_table (destination->backend, table));
	}

	// The old block tables stay empty and the scratch files are gone
	ASSERT_TRUE (read_table (destination->backend, nano::store::table::blocks).empty ());
	ASSERT_TRUE (read_table (destination->backend, nano::store::table::successor).empty ());
	ASSERT_FALSE (std::filesystem::exists (to / "scratch" / "chain_blocks"));

	// The migrated ledger takes a new block on top of an old chain and gives it up again
	nano::ledger ledger{ *destination, nano::dev::network_params, nano::test::default_stats (), nano::test::default_logger () };
	auto txn = ledger.tx_begin_write ();
	auto const info = ledger.any.account_get (txn, nano::dev::genesis_key.pub);
	ASSERT_TRUE (info.has_value ());
	nano::keypair representative;
	nano::block_builder builder;
	auto change = builder.state ()
				  .account (nano::dev::genesis_key.pub)
				  .previous (info->head)
				  .representative (representative.pub)
				  .balance (info->balance)
				  .link (0)
				  .sign (nano::dev::genesis_key.prv, nano::dev::genesis_key.pub)
				  .work (*context.pool ().generate (info->head))
				  .build ();
	ASSERT_EQ (nano::block_status::progress, ledger.process (txn, change));
	ASSERT_EQ (change->hash (), destination->successor.get (txn, info->head));
	ASSERT_NE (nullptr, destination->block.get (txn, change->hash ()));
	ASSERT_FALSE (ledger.rollback (txn, change->hash ()));
	ASSERT_EQ (nullptr, destination->block.get (txn, change->hash ()));
	ASSERT_FALSE (destination->successor.get (txn, info->head).has_value ());
}
}

/*
 * An LMDB ledger migrated in place of its engine holds the same blocks, successors and tables in the position layout
 */
TEST (layout_migration, lmdb_to_lmdb)
{
	check_position_migration (engine::lmdb, engine::lmdb);
}

/*
 * An LMDB ledger migrated to RocksDB holds the same blocks, successors and tables in the position layout
 */
TEST (layout_migration, lmdb_to_rocksdb)
{
	check_position_migration (engine::lmdb, engine::rocksdb);
}

/*
 * A RocksDB ledger migrated in place of its engine holds the same blocks, successors and tables in the position layout
 */
TEST (layout_migration, rocksdb_to_rocksdb)
{
	check_position_migration (engine::rocksdb, engine::rocksdb);
}

/*
 * A RocksDB ledger migrated to LMDB holds the same blocks, successors and tables in the position layout
 */
TEST (layout_migration, rocksdb_to_lmdb)
{
	check_position_migration (engine::rocksdb, engine::lmdb);
}

/*
 * Asked for the hash layout, the migration is a plain sorted copy: every table of the destination equals the source's,
 * across engines too
 */
TEST (layout_migration, hash_layout_copy)
{
	// A ledger of several accounts on LMDB
	auto context = nano::test::ledger_diamond (4);
	auto const from = nano::unique_path ();
	auto const to = nano::unique_path ();
	build_source (engine::lmdb, from, context.blocks ());

	// Copied to RocksDB without changing the layout
	auto const result = migrate (engine::lmdb, from, engine::rocksdb, to, nano::store::block_layout::hash);
	ASSERT_EQ (0, result.accounts);

	// The destination is a hash layout ledger with identical tables, the block and successor tables included
	auto source = make_store (engine::lmdb, from);
	auto destination = make_store (engine::rocksdb, to);
	ASSERT_EQ (nano::store::block_layout::hash, destination->get_block_layout ());
	for (auto const table : { nano::store::table::blocks, nano::store::table::successor, nano::store::table::accounts, nano::store::table::pending, nano::store::table::confirmation_height, nano::store::table::rep_weights, nano::store::table::topology, nano::store::table::meta })
	{
		auto const expected = read_table (source->backend, table);
		ASSERT_FALSE (expected.empty ());
		ASSERT_EQ (expected, read_table (destination->backend, table));
	}
}

/*
 * A ledger already in the position layout is copied as it is, so a migrated ledger can be moved to the other engine
 */
TEST (layout_migration, position_layout_copy)
{
	// A ledger migrated to the position layout on LMDB
	auto context = nano::test::ledger_diamond (3);
	auto const original = nano::unique_path ();
	auto const migrated = nano::unique_path ();
	auto const copied = nano::unique_path ();
	build_source (engine::lmdb, original, context.blocks ());
	migrate (engine::lmdb, original, engine::lmdb, migrated, nano::store::block_layout::position);

	// Copied once more, to RocksDB
	migrate (engine::lmdb, migrated, engine::rocksdb, copied, nano::store::block_layout::position);

	// The copy is in the position layout and finds every block with its successor
	auto source = make_store (engine::lmdb, original);
	auto destination = make_store (engine::rocksdb, copied);
	ASSERT_EQ (nano::store::block_layout::position, destination->get_block_layout ());
	auto const source_txn = source->tx_begin_read ();
	auto const destination_txn = destination->tx_begin_read ();
	for (auto it = source->block.begin (source_txn), end = source->block.end (source_txn); it != end; ++it)
	{
		auto const copy = destination->block.get (destination_txn, it->first);
		ASSERT_NE (nullptr, copy);
		ASSERT_EQ (*it->second.block, *copy);
		ASSERT_EQ (source->successor.get (source_txn, it->first), destination->successor.get (destination_txn, it->first));
	}
}

/*
 * The topology the migration computes for a ledger kept without one equals what a ledger records when it indexes its blocks as it processes them,
 * in both layouts, and the migrated ledger goes on indexing new blocks
 */
TEST (layout_migration, computed_topology)
{
	// Accounts that depend on each other's sends, and one account that receives its own sends
	for (auto const & blocks : { nano::test::ledger_diamond (4).blocks (), nano::test::ledger_single_chain (6).blocks () })
	{
		// The same blocks processed with the topology index and without it
		auto const indexed = nano::unique_path ();
		auto const plain = nano::unique_path ();
		build_source (engine::lmdb, indexed, blocks);
		build_source (engine::rocksdb, plain, blocks, nano::ledger_options{ .enable_topo_index = false });

		for (auto const layout : { nano::store::block_layout::position, nano::store::block_layout::hash })
		{
			// The ledger without the index is migrated with the topology computed
			auto const to = nano::unique_path ();
			auto const result = migrate (engine::rocksdb, plain, engine::lmdb, to, layout, /* compute_topology */ true);
			ASSERT_EQ (blocks.size (), result.blocks);

			// Every block carries the height the indexing ledger gave it, and the topology table lists the same entries
			auto reference = make_store (engine::lmdb, indexed);
			auto unindexed = make_store (engine::rocksdb, plain);
			auto destination = make_store (engine::lmdb, to);
			ASSERT_EQ (layout, destination->get_block_layout ());
			ASSERT_TRUE (read_table (unindexed->backend, nano::store::table::topology).empty ());
			{
				auto const reference_txn = reference->tx_begin_read ();
				auto const destination_txn = destination->tx_begin_read ();
				for (auto it = reference->block.begin (reference_txn), end = reference->block.end (reference_txn); it != end; ++it)
				{
					auto const migrated = destination->block.get (destination_txn, it->first);
					ASSERT_NE (nullptr, migrated);
					ASSERT_NE (0, it->second.sideband.topo_height);
					ASSERT_EQ (it->second.sideband.topo_height, migrated->sideband ().topo_height);
					ASSERT_EQ (it->second.sideband.height, migrated->sideband ().height);
					ASSERT_EQ (*it->second.block, *migrated);
					ASSERT_EQ (reference->successor.get (reference_txn, it->first), destination->successor.get (destination_txn, it->first));
				}
			}
			auto const expected = read_table (reference->backend, nano::store::table::topology);
			ASSERT_EQ (blocks.size (), expected.size ());
			ASSERT_EQ (expected, read_table (destination->backend, nano::store::table::topology));

			// Opened as a ledger, the destination has the index switched on and extends it with the block left out before
			nano::ledger ledger{ *destination, nano::dev::network_params, nano::test::default_stats (), nano::test::default_logger () };
			ASSERT_TRUE (ledger.flags.topo_index);
			{
				auto txn = ledger.tx_begin_write ();
				ASSERT_EQ (nano::block_status::progress, ledger.process (txn, blocks.back ()));
				ASSERT_NE (0, destination->block.get (txn, blocks.back ()->hash ())->sideband ().topo_height);
			}
			ASSERT_EQ (blocks.size () + 1, read_table (destination->backend, nano::store::table::topology).size ());
		}
	}
}
