#include <nano/lib/assert.hpp>
#include <nano/lib/blocks.hpp>
#include <nano/lib/signature_verifier.hpp>
#include <nano/messages/asc_pull.hpp>
#include <nano/secure/ledger.hpp>
#include <nano/secure/ledger_set_any.hpp>
#include <nano/secure/ledger_set_cemented.hpp>
#include <nano/store/ledger/account.hpp>
#include <nano/store/ledger/block.hpp>
#include <nano/store/ledger/confirmation_height.hpp>
#include <nano/store/ledger/successor.hpp>
#include <nano/store/ledger_store.hpp>
#include <nano/store_bench/commands.hpp>

#include <algorithm>
#include <atomic>
#include <fstream>
#include <iostream>
#include <map>
#include <thread>

#include <fmt/format.h>
#include <unistd.h>

namespace
{
using nano::store_bench::resource_delta;
using nano::store_bench::resource_usage;

// Collects progress readings and prints them as the workload goes
class progress_log final
{
public:
	progress_log (std::string name, size_t interval);

	// Called with the number of items done so far, takes a reading whenever another interval is complete
	void update (uint64_t done);
	// Readings so far as a JSON array
	std::string json () const;

private:
	std::string const name;
	size_t const interval;
	resource_usage last{ resource_usage::now () };
	uint64_t last_done{ 0 };
	std::vector<std::string> readings;
};

progress_log::progress_log (std::string name_a, size_t interval_a) :
	name{ std::move (name_a) },
	interval{ std::max<size_t> (1, interval_a) }
{
}

void progress_log::update (uint64_t done)
{
	if (done / interval == last_done / interval)
	{
		return;
	}
	auto const now = resource_usage::now ();
	auto const delta = resource_delta::between (last, now);
	auto const items = done - last_done;
	std::cerr << fmt::format ("{}: {} done, {:.0f}/s, {:.1f} MB read, {:.1f} MB written, cache {:.1f} GB", name, done, items / std::max (delta.seconds, 1e-9), delta.storage_read_bytes / 1048576.0, delta.storage_write_bytes / 1048576.0, delta.file_cache_bytes / 1073741824.0) << std::endl;
	readings.push_back (fmt::format ("{{\"done\": {}, \"items\": {}, {}}}", done, items, delta.json ()));
	last = now;
	last_done = done;
}

std::string progress_log::json () const
{
	std::string result = "[";
	for (size_t index = 0; index < readings.size (); ++index)
	{
		result += (index == 0 ? "" : ", ") + readings[index];
	}
	return result + "]";
}

std::vector<nano::store_bench::request> read_requests (std::filesystem::path const & path)
{
	std::ifstream file{ path, std::ios::binary };
	release_assert (file.is_open (), "request file could not be opened", path.string ());
	uint64_t count{ 0 };
	file.read (reinterpret_cast<char *> (&count), sizeof (count));
	std::vector<nano::store_bench::request> result (count);
	for (auto & request : result)
	{
		file.read (reinterpret_cast<char *> (&request.kind), sizeof (request.kind));
		file.read (reinterpret_cast<char *> (request.start.bytes.data ()), request.start.bytes.size ());
	}
	release_assert (file.good (), "request file is truncated", path.string ());
	return result;
}

// Up to `count` blocks from the start block on, following successors as the bootstrap server does
size_t pull_chain (nano::ledger & ledger, nano::secure::transaction const & txn, nano::block_hash const & start, size_t count)
{
	size_t result = 0;
	auto current = ledger.any.block_get (txn, start);
	while (current && result < count)
	{
		++result;
		auto const successor = ledger.store.successor.get (txn, current->hash ());
		current = successor ? ledger.any.block_get (txn, successor.value ()) : nullptr;
	}
	return result;
}

// Answers one request with the lookups the bootstrap server makes for it, returns the number of blocks the answer holds
size_t answer (nano::ledger & ledger, nano::secure::transaction const & txn, nano::store_bench::request const & request)
{
	constexpr auto max_blocks = nano::messages::asc_pull_ack::blocks_payload::max_blocks;
	switch (request.kind)
	{
		case nano::store_bench::request_kind::account_blocks:
		{
			auto const info = ledger.any.account_get (txn, nano::account{ request.start });
			return info ? pull_chain (ledger, txn, info->open_block, max_blocks) : 0;
		}
		case nano::store_bench::request_kind::chain_blocks:
		{
			auto const hash = nano::block_hash{ request.start };
			return ledger.any.block_exists (txn, hash) ? pull_chain (ledger, txn, hash, max_blocks) : 0;
		}
		case nano::store_bench::request_kind::single_block:
		{
			return ledger.any.block_get (txn, nano::block_hash{ request.start }) ? 1 : 0;
		}
		case nano::store_bench::request_kind::block_account:
		{
			auto const account = ledger.any.block_account (txn, nano::block_hash{ request.start }).value_or (0);
			auto const info = ledger.any.account_get (txn, account);
			if (info)
			{
				[[maybe_unused]] auto const cemented = ledger.store.confirmation_height.get (txn, account);
			}
			return info ? 1 : 0;
		}
	}
	return 0;
}

std::string_view to_name (nano::store_bench::request_kind kind)
{
	switch (kind)
	{
		case nano::store_bench::request_kind::account_blocks:
			return "account_blocks";
		case nano::store_bench::request_kind::chain_blocks:
			return "chain_blocks";
		case nano::store_bench::request_kind::single_block:
			return "single_block";
		case nano::store_bench::request_kind::block_account:
			return "block_account";
	}
	return "unknown";
}
}

int nano::store_bench::run_process (workload_options const & options)
{
	nano::network_params const params{ nano::get_active_network () };
	auto blocks = read_blocks (options.input);
	if (options.limit != 0 && blocks.size () > options.limit)
	{
		blocks.resize (options.limit);
	}

	auto const opening = resource_usage::now ();
	opened_ledger opened{ options.ledger, params, options.engine };
	auto & ledger = *opened.ledger;
	auto const blocks_before = ledger.block_count ();
	nano::signature_verifier verifier{ static_cast<unsigned> (options.threads) };
	verifier.start ();

	auto const start = resource_usage::now ();
	progress_log progress{ "process", options.interval };
	std::map<nano::block_status, uint64_t> results;
	double verify_seconds = 0;
	double ledger_seconds = 0;
	uint64_t done = 0;
	for (size_t offset = 0; offset < blocks.size (); offset += options.batch)
	{
		auto const end = std::min (blocks.size (), offset + options.batch);

		// Signers are resolved under a read transaction and the signatures verified ahead of the write transaction
		auto const verify_start = std::chrono::steady_clock::now ();
		std::vector<nano::signed_message> messages;
		std::vector<size_t> owners;
		{
			auto const txn = ledger.tx_begin_read ();
			for (auto index = offset; index < end; ++index)
			{
				if (auto const signer = ledger.block_signer (txn, *blocks[index]))
				{
					messages.push_back ({ .signer = signer.value (), .message = blocks[index]->hash (), .signature = blocks[index]->block_signature () });
					owners.push_back (index);
				}
			}
		}
		auto const verdicts = verifier.verify (messages);
		std::vector<std::optional<nano::signature_verification>> verification (end - offset);
		for (size_t index = 0; index < verdicts.size (); ++index)
		{
			verification[owners[index] - offset] = verdicts[index];
		}
		auto const ledger_start = std::chrono::steady_clock::now ();
		verify_seconds += std::chrono::duration<double> (ledger_start - verify_start).count ();

		// The batch is processed under one write transaction, which commits when it goes out of scope
		{
			auto txn = ledger.tx_begin_write (nano::store::writer::block_processor);
			for (auto index = offset; index < end; ++index)
			{
				txn.refresh_if_needed ();
				++results[ledger.process (txn, blocks[index], verification[index - offset])];
			}
			ledger.verify_consistency (txn);
		}
		ledger_seconds += std::chrono::duration<double> (std::chrono::steady_clock::now () - ledger_start).count ();

		done = end;
		progress.update (done);
	}
	auto const processed = resource_usage::now ();
	verifier.stop ();
	auto const blocks_after = ledger.block_count ();

	// Closing the ledger and syncing sends everything the engine and the page cache still hold back to the device
	opened.ledger.reset ();
	opened.store.reset ();
	::sync ();
	auto const closed = resource_usage::now ();

	std::string statuses = "{";
	for (auto const & [status, count] : results)
	{
		statuses += fmt::format ("{}\"{}\": {}", statuses.size () == 1 ? "" : ", ", nano::to_string (status), count);
	}
	statuses += "}";
	std::cout << fmt::format ("RESULT {{\"command\": \"process\", \"blocks\": {}, \"accepted\": {}, \"statuses\": {}, \"verify_seconds\": {:.3f}, \"ledger_seconds\": {:.3f}, \"open\": {{{}}}, \"run\": {{{}}}, \"run_and_close\": {{{}}}, \"progress\": {}}}",
	done, blocks_after - blocks_before, statuses, verify_seconds, ledger_seconds, resource_delta::between (opening, start).json (), resource_delta::between (start, processed).json (), resource_delta::between (start, closed).json (), progress.json ())
			  << std::endl;
	return 0;
}

int nano::store_bench::run_cement (workload_options const & options)
{
	nano::network_params const params{ nano::get_active_network () };
	auto blocks = read_blocks (options.input);
	if (options.limit != 0 && blocks.size () > options.limit)
	{
		blocks.resize (options.limit);
	}

	auto const opening = resource_usage::now ();
	opened_ledger opened{ options.ledger, params, options.engine };
	auto & ledger = *opened.ledger;
	auto const cemented_before = ledger.cemented_count ();

	auto const start = resource_usage::now ();
	progress_log progress{ "cement", options.interval };
	uint64_t done = 0;
	uint64_t missing = 0;
	for (size_t offset = 0; offset < blocks.size (); offset += options.batch)
	{
		auto const end = std::min (blocks.size (), offset + options.batch);

		// One write transaction per batch of targets, each target is cemented together with whatever it depends on
		{
			auto txn = ledger.tx_begin_write (nano::store::writer::confirmation_height);
			for (auto index = offset; index < end; ++index)
			{
				auto const hash = blocks[index]->hash ();
				bool cemented = false;
				while (!cemented)
				{
					txn.refresh_if_needed ();
					if (!ledger.any.block_exists (txn, hash))
					{
						++missing;
						break;
					}
					ledger.cement (txn, hash);
					cemented = ledger.cemented.block_exists (txn, hash);
				}
			}
		}

		done = end;
		progress.update (done);
	}
	auto const finished = resource_usage::now ();
	auto const cemented_after = ledger.cemented_count ();

	opened.ledger.reset ();
	opened.store.reset ();
	::sync ();
	auto const closed = resource_usage::now ();

	std::cout << fmt::format ("RESULT {{\"command\": \"cement\", \"targets\": {}, \"cemented\": {}, \"missing\": {}, \"open\": {{{}}}, \"run\": {{{}}}, \"run_and_close\": {{{}}}, \"progress\": {}}}",
	done, cemented_after - cemented_before, missing, resource_delta::between (opening, start).json (), resource_delta::between (start, finished).json (), resource_delta::between (start, closed).json (), progress.json ())
			  << std::endl;
	return 0;
}

int nano::store_bench::run_serve (workload_options const & options)
{
	nano::network_params const params{ nano::get_active_network () };
	auto const requests = read_requests (options.input);

	auto const opening = resource_usage::now ();
	opened_ledger opened{ options.ledger, params, options.engine, /* read_only */ true };
	auto & ledger = *opened.ledger;
	auto const opened_at = resource_usage::now ();

	// Each kind of request is its own phase, so the kinds can be told apart in the readings
	std::string phases;
	for (auto const kind : { request_kind::account_blocks, request_kind::chain_blocks, request_kind::single_block, request_kind::block_account })
	{
		std::vector<request> selected;
		for (auto const & request : requests)
		{
			if (request.kind == kind && (options.limit == 0 || selected.size () < options.limit))
			{
				selected.push_back (request);
			}
		}
		if (selected.empty () || (!options.kind.empty () && options.kind != to_name (kind)))
		{
			continue;
		}

		// Threads take batches of requests off a shared counter, each batch is answered under one read transaction
		std::atomic<size_t> next{ 0 };
		std::atomic<uint64_t> blocks_returned{ 0 };
		std::atomic<uint64_t> empty_answers{ 0 };
		std::vector<std::vector<uint64_t>> latencies (options.threads);
		auto const start = resource_usage::now ();
		std::vector<std::thread> workers;
		for (size_t thread = 0; thread < options.threads; ++thread)
		{
			workers.emplace_back ([&, thread] {
				for (auto offset = next.fetch_add (options.batch); offset < selected.size (); offset = next.fetch_add (options.batch))
				{
					auto const end = std::min (selected.size (), offset + options.batch);
					auto txn = ledger.tx_begin_read ();
					for (auto index = offset; index < end; ++index)
					{
						txn.refresh_if_needed ();
						auto const before = std::chrono::steady_clock::now ();
						auto const returned = answer (ledger, txn, selected[index]);
						auto const after = std::chrono::steady_clock::now ();
						latencies[thread].push_back (static_cast<uint64_t> (std::chrono::duration_cast<std::chrono::microseconds> (after - before).count ()));
						blocks_returned += returned;
						empty_answers += returned == 0 ? 1 : 0;
					}
				}
			});
		}
		for (auto & worker : workers)
		{
			worker.join ();
		}
		auto const finish = resource_usage::now ();

		std::vector<uint64_t> all;
		for (auto const & thread_latencies : latencies)
		{
			all.insert (all.end (), thread_latencies.begin (), thread_latencies.end ());
		}
		std::sort (all.begin (), all.end ());
		auto const delta = resource_delta::between (start, finish);
		std::cerr << fmt::format ("serve {}: {} requests, {} blocks, {:.0f} requests/s, {:.1f} MB read", to_name (kind), selected.size (), blocks_returned.load (), selected.size () / std::max (delta.seconds, 1e-9), delta.storage_read_bytes / 1048576.0) << std::endl;
		phases += fmt::format ("{}{{\"kind\": \"{}\", \"requests\": {}, \"blocks\": {}, \"empty\": {}, \"latency_us_p50\": {}, \"latency_us_p90\": {}, \"latency_us_p99\": {}, {}}}",
		phases.empty () ? "" : ", ", to_name (kind), selected.size (), blocks_returned.load (), empty_answers.load (), percentile (all, 0.5), percentile (all, 0.9), percentile (all, 0.99), delta.json ());
	}

	std::cout << fmt::format ("RESULT {{\"command\": \"serve\", \"threads\": {}, \"open\": {{{}}}, \"phases\": [{}]}}", options.threads, resource_delta::between (opening, opened_at).json (), phases) << std::endl;
	return 0;
}
