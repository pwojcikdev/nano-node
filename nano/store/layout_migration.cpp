#include <nano/lib/assert.hpp>
#include <nano/lib/block_sideband.hpp>
#include <nano/lib/block_type.hpp>
#include <nano/lib/blocks.hpp>
#include <nano/lib/common.hpp>
#include <nano/lib/external_sorter.hpp>
#include <nano/lib/logging.hpp>
#include <nano/store/backend.hpp>
#include <nano/store/layout_migration.hpp>
#include <nano/store/ledger/block_row.hpp>
#include <nano/store/ledger/position_layout.hpp>
#include <nano/store/ledger_store.hpp>
#include <nano/store/meta.hpp>

#include <algorithm>
#include <atomic>
#include <cstring>
#include <functional>
#include <limits>
#include <thread>
#include <vector>

namespace
{
using nano::store::ledger::block_position;
using nano::store::ledger::position_layout;

using entry_action = std::function<void (size_t thread, std::span<uint8_t const> key, std::span<uint8_t const> value)>;

// Measures one step of the migration and logs it when done
class step_timer final
{
public:
	step_timer (nano::store::layout_migration_result &, nano::logger &, std::string name);

	void add (std::span<uint8_t const> key, std::span<uint8_t const> value);
	void add (uint64_t entries, uint64_t bytes);
	void done ();

private:
	nano::store::layout_migration_result & result;
	nano::logger & logger;
	nano::store::layout_migration_step step;
	std::chrono::steady_clock::time_point const start{ std::chrono::steady_clock::now () };
};

step_timer::step_timer (nano::store::layout_migration_result & result_a, nano::logger & logger_a, std::string name) :
	result{ result_a },
	logger{ logger_a }
{
	step.name = std::move (name);
}

void step_timer::add (std::span<uint8_t const> key, std::span<uint8_t const> value)
{
	++step.entries;
	step.bytes += key.size () + value.size ();
}

void step_timer::add (uint64_t entries, uint64_t bytes)
{
	step.entries += entries;
	step.bytes += bytes;
}

void step_timer::done ()
{
	step.duration = std::chrono::duration_cast<std::chrono::milliseconds> (std::chrono::steady_clock::now () - start);
	logger.info (nano::log::type::migration, "{}: {} entries, {} MB in {:.1f} s", step.name, step.entries, step.bytes / (1024 * 1024), step.duration.count () / 1000.0);
	result.steps.push_back (step);
}

// First two key bytes as a number that orders like the bytes
uint32_t leading_bytes (std::span<uint8_t const> key)
{
	release_assert (key.size () >= 2, "keys shorter than two bytes cannot be read in parallel");
	return (static_cast<uint32_t> (key[0]) << 8) | key[1];
}

// Reads the whole table on several threads, each entry is handed to the action exactly once and in no particular order
void scan_parallel (nano::store::backend const & source, nano::store::table table, size_t threads, entry_action const & action)
{
	// The key space is cut by the first two key bytes into more ranges than threads, so uneven tables still spread over the threads
	constexpr uint32_t ranges = 4096;
	constexpr uint32_t range_width = 65536 / ranges;

	std::atomic<uint32_t> next_range{ 0 };
	std::vector<std::thread> workers;
	workers.reserve (threads);
	for (size_t thread = 0; thread < threads; ++thread)
	{
		workers.emplace_back ([&source, &action, &next_range, table, thread] {
			auto const txn = source.tx_begin_read ();
			auto const end = source.end (txn, table);
			for (auto range = next_range.fetch_add (1); range < ranges; range = next_range.fetch_add (1))
			{
				auto const first = range * range_width;
				auto const limit = first + range_width;
				std::array<uint8_t, 2> const start{ static_cast<uint8_t> (first >> 8), static_cast<uint8_t> (first & 0xff) };

				auto it = range == 0 ? source.begin (txn, table) : source.begin (txn, table, nano::store::db_val{ std::span<uint8_t const>{ start } });
				for (; it != end; ++it)
				{
					auto const & [key, value] = *it;
					if (leading_bytes (key) >= limit)
					{
						break;
					}
					action (thread, key, value);
				}
			}
		});
	}
	for (auto & worker : workers)
	{
		worker.join ();
	}
}

// One sort buffer per reading thread, sharing the memory the config allows
std::vector<std::unique_ptr<nano::external_sorter::writer>> make_writers (nano::external_sorter & sorter, nano::store::layout_migration_config const & config)
{
	auto const threads = std::max<size_t> (1, config.threads);
	auto const buffer_size = std::max<size_t> (config.sort_memory / threads, 1);
	std::vector<std::unique_ptr<nano::external_sorter::writer>> result;
	for (size_t thread = 0; thread < threads; ++thread)
	{
		result.push_back (std::make_unique<nano::external_sorter::writer> (sorter, buffer_size));
	}
	return result;
}

nano::store::db_val to_val (std::span<uint8_t const> bytes)
{
	return nano::store::db_val{ bytes };
}

// Copies a table as it is, loading the destination in key order
void copy_table (nano::store::backend & source, nano::store::backend & destination, nano::store::table table, nano::store::layout_migration_config const & config, nano::store::layout_migration_result & result, nano::logger & logger)
{
	auto const name = std::string{ nano::store::to_string (table) };

	// Reading an LMDB table in key order jumps all over the file, so a large one is read on several threads and sorted again
	bool sort = false;
	if (source.get_type () == nano::database_backend::lmdb)
	{
		auto const txn = source.tx_begin_read ();
		sort = source.count (txn, table) > config.sort_threshold;
	}

	if (sort)
	{
		nano::external_sorter sorter{ config.scratch / name };
		{
			step_timer timer{ result, logger, name + ": read and sort" };
			auto writers = make_writers (sorter, config);
			scan_parallel (source, table, writers.size (), [&writers] (size_t thread, std::span<uint8_t const> key, std::span<uint8_t const> value) {
				writers[thread]->add (key, value);
			});
			writers.clear ();
			timer.add (sorter.entries (), sorter.bytes ());
			timer.done ();
		}
		{
			step_timer timer{ result, logger, name + ": load" };
			auto writer = destination.bulk_load (table);
			sorter.merge ([&writer, &timer] (std::span<uint8_t const> key, std::span<uint8_t const> value) {
				writer->put (to_val (key), to_val (value));
				timer.add (key, value);
			});
			writer->finish ();
			timer.done ();
		}
	}
	else
	{
		step_timer timer{ result, logger, name + ": copy" };
		auto const txn = source.tx_begin_read ();
		auto writer = destination.bulk_load (table);
		for (auto it = source.begin (txn, table), end = source.end (txn, table); it != end; ++it)
		{
			auto const & [key, value] = *it;
			writer->put (to_val (key), to_val (value));
			timer.add (key, value);
		}
		writer->finish ();
		timer.done ();
	}
}

// A block as the chain sort carries it: keyed by account and height, with what the later steps need ahead of its row
struct chain_entry
{
	static constexpr size_t account_size = sizeof (nano::account);
	static constexpr size_t key_size = account_size + sizeof (uint64_t);
	static constexpr size_t hash_size = sizeof (nano::block_hash);
	static constexpr size_t header_size = 2 * hash_size;

	std::span<uint8_t const> account;
	uint64_t height;
	std::span<uint8_t const> hash;
	std::span<uint8_t const> source; // Hash of the send a receive block depends on, zeros for any other block
	std::span<uint8_t const> row;

	static chain_entry parse (std::span<uint8_t const> key, std::span<uint8_t const> value);
};

chain_entry chain_entry::parse (std::span<uint8_t const> key, std::span<uint8_t const> value)
{
	release_assert (key.size () == key_size && value.size () > header_size);
	uint64_t height = 0;
	for (size_t i = 0; i < sizeof (height); ++i)
	{
		height = (height << 8) | key[account_size + i];
	}
	return { key.first (account_size), height, value.first (hash_size), value.subspan (hash_size, hash_size), value.subspan (header_size) };
}

void write_uint64 (uint8_t * target, uint64_t value)
{
	for (size_t i = 0; i < sizeof (value); ++i)
	{
		target[i] = static_cast<uint8_t> (value >> (8 * (sizeof (value) - 1 - i)));
	}
}

uint64_t read_uint64 (uint8_t const * source)
{
	uint64_t result = 0;
	for (size_t i = 0; i < sizeof (result); ++i)
	{
		result = (result << 8) | source[i];
	}
	return result;
}

bool is_zero (std::span<uint8_t const> bytes)
{
	return std::all_of (bytes.begin (), bytes.end (), [] (uint8_t byte) { return byte == 0; });
}

// Tells when the walk over the sorted chains moves on to another account
class chain_walk final
{
public:
	// Takes the next block of the walk, true when it belongs to the same account as the block before it
	bool advance (chain_entry const & entry);

private:
	std::array<uint8_t, chain_entry::account_size> account{};
	uint64_t height{ 0 };
	bool started{ false };
};

bool chain_walk::advance (chain_entry const & entry)
{
	bool const same_account = started && std::memcmp (account.data (), entry.account.data (), account.size ()) == 0;
	if (same_account)
	{
		release_assert (entry.height > height, "two blocks of one account share a height");
	}
	else
	{
		std::memcpy (account.data (), entry.account.data (), account.size ());
		started = true;
	}
	height = entry.height;
	return same_account;
}

// Sorts every block of the source by account and height
void sort_chains (nano::store::backend & source, nano::external_sorter & chains, nano::store::layout_migration_config const & config, nano::store::layout_migration_result & result, nano::logger & logger)
{
	step_timer timer{ result, logger, "blocks: read and sort by account and height" };
	auto writers = make_writers (chains, config);
	scan_parallel (source, nano::store::table::blocks, writers.size (), [&writers] (size_t thread, std::span<uint8_t const> hash, std::span<uint8_t const> row) {
		release_assert (hash.size () == chain_entry::hash_size);
		auto const block = nano::store::ledger::deserialize_block_row (row);
		auto const account = block->account ();
		auto const dependency = block->dependencies ()[1];

		std::array<uint8_t, chain_entry::key_size> key;
		std::memcpy (key.data (), account.bytes.data (), chain_entry::account_size);
		write_uint64 (key.data () + chain_entry::account_size, block->sideband ().height);

		std::vector<uint8_t> value (chain_entry::header_size + row.size ());
		std::memcpy (value.data (), hash.data (), chain_entry::hash_size);
		std::memcpy (value.data () + chain_entry::hash_size, dependency.bytes.data (), chain_entry::hash_size);
		std::memcpy (value.data () + chain_entry::header_size, row.data (), row.size ());

		writers[thread]->add (key, value);
	});
	writers.clear ();
	timer.add (chains.entries (), chains.bytes ());
	timer.done ();
}

/*
 * Topology height of every block, indexed by the block's place in the sorted chains.
 * A block's height is one more than the highest of the blocks it depends on, its predecessor and the send it receives, and 1 without either.
 * The predecessor is the block one place before, the send is found by joining the sorted hashes of all blocks with the sorted send hashes the receives name.
 */
std::vector<uint32_t> compute_topology (nano::external_sorter const & chains, nano::store::layout_migration_config const & config, nano::store::layout_migration_result & result, nano::logger & logger)
{
	constexpr uint64_t none = std::numeric_limits<uint64_t>::max ();
	auto const count = chains.entries ();
	std::vector<uint64_t> send_of (count, none);
	std::vector<bool> follows (count, false);

	// Each block is numbered by its place, its hash and the send it names go to sorts of their own
	nano::external_sorter hashes{ config.scratch / "topology_hashes" };
	nano::external_sorter sends{ config.scratch / "topology_sends" };
	{
		step_timer timer{ result, logger, "topology: number the blocks" };
		auto const buffer_size = std::max<size_t> (config.sort_memory / 2, 1);
		nano::external_sorter::writer hash_writer{ hashes, buffer_size };
		nano::external_sorter::writer send_writer{ sends, buffer_size };
		chain_walk walk;
		uint64_t place = 0;
		uint64_t previous_height = 0;
		chains.merge ([&] (std::span<uint8_t const> key, std::span<uint8_t const> value) {
			auto const entry = chain_entry::parse (key, value);
			bool const same_account = walk.advance (entry);
			release_assert (entry.height == (same_account ? previous_height + 1 : 1), "an account is missing blocks, the topology of a pruned ledger cannot be computed");
			previous_height = entry.height;
			follows[place] = same_account;

			std::array<uint8_t, sizeof (uint64_t)> number;
			write_uint64 (number.data (), place);
			hash_writer.add (entry.hash, number);
			if (!is_zero (entry.source))
			{
				send_writer.add (entry.source, number);
			}
			++place;
			timer.add (1, 0);
		});
		timer.done ();
	}

	// Both sorts are in hash order, so one pass over them pairs every receive with its send
	{
		step_timer timer{ result, logger, "topology: find the sends" };
		nano::external_sorter::cursor hash_cursor{ hashes };
		nano::external_sorter::cursor send_cursor{ sends };
		bool more_hashes = hash_cursor.next ();
		while (send_cursor.next ())
		{
			auto const wanted = send_cursor.key ();
			while (more_hashes && std::memcmp (hash_cursor.key ().data (), wanted.data (), chain_entry::hash_size) < 0)
			{
				more_hashes = hash_cursor.next ();
			}
			release_assert (more_hashes && std::memcmp (hash_cursor.key ().data (), wanted.data (), chain_entry::hash_size) == 0, "a receive names a send the ledger does not hold, the topology of a pruned ledger cannot be computed");
			send_of[read_uint64 (send_cursor.value ().data ())] = read_uint64 (hash_cursor.value ().data ());
			timer.add (1, 0);
		}
		timer.done ();
	}

	// Heights are filled in dependencies first, with a stack of its own instead of recursion since chains run millions deep
	std::vector<uint32_t> heights (count, 0);
	{
		step_timer timer{ result, logger, "topology: compute the heights" };
		std::vector<uint64_t> waiting;
		for (uint64_t start = 0; start < count; ++start)
		{
			if (heights[start] != 0)
			{
				continue;
			}
			waiting.push_back (start);
			while (!waiting.empty ())
			{
				auto const place = waiting.back ();
				uint32_t height = 1;
				uint64_t unresolved = none;
				for (auto const dependency : { follows[place] ? place - 1 : none, send_of[place] })
				{
					if (dependency == none)
					{
						continue;
					}
					if (heights[dependency] == 0)
					{
						unresolved = dependency;
						break;
					}
					release_assert (heights[dependency] < std::numeric_limits<uint32_t>::max (), "topology height does not fit the width it is computed in");
					height = std::max (height, heights[dependency] + 1);
				}
				if (unresolved != none)
				{
					release_assert (waiting.size () <= count, "blocks depend on each other in a cycle");
					waiting.push_back (unresolved);
				}
				else
				{
					heights[place] = height;
					waiting.pop_back ();
				}
			}
		}
		timer.add (count, 0);
		timer.done ();
	}
	return heights;
}

// Overwrites the topology height in the sideband of a stored block row
void set_topology_height (std::vector<uint8_t> & row, uint64_t height)
{
	auto const type = static_cast<nano::block_type> (row[0]);
	auto const sideband_size = nano::block_sideband::size (type);
	size_t offset = 0;
	offset += nano::block_sideband::includes_account (type) ? sizeof (nano::account) : 0;
	offset += nano::block_sideband::includes_height (type) ? sizeof (uint64_t) : 0;
	offset += nano::block_sideband::includes_balance (type) ? sizeof (nano::amount) : 0;
	release_assert (row.size () >= sideband_size && sideband_size >= offset + sizeof (uint64_t));
	write_uint64 (row.data () + row.size () - sideband_size + offset, height);
}

// Writes the sorted blocks into the block tables of the destination's layout, and the topology index when heights were computed
void load_blocks (nano::external_sorter const & chains, std::vector<uint32_t> const & heights, nano::store::backend & destination, nano::store::layout_migration_config const & config, nano::store::layout_migration_result & result, nano::logger & logger)
{
	bool const positions = config.layout == nano::store::block_layout::position;
	bool const topology = !heights.empty ();
	auto const buffer_size = std::max<size_t> (config.sort_memory / 2, 1);

	// What cannot be written in account order is sorted again: the hash index, the topology index, and the blocks themselves for the hash layout
	nano::external_sorter by_hash{ config.scratch / (positions ? "block_positions" : "blocks") };
	nano::external_sorter by_topology{ config.scratch / "topology" };
	{
		step_timer timer{ result, logger, positions ? "chain_blocks: load" : "blocks: sort by hash" };
		nano::external_sorter::writer hash_writer{ by_hash, buffer_size };
		nano::external_sorter::writer topology_writer{ by_topology, buffer_size };
		auto writer = positions ? destination.bulk_load (nano::store::table::chain_blocks) : nullptr;

		chain_walk walk;
		uint64_t place = 0;
		uint64_t ordinal = 0;
		std::vector<uint8_t> row;
		chains.merge ([&] (std::span<uint8_t const> key, std::span<uint8_t const> value) {
			auto const entry = chain_entry::parse (key, value);
			bool const same_account = walk.advance (entry);
			ordinal += (same_account || place == 0) ? 0 : 1;

			row.assign (entry.row.begin (), entry.row.end ());
			if (topology)
			{
				set_topology_height (row, heights[place]);
				std::array<uint8_t, sizeof (uint64_t) + chain_entry::hash_size> topology_key;
				write_uint64 (topology_key.data (), heights[place]);
				std::memcpy (topology_key.data () + sizeof (uint64_t), entry.hash.data (), chain_entry::hash_size);
				topology_writer.add (topology_key, {});
			}

			if (positions)
			{
				auto const position = block_position{ ordinal, entry.height }.bytes ();
				writer->put (to_val (position), to_val (row));
				hash_writer.add (entry.hash.first (position_layout::hash_prefix_size), position);
				timer.add (position, row);
			}
			else
			{
				hash_writer.add (entry.hash, row);
				timer.add (entry.hash, row);
			}
			++place;
		});
		if (writer)
		{
			writer->finish ();
		}
		result.blocks = place;
		result.accounts = place == 0 ? 0 : ordinal + 1;
		timer.done ();
	}

	if (positions)
	{
		// The index holds one entry per hash prefix with the positions of every block sharing it
		step_timer timer{ result, logger, "block_positions: load" };
		auto writer = destination.bulk_load (nano::store::table::block_positions);
		std::vector<uint8_t> pending_key;
		std::vector<uint8_t> pending_value;
		auto const write_pending = [&] {
			if (!pending_key.empty ())
			{
				writer->put (to_val (pending_key), to_val (pending_value));
				timer.add (pending_key, pending_value);
			}
		};
		by_hash.merge ([&] (std::span<uint8_t const> key, std::span<uint8_t const> value) {
			bool const same_prefix = pending_key.size () == key.size () && std::memcmp (pending_key.data (), key.data (), key.size ()) == 0;
			if (!same_prefix)
			{
				write_pending ();
				pending_key.assign (key.begin (), key.end ());
				pending_value.clear ();
			}
			pending_value.insert (pending_value.end (), value.begin (), value.end ());
		});
		write_pending ();
		writer->finish ();
		timer.done ();
	}
	else
	{
		step_timer timer{ result, logger, "blocks: load" };
		auto writer = destination.bulk_load (nano::store::table::blocks);
		by_hash.merge ([&] (std::span<uint8_t const> key, std::span<uint8_t const> value) {
			writer->put (to_val (key), to_val (value));
			timer.add (key, value);
		});
		writer->finish ();
		timer.done ();
	}

	if (topology)
	{
		step_timer timer{ result, logger, "topology: load" };
		auto writer = destination.bulk_load (nano::store::table::topology);
		by_topology.merge ([&] (std::span<uint8_t const> key, std::span<uint8_t const> value) {
			writer->put (to_val (key), to_val (value));
			timer.add (key, value);
		});
		writer->finish ();
		timer.done ();
	}
}
}

auto nano::store::migrate_block_layout (nano::store::backend & source, nano::store::backend & destination, layout_migration_config const & config, nano::logger & logger) -> layout_migration_result
{
	release_assert (source.get_version (source.tx_begin_read ()) == nano::store::ledger_store::version_current, "the source ledger must be upgraded to the current version first");
	release_assert (destination.empty (destination.tx_begin_read ()), "the destination ledger must be empty");

	nano::store::meta_view source_meta{ source };
	bool const source_positions = source_meta.get_flag (source.tx_begin_read (), nano::store::meta_key::position_block_layout_enabled);
	bool const destination_positions = config.layout == nano::store::block_layout::position;
	release_assert (!source_positions || destination_positions, "a ledger in the position layout cannot be converted back");
	release_assert (!source_positions || !config.compute_topology, "the topology is computed from a ledger in the hash layout");
	release_assert (!config.compute_topology || !source_meta.get_flag (source.tx_begin_read (), nano::store::meta_key::pruning_enabled), "the topology of a pruned ledger cannot be computed");
	bool const convert = destination_positions && !source_positions;
	bool const rewrite = convert || config.compute_topology;

	logger.info (nano::log::type::migration, "Copying the ledger from {} to {} with blocks in the {} layout", source.get_database_path (), destination.get_database_path (), nano::store::to_string (config.layout));

	if (destination_positions)
	{
		destination.create_table (nano::store::table::chain_blocks);
		destination.create_table (nano::store::table::block_positions);
	}

	layout_migration_result result;
	for (auto const & definition : source.get_schema ())
	{
		auto const table = definition.table;
		if (!source.table_open (table) || table == nano::store::table::meta)
		{
			continue;
		}
		if (convert && table == nano::store::table::successor)
		{
			// The position layout keeps no successor rows
			continue;
		}
		if (config.compute_topology && table == nano::store::table::topology)
		{
			// Written with the blocks, from the heights computed for them
			continue;
		}
		if (rewrite && table == nano::store::table::blocks)
		{
			nano::external_sorter chains{ config.scratch / "chains" };
			sort_chains (source, chains, config, result, logger);
			auto const heights = config.compute_topology ? compute_topology (chains, config, result, logger) : std::vector<uint32_t>{};
			load_blocks (chains, heights, destination, config, result, logger);
			continue;
		}
		if (definition.kind == nano::store::table_kind::optional)
		{
			destination.create_table (table);
		}
		copy_table (source, destination, table, config, result, logger);
		if (table == nano::store::table::blocks || table == nano::store::table::chain_blocks)
		{
			result.blocks = result.steps.back ().entries;
		}
	}

	// The meta rows go last, so a destination that carries a version is a complete one
	{
		step_timer timer{ result, logger, "meta: copy" };
		auto const read_txn = source.tx_begin_read ();
		auto const write_txn = destination.tx_begin_write ();
		for (auto it = source.begin (read_txn, nano::store::table::meta), end = source.end (read_txn, nano::store::table::meta); it != end; ++it)
		{
			auto const & [key, value] = *it;
			auto const status = destination.put (write_txn, nano::store::table::meta, to_val (key), to_val (value));
			destination.release_assert_success (status);
			timer.add (key, value);
		}
		nano::store::meta_view destination_meta{ destination };
		if (destination_positions)
		{
			destination_meta.put_flag (write_txn, nano::store::meta_key::position_block_layout_enabled, true);
		}
		if (config.compute_topology)
		{
			destination_meta.put_flag (write_txn, nano::store::meta_key::topo_index_enabled, true);
		}
		timer.done ();
	}

	return result;
}
