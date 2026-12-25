#include <nano/lib/assert.hpp>
#include <nano/lib/block_sideband.hpp>
#include <nano/lib/block_type.hpp>
#include <nano/lib/blockbuilders.hpp>
#include <nano/lib/blocks.hpp>
#include <nano/lib/keypair.hpp>
#include <nano/lib/work.hpp>
#include <nano/secure/ledger.hpp>
#include <nano/secure/ledger_set_any.hpp>
#include <nano/store/ledger/account.hpp>
#include <nano/store/ledger/block.hpp>
#include <nano/store/ledger/confirmation_height.hpp>
#include <nano/store/ledger_store.hpp>
#include <nano/store_bench/commands.hpp>

#include <algorithm>
#include <fstream>
#include <iostream>
#include <map>
#include <mutex>
#include <random>
#include <unordered_map>

#include <fmt/format.h>

namespace
{
// A block of the tail, as much of it as choosing and removing it needs
struct tail_block
{
	uint64_t timestamp;
	uint64_t height;
	nano::block_hash hash;
	nano::block_hash previous;
	nano::account account;
};

nano::uint256_union random_key (std::mt19937_64 & rng)
{
	nano::uint256_union result;
	for (auto & qword : result.qwords)
	{
		qword = rng ();
	}
	return result;
}
}

int nano::store_bench::run_generate (generate_options const & options)
{
	nano::network_params const params{ nano::network_type::nano_dev_network };
	opened_ledger opened{ options.ledger, params };
	auto & ledger = *opened.ledger;
	nano::network_constants network{ params.network };
	nano::work_pool pool{ network, std::numeric_limits<unsigned>::max () };
	std::mt19937_64 rng{ options.seed };

	// What the generator knows about an account without asking the ledger
	struct account_state
	{
		nano::keypair key;
		nano::block_hash head{ 0 };
		nano::uint128_t balance{ 0 };
		std::deque<std::pair<nano::block_hash, nano::uint128_t>> receivable;
	};
	std::vector<account_state> accounts (options.accounts + 1);
	accounts[0].key = nano::dev::genesis_key;
	accounts[0].head = params.ledger.genesis->hash ();
	accounts[0].balance = params.ledger.genesis_amount;

	// Random transfers between the accounts, each account receives what it was sent about half of the times it is picked
	size_t produced = 0;
	nano::block_builder builder;
	auto txn = ledger.tx_begin_write ();
	while (produced < options.blocks)
	{
		auto & account = accounts[rng () % accounts.size ()];
		bool const receive = !account.receivable.empty () && (account.balance == 0 || rng () % 2 == 0);
		std::shared_ptr<nano::block> block;
		if (receive)
		{
			auto const [source, amount] = account.receivable.front ();
			account.receivable.pop_front ();
			auto const root = account.head.is_zero () ? nano::root{ account.key.pub } : nano::root{ account.head };
			block = builder.state ()
					.account (account.key.pub)
					.previous (account.head)
					.representative (nano::dev::genesis_key.pub)
					.balance (account.balance + amount)
					.link (source)
					.sign (account.key.prv, account.key.pub)
					.work (*pool.generate (root))
					.build ();
			account.balance += amount;
		}
		else if (account.balance > 0)
		{
			auto & destination = accounts[rng () % accounts.size ()];
			auto const amount = std::max<nano::uint128_t> (1, account.balance / (2 + rng () % 1000));
			block = builder.state ()
					.account (account.key.pub)
					.previous (account.head)
					.representative (nano::dev::genesis_key.pub)
					.balance (account.balance - amount)
					.link (destination.key.pub)
					.sign (account.key.prv, account.key.pub)
					.work (*pool.generate (account.head))
					.build ();
			account.balance -= amount;
			destination.receivable.emplace_back (block->hash (), amount);
		}
		else
		{
			continue;
		}
		auto const status = ledger.process (txn, block);
		release_assert (status == nano::block_status::progress, "generated block was not accepted");
		account.head = block->hash ();
		++produced;
		if (produced % 1000 == 0)
		{
			txn.refresh ();
		}
	}

	// Everything is cemented, as in a ledger that has caught up with its network
	for (auto const & account : accounts)
	{
		if (!account.head.is_zero ())
		{
			while (ledger.block_uncemented (txn, account.head))
			{
				ledger.cement (txn, account.head);
			}
		}
	}

	std::cout << fmt::format ("RESULT {{\"command\": \"generate\", \"blocks\": {}, \"accounts\": {}}}", ledger.block_count (), ledger.account_count ()) << std::endl;
	return 0;
}

int nano::store_bench::run_tail (tail_options const & options)
{
	nano::network_params const params{ nano::get_active_network () };
	opened_ledger opened{ options.ledger, params };
	auto & ledger = *opened.ledger;
	auto & store = *opened.store;
	release_assert (store.get_block_layout () == nano::store::block_layout::hash, "the tail is taken from a ledger in the hash layout");
	auto const blocks_before = ledger.block_count ();

	// Blocks per minute of their local timestamp, which is when this ledger processed them
	std::map<uint64_t, uint64_t> per_minute;
	{
		std::mutex mutex;
		store.block.for_each_par ([&] (nano::store::read_transaction const &, auto it, auto end) {
			std::unordered_map<uint64_t, uint64_t> local;
			for (; it != end; ++it)
			{
				++local[it->second.sideband.timestamp / 60];
			}
			std::lock_guard guard{ mutex };
			for (auto const & [minute, count] : local)
			{
				per_minute[minute] += count;
			}
		});
	}

	// The tail starts at the minute from which on at least the wanted number of blocks were processed
	uint64_t cutoff = 0;
	uint64_t newer = 0;
	for (auto it = per_minute.rbegin (); it != per_minute.rend () && newer < options.count; ++it)
	{
		newer += it->second;
		cutoff = it->first * 60;
	}
	std::cerr << fmt::format ("Ledger holds {} blocks over {} distinct minutes, newest minute {}; the tail starts at timestamp {} and holds {} blocks", blocks_before, per_minute.size (), per_minute.empty () ? 0 : per_minute.rbegin ()->first * 60, cutoff, newer) << std::endl;

	// Every block from the cutoff on
	std::vector<tail_block> tail;
	{
		std::mutex mutex;
		store.block.for_each_par ([&] (nano::store::read_transaction const &, auto it, auto end) {
			std::vector<tail_block> local;
			for (; it != end; ++it)
			{
				auto const & sideband = it->second.sideband;
				if (sideband.timestamp >= cutoff)
				{
					auto const & block = it->second.block;
					local.push_back ({ sideband.timestamp, block->sideband ().height, it->first, block->previous (), block->account () });
				}
			}
			std::lock_guard guard{ mutex };
			tail.insert (tail.end (), local.begin (), local.end ());
		});
	}
	release_assert (tail.size () == newer, "the tail changed between the two passes");

	// The minute the tail starts in is trimmed to the second that leaves the wanted number of blocks
	if (tail.size () > options.count && options.count > 0)
	{
		std::sort (tail.begin (), tail.end (), [] (tail_block const & first, tail_block const & second) {
			return first.timestamp > second.timestamp;
		});
		cutoff = tail[options.count - 1].timestamp;
		std::erase_if (tail, [cutoff] (tail_block const & block) {
			return block.timestamp < cutoff;
		});
	}

	// Each account's cemented height is lowered to just below its first tail block, so the tail can be rolled back
	std::unordered_map<nano::account, tail_block> first_of_account;
	for (auto const & block : tail)
	{
		auto const [existing, inserted] = first_of_account.emplace (block.account, block);
		if (!inserted && block.height < existing->second.height)
		{
			existing->second = block;
		}
	}
	{
		auto txn = ledger.tx_begin_write ();
		size_t lowered = 0;
		for (auto const & [account, first] : first_of_account)
		{
			auto const info = store.confirmation_height.get (txn, account);
			if (info && info->height >= first.height)
			{
				if (first.height == 1)
				{
					store.confirmation_height.del (txn, account);
				}
				else
				{
					store.confirmation_height.put (txn, account, nano::confirmation_height_info{ first.height - 1, first.previous });
				}
				if (++lowered % 10000 == 0)
				{
					txn.refresh ();
				}
			}
		}
	}

	// Newest first, so a block is usually removed after everything that depends on it and rollbacks stay shallow
	std::sort (tail.begin (), tail.end (), [] (tail_block const & first, tail_block const & second) {
		return first.timestamp != second.timestamp ? first.timestamp > second.timestamp : first.height > second.height;
	});
	std::deque<std::shared_ptr<nano::block>> removed;
	{
		auto txn = ledger.tx_begin_write ();
		size_t calls = 0;
		for (auto const & block : tail)
		{
			if (!ledger.any.block_exists (txn, block.hash))
			{
				continue;
			}
			auto const error = ledger.rollback (txn, block.hash, removed);
			release_assert (!error, "a tail block could not be rolled back", block.hash.to_string ());
			if (++calls % 5000 == 0)
			{
				txn.refresh ();
			}
		}
	}
	release_assert (ledger.block_count () + removed.size () == blocks_before);

	// Blocks come back in the reverse of the order they were removed in, which puts every block after the blocks it depends on
	std::deque<std::shared_ptr<nano::block>> replay{ removed.rbegin (), removed.rend () };
	write_blocks (options.output, replay);

	// What the tail is made of
	std::unordered_map<nano::account, uint64_t> per_account;
	uint64_t state_blocks = 0, sends = 0, receives = 0, opens = 0;
	for (auto const & block : replay)
	{
		++per_account[block->account ()];
		state_blocks += block->type () == nano::block_type::state ? 1 : 0;
		sends += block->is_send () ? 1 : 0;
		receives += block->is_receive () ? 1 : 0;
		opens += block->previous ().is_zero () ? 1 : 0;
	}
	uint64_t largest_account = 0;
	for (auto const & [account, count] : per_account)
	{
		largest_account = std::max (largest_account, count);
	}
	std::cout << fmt::format ("RESULT {{\"command\": \"tail\", \"blocks_before\": {}, \"blocks_after\": {}, \"tail_blocks\": {}, \"outside_cutoff\": {}, \"cutoff_timestamp\": {}, \"newest_timestamp\": {}, \"accounts\": {}, \"largest_account_blocks\": {}, \"state_blocks\": {}, \"sends\": {}, \"receives\": {}, \"opens\": {}}}",
	blocks_before, ledger.block_count (), replay.size (), replay.size () - tail.size (), cutoff, tail.empty () ? 0 : tail.front ().timestamp, per_account.size (), largest_account, state_blocks, sends, receives, opens)
			  << std::endl;
	return 0;
}

int nano::store_bench::run_requests (requests_options const & options)
{
	nano::network_params const params{ nano::get_active_network () };
	opened_ledger opened{ options.ledger, params, {}, /* read_only */ true };
	auto & store = *opened.store;
	std::mt19937_64 rng{ options.seed };

	std::vector<request> requests;
	auto const txn = store.tx_begin_read ();

	// Accounts picked by a random point in the account space, so every account is about equally likely
	for (size_t i = 0; i < options.count; ++i)
	{
		auto it = store.account.begin (txn, nano::account{ random_key (rng) });
		if (it == store.account.end (txn))
		{
			it = store.account.begin (txn);
		}
		requests.push_back ({ request_kind::account_blocks, it->first });
	}

	// Blocks picked by a random point in the hash space, so long accounts are hit as often as their share of the blocks
	for (auto const kind : { request_kind::chain_blocks, request_kind::single_block, request_kind::block_account })
	{
		for (size_t i = 0; i < options.count; ++i)
		{
			auto it = store.block.begin (txn, nano::block_hash{ random_key (rng) });
			if (it == store.block.end (txn))
			{
				it = store.block.begin (txn);
			}
			requests.push_back ({ kind, it->first });
		}
	}

	std::ofstream file{ options.output, std::ios::binary | std::ios::trunc };
	release_assert (file.is_open (), "request file could not be created", options.output.string ());
	uint64_t const count = requests.size ();
	file.write (reinterpret_cast<char const *> (&count), sizeof (count));
	for (auto const & request : requests)
	{
		file.write (reinterpret_cast<char const *> (&request.kind), sizeof (request.kind));
		file.write (reinterpret_cast<char const *> (request.start.bytes.data ()), request.start.bytes.size ());
	}
	release_assert (file.good (), "request file could not be written", options.output.string ());

	std::cout << fmt::format ("RESULT {{\"command\": \"requests\", \"requests\": {}}}", requests.size ()) << std::endl;
	return 0;
}
