#include <nano/lib/assert.hpp>
#include <nano/lib/blocks.hpp>
#include <nano/secure/ledger.hpp>
#include <nano/store/backend.hpp>
#include <nano/store/layout_migration.hpp>
#include <nano/store/ledger/block.hpp>
#include <nano/store/ledger/successor.hpp>
#include <nano/store/ledger_store.hpp>
#include <nano/store/meta.hpp>
#include <nano/store_bench/commands.hpp>

#include <iostream>
#include <random>

#include <fmt/format.h>
#include <unistd.h>

namespace
{
uint64_t directory_size (std::filesystem::path const & path)
{
	uint64_t result = 0;
	std::error_code error;
	for (auto const & entry : std::filesystem::recursive_directory_iterator{ path, error })
	{
		if (entry.is_regular_file (error))
		{
			result += entry.file_size (error);
		}
	}
	return result;
}
}

int nano::store_bench::run_migrate (migrate_options const & options)
{
	nano::logger logger;
	auto source = make_backend (options.source, logger);
	source->open (nano::store::ledger_store::schema_current, nano::store::open_mode::read_only);
	auto destination = make_backend (options.destination, logger);
	destination->open (nano::store::ledger_store::schema_current, nano::store::open_mode::read_write);

	nano::store::layout_migration_config config;
	config.layout = options.layout;
	config.scratch = options.scratch;
	config.threads = options.threads;
	config.sort_memory = options.sort_memory;
	config.compute_topology = options.compute_topology;

	auto const start = resource_usage::now ();
	auto const result = nano::store::migrate_block_layout (*source, *destination, config, logger);
	auto const migrated = resource_usage::now ();

	// Closing the destination and syncing sends everything still held back to the device
	destination.reset ();
	source.reset ();
	::sync ();
	auto const closed = resource_usage::now ();

	std::string steps;
	for (auto const & step : result.steps)
	{
		steps += fmt::format ("{}{{\"name\": \"{}\", \"seconds\": {:.3f}, \"entries\": {}, \"bytes\": {}}}", steps.empty () ? "" : ", ", step.name, step.duration.count () / 1000.0, step.entries, step.bytes);
	}
	auto const database_path = nano::store_bench::make_backend (options.destination, logger)->get_database_path ();
	std::cout << fmt::format ("RESULT {{\"command\": \"migrate\", \"layout\": \"{}\", \"blocks\": {}, \"accounts\": {}, \"destination_bytes\": {}, \"run\": {{{}}}, \"run_and_close\": {{{}}}, \"steps\": [{}]}}",
	nano::store::to_string (options.layout), result.blocks, result.accounts, std::filesystem::is_directory (database_path) ? directory_size (database_path) : std::filesystem::file_size (database_path), resource_delta::between (start, migrated).json (), resource_delta::between (start, closed).json (), steps)
			  << std::endl;
	return 0;
}

int nano::store_bench::run_info (ledger_location const & location)
{
	nano::logger logger;
	auto backend = make_backend (location, logger);
	backend->open (nano::store::ledger_store::schema_current, nano::store::open_mode::read_only);
	nano::store::meta_view meta{ *backend };
	auto const txn = backend->tx_begin_read ();

	std::string tables;
	uint64_t total = 0;
	for (auto const & definition : backend->get_schema ())
	{
		if (!backend->table_open (definition.table))
		{
			continue;
		}
		// Counting a large RocksDB table walks all of it, so only the engine's own figure is asked for there
		bool const cheap_count = backend->get_type () == nano::database_backend::lmdb;
		auto const entries = cheap_count ? backend->count (txn, definition.table) : 0;
		auto const bytes = backend->disk_usage (txn, definition.table);
		total += bytes;
		tables += fmt::format ("{}{{\"table\": \"{}\", \"entries\": {}, \"bytes\": {}}}", tables.empty () ? "" : ", ", definition.name, entries, bytes);
	}
	bool const positions = meta.get_flag (txn, nano::store::meta_key::position_block_layout_enabled);
	bool const topology = meta.get_flag (txn, nano::store::meta_key::topo_index_enabled);
	std::cout << fmt::format ("RESULT {{\"command\": \"info\", \"vendor\": \"{}\", \"version\": {}, \"layout\": \"{}\", \"topo_index\": {}, \"table_bytes\": {}, \"tables\": [{}]}}",
	backend->get_vendor (), backend->get_meta ().version, positions ? "position" : "hash", topology, total, tables)
			  << std::endl;
	return 0;
}

int nano::store_bench::run_verify (verify_options const & options)
{
	nano::network_params const params{ nano::get_active_network () };
	opened_ledger reference{ options.reference, params, {}, /* read_only */ true };
	opened_ledger ledger{ options.ledger, params, {}, /* read_only */ true };
	auto const reference_txn = reference.store->tx_begin_read ();
	auto const ledger_txn = ledger.store->tx_begin_read ();
	std::mt19937_64 rng{ options.seed };

	// Blocks at random points of the hash space must read the same from both ledgers, their successors too
	uint64_t compared = 0;
	uint64_t mismatches = 0;
	for (size_t sample = 0; sample < options.samples; ++sample)
	{
		nano::block_hash start;
		for (auto & qword : start.qwords)
		{
			qword = rng ();
		}
		auto it = reference.store->block.begin (reference_txn, start);
		if (it == reference.store->block.end (reference_txn))
		{
			continue;
		}
		auto const & hash = it->first;
		auto const expected = it->second.block;
		auto const actual = ledger.store->block.get (ledger_txn, hash);
		bool const same_topology = options.ignore_topology || (actual != nullptr && actual->sideband ().topo_height == expected->sideband ().topo_height);
		bool const same_time = options.ignore_timestamps || (actual != nullptr && actual->sideband ().timestamp == expected->sideband ().timestamp);
		bool const same_block = actual != nullptr && same_time && *actual == *expected && actual->sideband ().height == expected->sideband ().height && same_topology && actual->account () == expected->account ();
		bool const same_successor = reference.store->successor.get (reference_txn, hash) == ledger.store->successor.get (ledger_txn, hash);
		++compared;
		mismatches += (same_block && same_successor) ? 0 : 1;
	}

	std::cout << fmt::format ("RESULT {{\"command\": \"verify\", \"compared\": {}, \"mismatches\": {}, \"reference_blocks\": {}, \"ledger_blocks\": {}, \"reference_accounts\": {}, \"ledger_accounts\": {}}}",
	compared, mismatches, reference.ledger->block_count (), ledger.ledger->block_count (), reference.ledger->account_count (), ledger.ledger->account_count ())
			  << std::endl;
	return mismatches == 0 ? 0 : 1;
}
