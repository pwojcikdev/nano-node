#include <nano/lib/blockbuilders.hpp>
#include <nano/lib/blocks.hpp>
#include <nano/lib/stats_enums.hpp>
#include <nano/lib/thread_roles.hpp>
#include <nano/node/backlog_scan.hpp>
#include <nano/node/block_processor.hpp>
#include <nano/node/bounded_backlog.hpp>
#include <nano/node/ledger_notifications.hpp>
#include <nano/node/node.hpp>
#include <nano/node/nodeconfig.hpp>
#include <nano/node/unchecked_map.hpp>
#include <nano/secure/common.hpp>
#include <nano/secure/ledger.hpp>
#include <nano/store/ledger/confirmation_height.hpp>
#include <nano/store/ledger_store.hpp>
#include <nano/store/write_queue.hpp>
#include <nano/test_common/chains.hpp>
#include <nano/test_common/system.hpp>
#include <nano/test_common/testutil.hpp>

#include <gtest/gtest.h>

#include <algorithm>
#include <any>
#include <atomic>
#include <deque>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <utility>
#include <vector>

using namespace std::chrono_literals;

namespace
{
// A block processor on the node's ledger that is never started, so the blocks it takes stay queued
struct idle_block_processor
{
	nano::node & node;
	nano::unchecked_map unchecked{ node.config.max_unchecked_blocks, node.stats, /* disable_delete */ false };
	nano::ledger_notifications notifications{ node.config, node.stats, node.logger };
	nano::block_processor processor{ node.config, node.ledger, notifications, unchecked, node.stats, node.logger };
};
}

// Async add of a single block with callback, verifies processing and callback invocation
TEST (block_processor, add)
{
	nano::test::system system;
	auto & node = *system.add_node ();

	auto latest = nano::dev::genesis->hash ();
	auto balance = nano::dev::constants.genesis_amount;

	nano::keypair key;
	nano::block_builder builder;
	balance -= nano::Knano_ratio;
	auto send = builder
				.state ()
				.account (nano::dev::genesis_key.pub)
				.previous (latest)
				.representative (nano::dev::genesis_key.pub)
				.balance (balance)
				.link (key.pub)
				.sign (nano::dev::genesis_key.prv, nano::dev::genesis_key.pub)
				.work (*system.work.generate (latest))
				.build ();

	std::atomic<bool> callback_called{ false };
	std::atomic<nano::block_status> callback_status{};
	auto added = node.block_processor.add (send, nano::block_source::live, nullptr, [&] (nano::block_status status) {
		callback_status = status;
		callback_called = true;
	});
	ASSERT_TRUE (added);

	// Callback should fire once the block is processed
	ASSERT_TIMELY (5s, callback_called.load ());
	ASSERT_EQ (callback_status.load (), nano::block_status::progress);
	ASSERT_TRUE (node.block_or_pruned_exists (send->hash ()));
	ASSERT_EQ (node.ledger.block_count (), 2);
}

// Block with invalid work is rejected before queueing
TEST (block_processor, add_insufficient_work)
{
	nano::test::system system;
	auto & node = *system.add_node ();

	nano::keypair key;
	nano::block_builder builder;
	auto send = builder
				.state ()
				.account (nano::dev::genesis_key.pub)
				.previous (nano::dev::genesis->hash ())
				.representative (nano::dev::genesis_key.pub)
				.balance (nano::dev::constants.genesis_amount - nano::Knano_ratio)
				.link (key.pub)
				.sign (nano::dev::genesis_key.prv, nano::dev::genesis_key.pub)
				.work (0)
				.build ();

	// Block should be rejected without entering the queue
	auto added = node.block_processor.add (send, nano::block_source::live);
	ASSERT_FALSE (added);
	ASSERT_EQ (node.stats.count (nano::stat::type::block_processor, nano::stat::detail::insufficient_work), 1);
	ASSERT_EQ (node.ledger.block_count (), 1);
}

// Synchronous add blocks the caller until processing completes, also verifies duplicate block returns old status
TEST (block_processor, add_blocking)
{
	nano::test::system system;
	auto & node = *system.add_node ();

	auto latest = nano::dev::genesis->hash ();
	auto balance = nano::dev::constants.genesis_amount;

	nano::keypair key;
	nano::block_builder builder;
	balance -= nano::Knano_ratio;
	auto send = builder
				.state ()
				.account (nano::dev::genesis_key.pub)
				.previous (latest)
				.representative (nano::dev::genesis_key.pub)
				.balance (balance)
				.link (key.pub)
				.sign (nano::dev::genesis_key.prv, nano::dev::genesis_key.pub)
				.work (*system.work.generate (latest))
				.build ();

	// Blocks caller until result is available
	auto result = node.block_processor.add_blocking (send, nano::block_source::local);
	ASSERT_TRUE (result.has_value ());
	ASSERT_EQ (result.value (), nano::block_status::progress);
	ASSERT_TRUE (node.block_or_pruned_exists (send->hash ()));

	// Processing the same block again should return old
	auto result2 = node.block_processor.add_blocking (send, nano::block_source::local);
	ASSERT_TRUE (result2.has_value ());
	ASSERT_EQ (result2.value (), nano::block_status::old);
}

TEST (block_processor, tags)
{
	nano::test::system system;
	auto & node = *system.add_node ();

	std::mutex mutex;
	std::vector<std::pair<nano::block_hash, std::string>> observed;
	node.ledger_notifications.blocks_processed.add ([&] (auto const & batch) {
		std::lock_guard<std::mutex> lock{ mutex };
		for (auto const & entry : batch)
		{
			auto const & context = entry.second;
			if (context.block != nullptr)
			{
				if (auto tag = std::any_cast<std::string> (&context.tag))
				{
					observed.emplace_back (context.block->hash (), *tag);
				}
			}
		}
	});

	auto latest = nano::dev::genesis->hash ();
	auto balance = nano::dev::constants.genesis_amount;
	auto make_send = [&] (nano::account const & destination) {
		nano::block_builder builder;
		balance -= nano::Knano_ratio;
		auto send = builder
					.state ()
					.account (nano::dev::genesis_key.pub)
					.previous (latest)
					.representative (nano::dev::genesis_key.pub)
					.balance (balance)
					.link (destination)
					.sign (nano::dev::genesis_key.prv, nano::dev::genesis_key.pub)
					.work (*system.work.generate (latest))
					.build ();
		latest = send->hash ();
		return send;
	};

	nano::keypair key1;
	auto send1 = make_send (key1.pub);
	ASSERT_TRUE (node.block_processor.add (send1, nano::block_source::live, nullptr, nullptr, std::string{ "single" }));
	ASSERT_TIMELY (5s, node.block_or_pruned_exists (send1->hash ()));

	nano::keypair key2;
	auto send2 = make_send (key2.pub);
	nano::keypair key3;
	auto send3 = make_send (key3.pub);
	nano::keypair key4;
	auto send4 = make_send (key4.pub);
	std::deque<std::shared_ptr<nano::block>> batch{ send2, send3, send4 };
	ASSERT_EQ (node.block_processor.add_many (batch, nano::block_source::live, nullptr, nullptr, std::string{ "batch" }).added, batch.size ());
	for (auto const & block : batch)
	{
		ASSERT_TIMELY (5s, node.block_or_pruned_exists (block->hash ()));
	}

	nano::keypair key5;
	auto send5 = make_send (key5.pub);
	auto result = node.block_processor.add_blocking (send5, nano::block_source::local, std::string{ "blocking" });
	ASSERT_TRUE (result.has_value ());
	ASSERT_EQ (result.value (), nano::block_status::progress);

	auto has_observed = [&] (nano::block_hash const & hash, std::string const & tag) {
		std::lock_guard<std::mutex> lock{ mutex };
		return std::any_of (observed.begin (), observed.end (), [&] (auto const & entry) {
			return entry.first == hash && entry.second == tag;
		});
	};

	ASSERT_TIMELY (5s, has_observed (send1->hash (), "single"));
	for (auto const & block : batch)
	{
		ASSERT_TIMELY (5s, has_observed (block->hash (), "batch"));
	}
	ASSERT_TIMELY (5s, has_observed (send5->hash (), "blocking"));
}

// When queue is full, add_blocking returns nullopt because the promise is destroyed unfulfilled
TEST (block_processor, add_blocking_overfill)
{
	nano::test::system system;

	nano::node_config node_config;
	// Queue size 0 guarantees immediate rejection
	node_config.block_processor->max_system_queue = 0;
	auto & node = *system.add_node (node_config);

	nano::keypair key;
	nano::block_builder builder;
	auto send = builder
				.state ()
				.account (nano::dev::genesis_key.pub)
				.previous (nano::dev::genesis->hash ())
				.representative (nano::dev::genesis_key.pub)
				.balance (nano::dev::constants.genesis_amount - nano::Knano_ratio)
				.link (key.pub)
				.sign (nano::dev::genesis_key.prv, nano::dev::genesis_key.pub)
				.work (*system.work.generate (nano::dev::genesis->hash ()))
				.build ();

	// Block is dropped due to queue being full, promise is destroyed unfulfilled, add_blocking returns nullopt
	auto result = node.block_processor.add_blocking (send, nano::block_source::local);
	ASSERT_FALSE (result.has_value ());
	ASSERT_EQ (node.stats.count (nano::stat::type::block_processor, nano::stat::detail::overfill), 1);
}

// Batch add of a block chain with callback on the last block
TEST (block_processor, add_many)
{
	nano::test::system system;
	auto & node = *system.add_node ();

	auto latest = nano::dev::genesis->hash ();
	auto balance = nano::dev::constants.genesis_amount;

	std::deque<std::shared_ptr<nano::block>> blocks;
	for (int n = 0; n < 5; ++n)
	{
		nano::keypair key;
		nano::block_builder builder;
		balance -= nano::Knano_ratio;
		auto send = builder
					.state ()
					.account (nano::dev::genesis_key.pub)
					.previous (latest)
					.representative (nano::dev::genesis_key.pub)
					.balance (balance)
					.link (key.pub)
					.sign (nano::dev::genesis_key.prv, nano::dev::genesis_key.pub)
					.work (*system.work.generate (latest))
					.build ();
		latest = send->hash ();
		blocks.push_back (send);
	}

	std::atomic<bool> callback_called{ false };
	std::atomic<nano::block_status> callback_status{};

	// All blocks queued under a single lock, callback attached to the last block
	auto result = node.block_processor.add_many (blocks, nano::block_source::live, nullptr, [&] (nano::block_status status) {
		callback_status = status;
		callback_called = true;
	});
	ASSERT_EQ (result.added, 5);
	ASSERT_EQ (result.overfill, 0);
	ASSERT_EQ (result.insufficient_work, 0);

	// Callback fires when the last block in the batch is processed
	ASSERT_TIMELY (5s, callback_called.load ());
	ASSERT_EQ (callback_status.load (), nano::block_status::progress);
	ASSERT_EQ (node.ledger.block_count (), 6);
	for (auto const & block : blocks)
	{
		ASSERT_TRUE (node.block_or_pruned_exists (block->hash ()));
	}
}

// Batch add with limited queue size, some blocks are dropped due to overfill
TEST (block_processor, add_many_overfill)
{
	nano::test::system system;

	nano::node_config node_config;
	// Only 4 blocks fit in the system queue, remaining will be dropped
	node_config.block_processor->max_system_queue = 4;
	auto & node = *system.add_node (node_config);

	auto latest = nano::dev::genesis->hash ();
	auto balance = nano::dev::constants.genesis_amount;

	std::deque<std::shared_ptr<nano::block>> blocks;
	for (int n = 0; n < 8; ++n)
	{
		nano::keypair key;
		nano::block_builder builder;
		balance -= nano::Knano_ratio;
		auto send = builder
					.state ()
					.account (nano::dev::genesis_key.pub)
					.previous (latest)
					.representative (nano::dev::genesis_key.pub)
					.balance (balance)
					.link (key.pub)
					.sign (nano::dev::genesis_key.prv, nano::dev::genesis_key.pub)
					.work (*system.work.generate (latest))
					.build ();
		latest = send->hash ();
		blocks.push_back (send);
	}

	// Not all blocks should fit, overfill stat tracks the dropped ones
	auto result = node.block_processor.add_many (blocks, nano::block_source::local);
	ASSERT_LT (result.added, 8);
	ASSERT_EQ (result.overfill, 8 - result.added);
	ASSERT_EQ (result.insufficient_work, 0);
	ASSERT_GT (node.stats.count (nano::stat::type::block_processor, nano::stat::detail::overfill), 0);
}

// Batch add with a mix of valid and invalid work blocks, only valid ones are queued
TEST (block_processor, add_many_mixed_work)
{
	nano::test::system system;
	auto & node = *system.add_node ();

	auto latest = nano::dev::genesis->hash ();
	auto balance = nano::dev::constants.genesis_amount;

	// Use deterministic keys so block hashes (and therefore roots) are fixed across runs
	nano::keypair key1{ "1" };
	nano::keypair key2{ "2" };
	nano::keypair key3{ "3" };
	nano::block_builder builder;

	// Block 1: valid work
	balance -= nano::Knano_ratio;
	auto send1 = builder
				 .state ()
				 .account (nano::dev::genesis_key.pub)
				 .previous (latest)
				 .representative (nano::dev::genesis_key.pub)
				 .balance (balance)
				 .link (key1.pub)
				 .sign (nano::dev::genesis_key.prv, nano::dev::genesis_key.pub)
				 .work (*system.work.generate (latest))
				 .build ();

	// Block 2: invalid work (will be skipped)
	balance -= nano::Knano_ratio;
	auto send2 = builder
				 .state ()
				 .account (nano::dev::genesis_key.pub)
				 .previous (send1->hash ())
				 .representative (nano::dev::genesis_key.pub)
				 .balance (balance)
				 .link (key2.pub)
				 .sign (nano::dev::genesis_key.prv, nano::dev::genesis_key.pub)
				 .work (0)
				 .build ();

	// Block 3: valid work (will hit gap_previous since block 2 was skipped)
	balance -= nano::Knano_ratio;
	auto send3 = builder
				 .state ()
				 .account (nano::dev::genesis_key.pub)
				 .previous (send2->hash ())
				 .representative (nano::dev::genesis_key.pub)
				 .balance (balance)
				 .link (key3.pub)
				 .sign (nano::dev::genesis_key.prv, nano::dev::genesis_key.pub)
				 .work (*system.work.generate (send2->hash ()))
				 .build ();

	auto result = node.block_processor.add_many ({ send1, send2, send3 }, nano::block_source::live);

	// Only 2 blocks should be queued (send2 has invalid work)
	ASSERT_EQ (result.added, 2);
	ASSERT_EQ (result.insufficient_work, 1);
	ASSERT_EQ (result.overfill, 0);
	ASSERT_EQ (node.stats.count (nano::stat::type::block_processor, nano::stat::detail::insufficient_work), 1);

	// Block 1 should be processed, block 2 was never queued
	ASSERT_TIMELY (5s, node.block_or_pruned_exists (send1->hash ()));
	ASSERT_FALSE (node.block_or_pruned_exists (send2->hash ()));
}

// Batch add with empty deque is a no-op
TEST (block_processor, add_many_empty)
{
	nano::test::system system;
	auto & node = *system.add_node ();

	std::deque<std::shared_ptr<nano::block>> empty;
	auto result = node.block_processor.add_many (empty, nano::block_source::live);
	ASSERT_EQ (result.added, 0);
	ASSERT_EQ (result.overfill, 0);
	ASSERT_EQ (result.insufficient_work, 0);
	ASSERT_EQ (node.ledger.block_count (), 1);
}

/*
 * Tests that blocks are queued in separate fair queue buckets per (source, channel) origin and
 * that the size overloads read a single bucket, not an aggregate.
 */
TEST (block_processor, size_per_channel)
{
	nano::test::system system;
	auto & node = *system.add_node ();

	// A processor that never runs keeps queued blocks in place for deterministic size checks
	idle_block_processor idle{ node };

	auto channel1 = node.create_null_channel ();
	auto channel2 = node.create_null_channel ();

	auto latest = nano::dev::genesis->hash ();
	auto balance = nano::dev::constants.genesis_amount;
	auto make_send = [&] () {
		nano::keypair key;
		nano::block_builder builder;
		balance -= nano::Knano_ratio;
		auto send = builder
					.state ()
					.account (nano::dev::genesis_key.pub)
					.previous (latest)
					.representative (nano::dev::genesis_key.pub)
					.balance (balance)
					.link (key.pub)
					.sign (nano::dev::genesis_key.prv, nano::dev::genesis_key.pub)
					.work (*system.work.generate (latest))
					.build ();
		latest = send->hash ();
		return send;
	};

	// Same source split across two channel keys plus the null channel: three distinct buckets
	ASSERT_TRUE (idle.processor.add (make_send (), nano::block_source::bootstrap, channel1));
	ASSERT_TRUE (idle.processor.add (make_send (), nano::block_source::bootstrap, channel1));
	ASSERT_TRUE (idle.processor.add (make_send (), nano::block_source::bootstrap, channel1));
	ASSERT_TRUE (idle.processor.add (make_send (), nano::block_source::bootstrap, channel2));
	ASSERT_TRUE (idle.processor.add (make_send (), nano::block_source::bootstrap, channel2));
	ASSERT_TRUE (idle.processor.add (make_send (), nano::block_source::bootstrap));

	ASSERT_EQ (idle.processor.size (nano::block_source::bootstrap, channel1), 3);
	ASSERT_EQ (idle.processor.size (nano::block_source::bootstrap, channel2), 2);
	// The single argument overload reads the null channel bucket, not the sum across channels
	ASSERT_EQ (idle.processor.size (nano::block_source::bootstrap), 1);
	ASSERT_EQ (idle.processor.size (), 6);

	// Same channel under a different source is yet another bucket
	ASSERT_EQ (idle.processor.size (nano::block_source::live, channel1), 0);
}

TEST (block_processor, backlog_throttling)
{
	nano::test::system system;

	nano::node_config node_config;
	// Backlog won't be rolled back, as we want to test the throttling works when backlog is exceeded
	node_config.max_backlog = 5;
	node_config.backlog_scan->enable = false;
	node_config.bounded_backlog->enable = false; // Disable rollbacks
	// Allow at most 4 blocks per second when throttling
	node_config.block_processor->batch_size = 1;
	node_config.block_processor->backlog_throttle = 500ms;
	auto & node = *system.add_node (node_config);

	const int howmany_blocks = 2;
	const int howmany_chains = 5;

	auto chains = nano::test::setup_chains (system, node, howmany_chains, howmany_blocks, nano::dev::genesis_key, /* do not confirm */ false);

	ASSERT_TIMELY_EQ (20s, node.ledger.block_count (), 21);

	// Prepare live spam blocks
	int const spam_count = 20;

	auto latest = node.latest (nano::dev::genesis_key.pub);
	auto balance = node.balance (nano::dev::genesis_key.pub);

	std::vector<std::shared_ptr<nano::block>> blocks;
	for (int n = 0; n < spam_count; ++n)
	{
		nano::keypair throwaway;
		nano::block_builder builder;

		balance -= 1;
		auto send = builder
					.state ()
					.account (nano::dev::genesis_key.pub)
					.previous (latest)
					.representative (nano::dev::genesis_key.pub)
					.balance (balance)
					.link (throwaway.pub)
					.sign (nano::dev::genesis_key.prv, nano::dev::genesis_key.pub)
					.work (*system.work.generate (latest))
					.build ();

		latest = send->hash ();

		blocks.push_back (send);
	}

	// Send them to the node as live blocks
	nano::test::process_live (node, blocks);

	// Ensure no more than 10 blocks are processed in 5 seconds
	ASSERT_NEVER (5s, node.ledger.block_count () > 21 + 10);
}

/*
 * Tests that a stopped processor refuses a block instead of queueing work nobody will process,
 * so a blocking add returns nullopt at once rather than waiting for a result that never comes.
 */
TEST (block_processor, add_after_stop)
{
	nano::test::system system;
	auto & node = *system.add_node ();

	// Two distinct sends from genesis, one for the async add and one for the blocking add
	auto const work = *system.work.generate (nano::dev::genesis->hash ());
	auto make_send = [&] () {
		nano::keypair key;
		nano::block_builder builder;
		return builder
		.state ()
		.account (nano::dev::genesis_key.pub)
		.previous (nano::dev::genesis->hash ())
		.representative (nano::dev::genesis_key.pub)
		.balance (nano::dev::constants.genesis_amount - nano::Knano_ratio)
		.link (key.pub)
		.sign (nano::dev::genesis_key.prv, nano::dev::genesis_key.pub)
		.work (work)
		.build ();
	};

	node.block_processor.stop ();

	// An async add reports the drop
	ASSERT_FALSE (node.block_processor.add (make_send (), nano::block_source::local));

	// A blocking add returns without a result
	ASSERT_FALSE (node.block_processor.add_blocking (make_send (), nano::block_source::local).has_value ());

	// Nothing was queued, and both refusals are counted as stopped rather than as overfill
	ASSERT_EQ (0, node.block_processor.size ());
	ASSERT_EQ (2, node.stats.count (nano::stat::type::block_processor, nano::stat::detail::stopped));
	ASSERT_EQ (0, node.stats.count (nano::stat::type::block_processor, nano::stat::detail::overfill));
}

/*
 * Tests that a blocking add whose block is still queued when the processor stops returns nullopt,
 * instead of waiting forever on a result promise the stopped processor would never set.
 */
TEST (block_processor, add_blocking_released_on_stop)
{
	nano::test::system system;
	auto & node = *system.add_node ();

	// A processor that never runs keeps the block queued until it stops
	idle_block_processor idle{ node };

	nano::keypair key;
	nano::block_builder builder;
	auto send = builder
				.state ()
				.account (nano::dev::genesis_key.pub)
				.previous (nano::dev::genesis->hash ())
				.representative (nano::dev::genesis_key.pub)
				.balance (nano::dev::constants.genesis_amount - nano::Knano_ratio)
				.link (key.pub)
				.sign (nano::dev::genesis_key.prv, nano::dev::genesis_key.pub)
				.work (*system.work.generate (nano::dev::genesis->hash ()))
				.build ();

	// The blocking add waits on another thread, it returns only once the block's result promise is set or broken
	std::atomic<bool> returned{ false };
	std::optional<nano::block_status> result;
	std::thread waiter{ [&] () {
		result = idle.processor.add_blocking (send, nano::block_source::local);
		returned = true;
	} };

	// Once the block is queued, only stop () can release the waiter
	ASSERT_TIMELY_EQ (5s, idle.processor.size (), 1);
	ASSERT_FALSE (returned);

	// Stopping drops the queued block, which releases the waiter without a result
	idle.processor.stop ();
	ASSERT_TIMELY (5s, returned);
	waiter.join ();
	ASSERT_FALSE (result.has_value ());
	ASSERT_EQ (0, idle.processor.size ());
	ASSERT_EQ (1, node.stats.count (nano::stat::type::block_processor, nano::stat::detail::stopped));
}

/*
 * Signatures are verified ahead of the ledger write for legacy and state blocks alike, a bad one only affects its own chain
 */
TEST (block_processor, bad_signature_in_batch)
{
	nano::test::system system;

	nano::node_config node_config;
	node_config.block_processor->verification_threads = 2;
	auto & node = *system.add_node (node_config);

	nano::block_builder builder;
	std::deque<std::shared_ptr<nano::block>> blocks;

	// A legacy block first, its signer is only known through the ledger
	auto change = builder
				  .change ()
				  .previous (nano::dev::genesis->hash ())
				  .representative (nano::dev::genesis_key.pub)
				  .sign (nano::dev::genesis_key.prv, nano::dev::genesis_key.pub)
				  .work (*system.work.generate (nano::dev::genesis->hash ()))
				  .build ();
	blocks.push_back (change);

	auto latest = change->hash ();
	auto balance = nano::dev::constants.genesis_amount;
	for (int n = 0; n < 11; ++n)
	{
		nano::keypair key;
		balance -= 1;
		auto send = builder
					.state ()
					.account (nano::dev::genesis_key.pub)
					.previous (latest)
					.representative (nano::dev::genesis_key.pub)
					.balance (balance)
					.link (key.pub)
					.sign (nano::dev::genesis_key.prv, nano::dev::genesis_key.pub)
					.work (*system.work.generate (latest))
					.build ();
		latest = send->hash ();
		// Corrupt one signature in the middle, everything after it gaps on its predecessor
		if (n == 6)
		{
			send->signature.bytes[0] ^= 1;
		}
		blocks.push_back (send);
	}

	auto result = node.block_processor.add_many (blocks, nano::block_source::live);
	ASSERT_EQ (result.added, 12);

	ASSERT_TIMELY_EQ (5s, 7, node.stats.count (nano::stat::type::block_processor_result, nano::stat::detail::progress));
	ASSERT_TIMELY_EQ (5s, 1, node.stats.count (nano::stat::type::block_processor_result, nano::stat::detail::bad_signature));
	ASSERT_TIMELY_EQ (5s, 4, node.stats.count (nano::stat::type::block_processor_result, nano::stat::detail::gap_previous));
	ASSERT_EQ (node.ledger.block_count (), 8);
	// The result counters move inside the write transaction, the store shows the blocks only once it commits
	ASSERT_TIMELY (5s, node.block_or_pruned_exists (blocks[6]->hash ()));
	ASSERT_FALSE (node.block_or_pruned_exists (blocks[7]->hash ()));

	// Every signer was resolved ahead of the write, the legacy block through its predecessor and the state blocks through their account
	ASSERT_EQ (12, node.stats.count (nano::stat::type::block_processor, nano::stat::detail::signature_checked));
	ASSERT_EQ (0, node.stats.count (nano::stat::type::block_processor, nano::stat::detail::signer_unresolved));
}

/*
 * Signers that need a predecessor still inside the batch are left to the ledger, every block must land and the counters must say which path each took
 */
TEST (block_processor, unresolved_signers_in_batch)
{
	nano::test::system system;
	auto & node = *system.add_node ();

	nano::keypair key;
	nano::block_builder builder;
	auto const epoch_link = node.ledger.epoch_link (nano::epoch::epoch_1);

	// A legacy chain on the genesis account followed by an epoch block, only the first block's predecessor is in the ledger
	auto send = builder
				.send ()
				.previous (nano::dev::genesis->hash ())
				.destination (nano::dev::genesis_key.pub)
				.balance (nano::dev::constants.genesis_amount - 1)
				.sign (nano::dev::genesis_key.prv, nano::dev::genesis_key.pub)
				.work (*system.work.generate (nano::dev::genesis->hash ()))
				.build ();
	auto receive = builder
				   .receive ()
				   .previous (send->hash ())
				   .source (send->hash ())
				   .sign (nano::dev::genesis_key.prv, nano::dev::genesis_key.pub)
				   .work (*system.work.generate (send->hash ()))
				   .build ();
	auto change = builder
				  .change ()
				  .previous (receive->hash ())
				  .representative (key.pub)
				  .sign (nano::dev::genesis_key.prv, nano::dev::genesis_key.pub)
				  .work (*system.work.generate (receive->hash ()))
				  .build ();
	auto epoch = builder
				 .state ()
				 .account (nano::dev::genesis_key.pub)
				 .previous (change->hash ())
				 .representative (key.pub)
				 .balance (nano::dev::constants.genesis_amount)
				 .link (epoch_link)
				 .sign (nano::dev::genesis_key.prv, nano::dev::genesis_key.pub)
				 .work (*system.work.generate (change->hash ()))
				 .build ();

	std::deque<std::shared_ptr<nano::block>> blocks{ send, receive, change, epoch };
	auto result = node.block_processor.add_many (blocks, nano::block_source::live);
	ASSERT_EQ (result.added, 4);

	ASSERT_TIMELY_EQ (5s, 4, node.stats.count (nano::stat::type::block_processor_result, nano::stat::detail::progress));
	ASSERT_EQ (node.ledger.block_count (), 5);

	// All four were pushed under one lock and formed one batch, so only the send's signer was known ahead of the write
	ASSERT_EQ (1, node.stats.count (nano::stat::type::block_processor, nano::stat::detail::signature_checked));
	ASSERT_EQ (3, node.stats.count (nano::stat::type::block_processor, nano::stat::detail::signer_unresolved));
}

/*
 * The same block queued twice in one batch is checked twice but enters the ledger once, the second copy is old
 */
TEST (block_processor, duplicate_in_batch)
{
	nano::test::system system;
	auto & node = *system.add_node ();

	nano::keypair key;
	nano::block_builder builder;
	auto send = builder
				.state ()
				.account (nano::dev::genesis_key.pub)
				.previous (nano::dev::genesis->hash ())
				.representative (nano::dev::genesis_key.pub)
				.balance (nano::dev::constants.genesis_amount - 1)
				.link (key.pub)
				.sign (nano::dev::genesis_key.prv, nano::dev::genesis_key.pub)
				.work (*system.work.generate (nano::dev::genesis->hash ()))
				.build ();

	std::deque<std::shared_ptr<nano::block>> blocks{ send, send };
	auto result = node.block_processor.add_many (blocks, nano::block_source::live);
	ASSERT_EQ (result.added, 2);

	ASSERT_TIMELY_EQ (5s, 1, node.stats.count (nano::stat::type::block_processor_result, nano::stat::detail::progress));
	ASSERT_TIMELY_EQ (5s, 1, node.stats.count (nano::stat::type::block_processor_result, nano::stat::detail::old));
	ASSERT_EQ (node.ledger.block_count (), 2);

	// Each copy carried its own context and was checked on its own
	ASSERT_EQ (2, node.stats.count (nano::stat::type::block_processor, nano::stat::detail::signature_checked));
	ASSERT_EQ (0, node.stats.count (nano::stat::type::block_processor, nano::stat::detail::signer_unresolved));
}

/*
 * An epoch block arriving before its predecessor gaps with its signer unresolved, and is checked ahead of the write once unchecked requeues it
 */
TEST (block_processor, unchecked_requeue_epoch)
{
	nano::test::system system;
	auto & node = *system.add_node ();

	nano::keypair key;
	nano::block_builder builder;
	auto const epoch_link = node.ledger.epoch_link (nano::epoch::epoch_1);
	auto send = builder
				.state ()
				.account (nano::dev::genesis_key.pub)
				.previous (nano::dev::genesis->hash ())
				.representative (nano::dev::genesis_key.pub)
				.balance (nano::dev::constants.genesis_amount - 1)
				.link (key.pub)
				.sign (nano::dev::genesis_key.prv, nano::dev::genesis_key.pub)
				.work (*system.work.generate (nano::dev::genesis->hash ()))
				.build ();
	auto open = builder
				.state ()
				.account (key.pub)
				.previous (0)
				.representative (key.pub)
				.balance (1)
				.link (send->hash ())
				.sign (key.prv, key.pub)
				.work (*system.work.generate (key.pub))
				.build ();
	auto epoch = builder
				 .state ()
				 .account (key.pub)
				 .previous (open->hash ())
				 .representative (key.pub)
				 .balance (1)
				 .link (epoch_link)
				 .sign (nano::dev::genesis_key.prv, nano::dev::genesis_key.pub)
				 .work (*system.work.generate (open->hash ()))
				 .build ();
	ASSERT_EQ (nano::block_status::progress, node.process (send));

	// The epoch block gaps and waits in unchecked, its signer could not be resolved
	node.block_processor.add (epoch, nano::block_source::live);
	ASSERT_TIMELY_EQ (5s, 1, node.stats.count (nano::stat::type::block_processor_result, nano::stat::detail::gap_previous));
	ASSERT_EQ (0, node.stats.count (nano::stat::type::block_processor, nano::stat::detail::signature_checked));
	ASSERT_EQ (1, node.stats.count (nano::stat::type::block_processor, nano::stat::detail::signer_unresolved));

	// Its predecessor lands and the requeued epoch block is checked ahead of the write this time
	node.block_processor.add (open, nano::block_source::live);
	ASSERT_TIMELY (5s, node.block_or_pruned_exists (epoch->hash ()));
	ASSERT_TIMELY_EQ (5s, 2, node.stats.count (nano::stat::type::block_processor_result, nano::stat::detail::progress));
	ASSERT_EQ (2, node.stats.count (nano::stat::type::block_processor, nano::stat::detail::signature_checked));
	ASSERT_EQ (1, node.stats.count (nano::stat::type::block_processor, nano::stat::detail::signer_unresolved));
}

/*
 * A forced fork rolls back the predecessor of a queued epoch block, whichever is processed first the epoch block must end up outside the ledger without a bad signature
 */
TEST (block_processor, forced_rollback_in_batch)
{
	nano::test::system system;
	auto & node = *system.add_node ();

	nano::keypair key1;
	nano::keypair key2;
	nano::block_builder builder;
	auto const epoch_link = node.ledger.epoch_link (nano::epoch::epoch_1);
	auto send = builder
				.state ()
				.account (nano::dev::genesis_key.pub)
				.previous (nano::dev::genesis->hash ())
				.representative (nano::dev::genesis_key.pub)
				.balance (nano::dev::constants.genesis_amount - 1)
				.link (key1.pub)
				.sign (nano::dev::genesis_key.prv, nano::dev::genesis_key.pub)
				.work (*system.work.generate (nano::dev::genesis->hash ()))
				.build ();
	auto open = builder
				.state ()
				.account (key1.pub)
				.previous (0)
				.representative (key1.pub)
				.balance (1)
				.link (send->hash ())
				.sign (key1.prv, key1.pub)
				.work (*system.work.generate (key1.pub))
				.build ();
	auto fork = builder
				.state ()
				.account (nano::dev::genesis_key.pub)
				.previous (nano::dev::genesis->hash ())
				.representative (nano::dev::genesis_key.pub)
				.balance (nano::dev::constants.genesis_amount - 2)
				.link (key2.pub)
				.sign (nano::dev::genesis_key.prv, nano::dev::genesis_key.pub)
				.work (*system.work.generate (nano::dev::genesis->hash ()))
				.build ();
	auto epoch = builder
				 .state ()
				 .account (key1.pub)
				 .previous (open->hash ())
				 .representative (key1.pub)
				 .balance (1)
				 .link (epoch_link)
				 .sign (nano::dev::genesis_key.prv, nano::dev::genesis_key.pub)
				 .work (*system.work.generate (open->hash ()))
				 .build ();
	ASSERT_EQ (nano::block_status::progress, node.process (send));
	ASSERT_EQ (nano::block_status::progress, node.process (open));

	// Force the fork and queue the epoch block right behind it, the queue decides which of the two is processed first
	node.block_processor.force (fork);
	node.block_processor.add (epoch, nano::block_source::live);

	// Either the epoch block gaps on the vanished predecessor, or it lands first and is rolled back together with it
	ASSERT_TIMELY (5s, node.block_or_pruned_exists (fork->hash ()));
	ASSERT_TIMELY_EQ (5s, 2, node.stats.count (nano::stat::type::block_processor_result, nano::stat::detail::progress) + node.stats.count (nano::stat::type::block_processor_result, nano::stat::detail::gap_previous));
	ASSERT_FALSE (node.block_or_pruned_exists (send->hash ()));
	ASSERT_FALSE (node.block_or_pruned_exists (open->hash ()));
	ASSERT_FALSE (node.block_or_pruned_exists (epoch->hash ()));
	ASSERT_EQ (0, node.stats.count (nano::stat::type::block_processor_result, nano::stat::detail::bad_signature));
	ASSERT_EQ (node.ledger.block_count (), 2);

	// The replacement is one ledger rollback, counted as a forced one too, and its notification once the observers saw it
	ASSERT_EQ (1, node.stats.count (nano::stat::type::ledger, nano::stat::detail::rollback));
	ASSERT_EQ (1, node.stats.count (nano::stat::type::block_processor, nano::stat::detail::forced_rollback));
	ASSERT_TIMELY_EQ (5s, 1, node.stats.count (nano::stat::type::block_processor, nano::stat::detail::notify_rolled_back));
}

/*
 * A state block of an account that is not open yet, on top of another account's block, has nothing to wait for: its previous block is in the ledger already
 * It is refused over its position instead of being kept in unchecked, while a block whose previous block has not arrived is kept there and lands once it does
 * The block processor counts a batch as notified after its results were handled, so unchecked is looked at once the block's batch is counted
 */
TEST (block_processor, predecessor_other_account_not_kept)
{
	nano::test::system system;
	auto & node = *system.add_node ();

	// Two sends to an account that is not open yet
	nano::keypair key;
	nano::block_builder builder;
	auto send1 = builder
				 .state ()
				 .account (nano::dev::genesis_key.pub)
				 .previous (nano::dev::genesis->hash ())
				 .representative (nano::dev::genesis_key.pub)
				 .balance (nano::dev::constants.genesis_amount - 1)
				 .link (key.pub)
				 .sign (nano::dev::genesis_key.prv, nano::dev::genesis_key.pub)
				 .work (*system.work.generate (nano::dev::genesis->hash ()))
				 .build ();
	auto send2 = builder
				 .state ()
				 .account (nano::dev::genesis_key.pub)
				 .previous (send1->hash ())
				 .representative (nano::dev::genesis_key.pub)
				 .balance (nano::dev::constants.genesis_amount - 3)
				 .link (key.pub)
				 .sign (nano::dev::genesis_key.prv, nano::dev::genesis_key.pub)
				 .work (*system.work.generate (send1->hash ()))
				 .build ();
	ASSERT_EQ (nano::block_status::progress, node.process (send1));
	ASSERT_EQ (nano::block_status::progress, node.process (send2));

	// A block of that account on top of the other account's head is refused over its position, and unchecked does not keep it
	auto misplaced = builder
					 .state ()
					 .account (key.pub)
					 .previous (send2->hash ())
					 .representative (key.pub)
					 .balance (2)
					 .link (send2->hash ())
					 .sign (key.prv, key.pub)
					 .work (*system.work.generate (send2->hash ()))
					 .build ();
	node.block_processor.add (misplaced, nano::block_source::live);
	ASSERT_TIMELY_EQ (5s, 1, node.stats.count (nano::stat::type::block_processor, nano::stat::detail::notify_processed));
	ASSERT_EQ (1, node.stats.count (nano::stat::type::block_processor_result, nano::stat::detail::block_position));
	ASSERT_EQ (0, node.stats.count (nano::stat::type::block_processor_result, nano::stat::detail::gap_previous));
	ASSERT_EQ (0, node.unchecked.count ());

	// The account's own second block, whose first has not arrived, is kept
	auto open = builder
				.state ()
				.account (key.pub)
				.previous (0)
				.representative (key.pub)
				.balance (1)
				.link (send1->hash ())
				.sign (key.prv, key.pub)
				.work (*system.work.generate (key.pub))
				.build ();
	auto receive = builder
				   .state ()
				   .account (key.pub)
				   .previous (open->hash ())
				   .representative (key.pub)
				   .balance (3)
				   .link (send2->hash ())
				   .sign (key.prv, key.pub)
				   .work (*system.work.generate (open->hash ()))
				   .build ();
	node.block_processor.add (receive, nano::block_source::live);
	ASSERT_TIMELY_EQ (5s, 2, node.stats.count (nano::stat::type::block_processor, nano::stat::detail::notify_processed));
	ASSERT_EQ (1, node.stats.count (nano::stat::type::block_processor_result, nano::stat::detail::gap_previous));
	ASSERT_TRUE (node.unchecked.exists (nano::unchecked_key{ open->hash (), receive->hash () }));

	// Once the first block arrives the second lands after it
	node.block_processor.add (open, nano::block_source::live);
	ASSERT_TIMELY (5s, node.block_or_pruned_exists (receive->hash ()));
	ASSERT_EQ (1, node.stats.count (nano::stat::type::block_processor_result, nano::stat::detail::block_position));
}

/*
 * Every rollback outcome is counted under the stat detail of its own name
 */
TEST (block_processor, to_stat_detail)
{
	ASSERT_EQ (nano::stat::detail::rollback, nano::to_stat_detail (nano::block_processor::rollback_outcome::rolled_back));
	ASSERT_EQ (nano::stat::detail::rollback_failed, nano::to_stat_detail (nano::block_processor::rollback_outcome::failed));
	ASSERT_EQ (nano::stat::detail::rollback_missing_block, nano::to_stat_detail (nano::block_processor::rollback_outcome::missing));
	ASSERT_EQ (nano::stat::detail::rollback_cemented, nano::to_stat_detail (nano::block_processor::rollback_outcome::cemented));
	ASSERT_EQ (nano::stat::detail::rollback_skipped, nano::to_stat_detail (nano::block_processor::rollback_outcome::refused));
}

/*
 * A rollback request goes through its targets in order and reports each: a target the filter refuses stays, a rolled back target lists the blocks removed with it, a target they included is missing, and a cemented one stays
 * The filter is asked on the processing thread while it holds the ledger writer, only for targets that are still in the ledger and not cemented
 * The rolled back target is counted as a ledger rollback, and its notification once the observers saw it
 */
TEST (block_processor, rollback_blocking)
{
	nano::test::system system;
	auto & node = *system.add_node ();

	// Two sends from genesis and the open block receiving the first one
	nano::keypair key1;
	nano::keypair key2;
	nano::block_builder builder;
	auto send1 = builder
				 .state ()
				 .account (nano::dev::genesis_key.pub)
				 .previous (nano::dev::genesis->hash ())
				 .representative (nano::dev::genesis_key.pub)
				 .balance (nano::dev::constants.genesis_amount - 1)
				 .link (key1.pub)
				 .sign (nano::dev::genesis_key.prv, nano::dev::genesis_key.pub)
				 .work (*system.work.generate (nano::dev::genesis->hash ()))
				 .build ();
	auto send2 = builder
				 .state ()
				 .account (nano::dev::genesis_key.pub)
				 .previous (send1->hash ())
				 .representative (nano::dev::genesis_key.pub)
				 .balance (nano::dev::constants.genesis_amount - 2)
				 .link (key2.pub)
				 .sign (nano::dev::genesis_key.prv, nano::dev::genesis_key.pub)
				 .work (*system.work.generate (send1->hash ()))
				 .build ();
	auto open1 = builder
				 .state ()
				 .account (key1.pub)
				 .previous (0)
				 .representative (key1.pub)
				 .balance (1)
				 .link (send1->hash ())
				 .sign (key1.prv, key1.pub)
				 .work (*system.work.generate (key1.pub))
				 .build ();
	ASSERT_EQ (nano::block_status::progress, node.process (send1));
	ASSERT_EQ (nano::block_status::progress, node.process (send2));
	ASSERT_EQ (nano::block_status::progress, node.process (open1));

	// The rollback observers collect what they are told
	nano::test::shared_locked<std::vector<std::pair<std::vector<nano::block_hash>, nano::qualified_root>>> observed;
	node.ledger_notifications.blocks_rolled_back.add ([observed] (auto const & blocks, auto const & root) {
		std::vector<nano::block_hash> hashes;

		for (auto const & block : blocks)
		{
			hashes.push_back (block->hash ());
		}

		observed->emplace_back (hashes, root);
	});

	// The filter records where it is asked and refuses the second send
	struct filter_call
	{
		nano::block_hash hash;
		bool on_processing_thread;
		bool holds_writer;
	};
	std::vector<filter_call> calls;
	auto const filter = [&] (nano::block_hash const & hash) {
		calls.push_back ({ .hash = hash, .on_processing_thread = nano::thread_role::get () == nano::thread_role::name::block_processing, .holds_writer = node.store.write_queue.contains (nano::store::writer::block_processor) });
		return hash != send2->hash ();
	};
	auto const results = node.block_processor.rollback_blocking ({ .targets = { send2->hash (), send1->hash (), open1->hash (), nano::dev::genesis->hash () }, .filter = filter });
	ASSERT_TRUE (results.has_value ());
	ASSERT_EQ (4, results.value ().size ());
	ASSERT_EQ (1, node.stats.count (nano::stat::type::block_processor, nano::stat::detail::rollback_request));

	// The second send is refused and stays
	auto const & refused = results.value ()[0];
	ASSERT_EQ (send2->hash (), refused.target);
	ASSERT_EQ (nano::block_processor::rollback_outcome::refused, refused.outcome);
	ASSERT_TRUE (refused.blocks.empty ());

	// The first send takes the second send and the open block with it, in removal order
	auto const & rolled_back = results.value ()[1];
	ASSERT_EQ (send1->hash (), rolled_back.target);
	ASSERT_EQ (nano::block_processor::rollback_outcome::rolled_back, rolled_back.outcome);
	ASSERT_EQ (3, rolled_back.blocks.size ());
	ASSERT_EQ (send2->hash (), rolled_back.blocks[0]->hash ());
	ASSERT_EQ (open1->hash (), rolled_back.blocks[1]->hash ());
	ASSERT_EQ (send1->hash (), rolled_back.blocks[2]->hash ());

	// The open block went with the first send, and genesis is cemented
	auto const & missing = results.value ()[2];
	ASSERT_EQ (open1->hash (), missing.target);
	ASSERT_EQ (nano::block_processor::rollback_outcome::missing, missing.outcome);
	ASSERT_TRUE (missing.blocks.empty ());
	auto const & cemented = results.value ()[3];
	ASSERT_EQ (nano::dev::genesis->hash (), cemented.target);
	ASSERT_EQ (nano::block_processor::rollback_outcome::cemented, cemented.outcome);
	ASSERT_TRUE (cemented.blocks.empty ());

	// The filter was asked for the two sends only, each time on the processing thread holding the writer
	ASSERT_EQ (2, calls.size ());
	ASSERT_EQ (send2->hash (), calls[0].hash);
	ASSERT_TRUE (calls[0].on_processing_thread);
	ASSERT_TRUE (calls[0].holds_writer);
	ASSERT_EQ (send1->hash (), calls[1].hash);
	ASSERT_TRUE (calls[1].on_processing_thread);
	ASSERT_TRUE (calls[1].holds_writer);

	// The removal is committed by the time the request returns
	ASSERT_FALSE (node.block_or_pruned_exists (send1->hash ()));
	ASSERT_FALSE (node.block_or_pruned_exists (send2->hash ()));
	ASSERT_FALSE (node.block_or_pruned_exists (open1->hash ()));
	ASSERT_EQ (1, node.ledger.block_count ());

	// The rolled back target is counted once as a ledger rollback, not as a forced one
	ASSERT_EQ (1, node.stats.count (nano::stat::type::ledger, nano::stat::detail::rollback));
	ASSERT_EQ (0, node.stats.count (nano::stat::type::ledger, nano::stat::detail::rollback_failed));
	ASSERT_EQ (0, node.stats.count (nano::stat::type::block_processor, nano::stat::detail::forced_rollback));

	// The observers are told once, with the removed blocks and the root of the rolled back target, and the notification is counted after them
	ASSERT_TIMELY_EQ (5s, 1, node.stats.count (nano::stat::type::block_processor, nano::stat::detail::notify_rolled_back));
	ASSERT_EQ (1, observed->size ());
	auto const notification = observed.lock ()->front ();
	ASSERT_EQ ((std::vector<nano::block_hash>{ send2->hash (), open1->hash (), send1->hash () }), notification.first);
	ASSERT_EQ (send1->qualified_root (), notification.second);
}

/*
 * A rollback the ledger stops at a cemented dependent fails, and lists the blocks it removed before getting there
 */
TEST (block_processor, rollback_blocking_failed)
{
	nano::test::system system;
	auto & node = *system.add_node ();

	// A send received by an open block, with a later send on top of it
	nano::keypair key1;
	nano::keypair key2;
	nano::block_builder builder;
	auto send1 = builder
				 .state ()
				 .account (nano::dev::genesis_key.pub)
				 .previous (nano::dev::genesis->hash ())
				 .representative (nano::dev::genesis_key.pub)
				 .balance (nano::dev::constants.genesis_amount - 1)
				 .link (key1.pub)
				 .sign (nano::dev::genesis_key.prv, nano::dev::genesis_key.pub)
				 .work (*system.work.generate (nano::dev::genesis->hash ()))
				 .build ();
	auto send2 = builder
				 .state ()
				 .account (nano::dev::genesis_key.pub)
				 .previous (send1->hash ())
				 .representative (nano::dev::genesis_key.pub)
				 .balance (nano::dev::constants.genesis_amount - 2)
				 .link (key2.pub)
				 .sign (nano::dev::genesis_key.prv, nano::dev::genesis_key.pub)
				 .work (*system.work.generate (send1->hash ()))
				 .build ();
	auto open1 = builder
				 .state ()
				 .account (key1.pub)
				 .previous (0)
				 .representative (key1.pub)
				 .balance (1)
				 .link (send1->hash ())
				 .sign (key1.prv, key1.pub)
				 .work (*system.work.generate (key1.pub))
				 .build ();
	ASSERT_EQ (nano::block_status::progress, node.process (send1));
	ASSERT_EQ (nano::block_status::progress, node.process (send2));
	ASSERT_EQ (nano::block_status::progress, node.process (open1));

	// Only the open block is cemented, through its account's confirmation height
	{
		auto transaction = node.ledger.tx_begin_write ();
		node.store.confirmation_height.put (transaction, key1.pub, { 1, open1->hash () });
	}

	// The first send's rollback removes the later send, then stops at the cemented open block
	auto const results = node.block_processor.rollback_blocking ({ .targets = { send1->hash () } });
	ASSERT_TRUE (results.has_value ());
	ASSERT_EQ (1, results.value ().size ());
	auto const & result = results.value ().front ();
	ASSERT_EQ (send1->hash (), result.target);
	ASSERT_EQ (nano::block_processor::rollback_outcome::failed, result.outcome);
	ASSERT_EQ (1, result.blocks.size ());
	ASSERT_EQ (send2->hash (), result.blocks.front ()->hash ());

	// The first send and the open block stay
	ASSERT_TRUE (node.block_or_pruned_exists (send1->hash ()));
	ASSERT_TRUE (node.block_or_pruned_exists (open1->hash ()));
	ASSERT_FALSE (node.block_or_pruned_exists (send2->hash ()));

	// The rollback is counted as a failed ledger rollback, and the later send it removed is still notified
	ASSERT_EQ (1, node.stats.count (nano::stat::type::ledger, nano::stat::detail::rollback_failed));
	ASSERT_EQ (0, node.stats.count (nano::stat::type::ledger, nano::stat::detail::rollback));
	ASSERT_TIMELY_EQ (5s, 1, node.stats.count (nano::stat::type::block_processor, nano::stat::detail::notify_rolled_back));
}

/*
 * A request attempts no further target once it removed max_blocks blocks, while a target it does attempt goes with all its dependents
 */
TEST (block_processor, rollback_blocking_max_blocks)
{
	nano::test::system system;
	auto & node = *system.add_node ();

	// Two sends from genesis and the open block receiving the first one
	nano::keypair key1;
	nano::keypair key2;
	nano::block_builder builder;
	auto send1 = builder
				 .state ()
				 .account (nano::dev::genesis_key.pub)
				 .previous (nano::dev::genesis->hash ())
				 .representative (nano::dev::genesis_key.pub)
				 .balance (nano::dev::constants.genesis_amount - 1)
				 .link (key1.pub)
				 .sign (nano::dev::genesis_key.prv, nano::dev::genesis_key.pub)
				 .work (*system.work.generate (nano::dev::genesis->hash ()))
				 .build ();
	auto send2 = builder
				 .state ()
				 .account (nano::dev::genesis_key.pub)
				 .previous (send1->hash ())
				 .representative (nano::dev::genesis_key.pub)
				 .balance (nano::dev::constants.genesis_amount - 2)
				 .link (key2.pub)
				 .sign (nano::dev::genesis_key.prv, nano::dev::genesis_key.pub)
				 .work (*system.work.generate (send1->hash ()))
				 .build ();
	auto open1 = builder
				 .state ()
				 .account (key1.pub)
				 .previous (0)
				 .representative (key1.pub)
				 .balance (1)
				 .link (send1->hash ())
				 .sign (key1.prv, key1.pub)
				 .work (*system.work.generate (key1.pub))
				 .build ();
	ASSERT_EQ (nano::block_status::progress, node.process (send1));
	ASSERT_EQ (nano::block_status::progress, node.process (send2));
	ASSERT_EQ (nano::block_status::progress, node.process (open1));

	// The open block alone reaches the limit of one block, so the second send is not attempted
	auto const results1 = node.block_processor.rollback_blocking ({ .targets = { open1->hash (), send2->hash () }, .max_blocks = 1 });
	ASSERT_TRUE (results1.has_value ());
	ASSERT_EQ (1, results1.value ().size ());
	ASSERT_EQ (open1->hash (), results1.value ().front ().target);
	ASSERT_EQ (nano::block_processor::rollback_outcome::rolled_back, results1.value ().front ().outcome);
	ASSERT_EQ (1, results1.value ().front ().blocks.size ());
	ASSERT_FALSE (node.block_or_pruned_exists (open1->hash ()));
	ASSERT_TRUE (node.block_or_pruned_exists (send2->hash ()));

	// The first send goes with the second one past the limit, and genesis after it is not attempted
	auto const results2 = node.block_processor.rollback_blocking ({ .targets = { send1->hash (), nano::dev::genesis->hash () }, .max_blocks = 1 });
	ASSERT_TRUE (results2.has_value ());
	ASSERT_EQ (1, results2.value ().size ());
	ASSERT_EQ (send1->hash (), results2.value ().front ().target);
	ASSERT_EQ (nano::block_processor::rollback_outcome::rolled_back, results2.value ().front ().outcome);
	ASSERT_EQ (2, results2.value ().front ().blocks.size ());
	ASSERT_EQ (send2->hash (), results2.value ().front ().blocks[0]->hash ());
	ASSERT_EQ (send1->hash (), results2.value ().front ().blocks[1]->hash ());
	ASSERT_EQ (1, node.ledger.block_count ());
}

/*
 * A rollback request is served while block processing waits on the backlog throttle, which keeps holding the queued blocks back afterwards
 */
TEST (block_processor, rollback_blocking_while_throttled)
{
	nano::test::system system;

	nano::node_config node_config;
	// Throttle for a minute once more than three blocks are unconfirmed, with nothing else rolling back
	node_config.max_backlog = 2;
	node_config.backlog_scan->enable = false;
	node_config.bounded_backlog->enable = false;
	node_config.block_processor->backlog_throttle = 1min;
	node_config.block_processor->backlog_throttle_max = 1min;
	auto & node = *system.add_node (node_config);

	// Five unconfirmed sends put the backlog over the threshold
	nano::keypair key;
	nano::block_builder builder;
	std::vector<std::shared_ptr<nano::block>> sends;
	auto latest = nano::dev::genesis->hash ();

	for (int n = 1; n <= 5; ++n)
	{
		auto send = builder
					.state ()
					.account (nano::dev::genesis_key.pub)
					.previous (latest)
					.representative (nano::dev::genesis_key.pub)
					.balance (nano::dev::constants.genesis_amount - n)
					.link (key.pub)
					.sign (nano::dev::genesis_key.prv, nano::dev::genesis_key.pub)
					.work (*system.work.generate (latest))
					.build ();
		ASSERT_EQ (nano::block_status::progress, node.process (send));
		latest = send->hash ();
		sends.push_back (send);
	}

	// A queued block that does not depend on the last send makes the processing thread wait on the throttle
	auto open = builder
				.state ()
				.account (key.pub)
				.previous (0)
				.representative (key.pub)
				.balance (1)
				.link (sends.front ()->hash ())
				.sign (key.prv, key.pub)
				.work (*system.work.generate (key.pub))
				.build ();
	ASSERT_TRUE (node.block_processor.add (open, nano::block_source::live));
	ASSERT_TIMELY_EQ (5s, 1, node.stats.count (nano::stat::type::block_processor, nano::stat::detail::cooldown_backlog));

	// The request is served while the throttle lasts
	auto const results = node.block_processor.rollback_blocking ({ .targets = { sends.back ()->hash () } });
	ASSERT_TRUE (results.has_value ());
	ASSERT_EQ (1, results.value ().size ());
	ASSERT_EQ (nano::block_processor::rollback_outcome::rolled_back, results.value ().front ().outcome);
	ASSERT_FALSE (node.block_or_pruned_exists (sends.back ()->hash ()));

	// The backlog is still over the threshold, so the same throttle keeps the open block queued
	ASSERT_EQ (1, node.block_processor.size ());
	ASSERT_FALSE (node.block_or_pruned_exists (open->hash ()));
	ASSERT_EQ (1, node.stats.count (nano::stat::type::block_processor, nano::stat::detail::cooldown_backlog));
}

/*
 * A stopped processor refuses a rollback request at once instead of queueing it
 */
TEST (block_processor, rollback_blocking_after_stop)
{
	nano::test::system system;
	auto & node = *system.add_node ();

	node.block_processor.stop ();

	// The request returns without an outcome and is counted as refused, not as queued
	auto const results = node.block_processor.rollback_blocking ({ .targets = { nano::dev::genesis->hash () } });
	ASSERT_FALSE (results.has_value ());
	ASSERT_EQ (1, node.stats.count (nano::stat::type::block_processor, nano::stat::detail::rollback_request_refused));
	ASSERT_EQ (0, node.stats.count (nano::stat::type::block_processor, nano::stat::detail::rollback_request));
}

/*
 * A rollback request still queued when the processor stops returns without an outcome, instead of waiting for a promise nobody would keep
 */
TEST (block_processor, rollback_blocking_released_on_stop)
{
	nano::test::system system;
	auto & node = *system.add_node ();

	// An unconfirmed send to request a rollback of
	nano::keypair key;
	nano::block_builder builder;
	auto send = builder
				.state ()
				.account (nano::dev::genesis_key.pub)
				.previous (nano::dev::genesis->hash ())
				.representative (nano::dev::genesis_key.pub)
				.balance (nano::dev::constants.genesis_amount - 1)
				.link (key.pub)
				.sign (nano::dev::genesis_key.prv, nano::dev::genesis_key.pub)
				.work (*system.work.generate (nano::dev::genesis->hash ()))
				.build ();
	ASSERT_EQ (nano::block_status::progress, node.process (send));

	// A processor that never runs keeps the request queued until it stops
	idle_block_processor idle{ node };

	// The request waits on another thread, it returns only once it is served or dropped
	std::atomic<bool> returned{ false };
	std::optional<std::deque<nano::block_processor::rollback_target_result>> results;
	std::thread waiter{ [&] () {
		results = idle.processor.rollback_blocking ({ .targets = { send->hash () } });
		returned = true;
	} };

	// Once the request is queued, only stop () can release the waiter, checked without returning early so the waiter is always joined
	EXPECT_TIMELY (5s, 1 == node.stats.count (nano::stat::type::block_processor, nano::stat::detail::rollback_request));
	EXPECT_FALSE (returned);

	// Stopping drops the request, which releases the waiter without an outcome and leaves the send in place
	idle.processor.stop ();
	waiter.join ();
	ASSERT_TRUE (returned);
	ASSERT_FALSE (results.has_value ());
	ASSERT_EQ (1, node.stats.count (nano::stat::type::block_processor, nano::stat::detail::rollback_request_dropped));
	ASSERT_TRUE (node.block_or_pruned_exists (send->hash ()));
}

/*
 * Rollback requests that keep coming while a block waits on the backlog throttle are served only until the throttle's deadline, then the block goes ahead of the next request
 */
TEST (block_processor, rollback_blocking_throttle_deadline)
{
	nano::test::system system;

	nano::node_config node_config;
	// Throttle for half a second once more than three blocks are unconfirmed, with nothing else rolling back
	node_config.max_backlog = 2;
	node_config.backlog_scan->enable = false;
	node_config.bounded_backlog->enable = false;
	node_config.block_processor->backlog_throttle = 500ms;
	node_config.block_processor->backlog_throttle_max = 500ms;
	auto & node = *system.add_node (node_config);

	// Five unconfirmed sends put the backlog over the threshold
	nano::keypair key;
	nano::block_builder builder;
	std::vector<std::shared_ptr<nano::block>> sends;
	auto latest = nano::dev::genesis->hash ();

	for (int n = 1; n <= 5; ++n)
	{
		auto send = builder
					.state ()
					.account (nano::dev::genesis_key.pub)
					.previous (latest)
					.representative (nano::dev::genesis_key.pub)
					.balance (nano::dev::constants.genesis_amount - n)
					.link (key.pub)
					.sign (nano::dev::genesis_key.prv, nano::dev::genesis_key.pub)
					.work (*system.work.generate (latest))
					.build ();
		ASSERT_EQ (nano::block_status::progress, node.process (send));
		latest = send->hash ();
		sends.push_back (send);
	}

	// A first request holds the processing thread until its gate opens, then refuses its target
	nano::test::shared_gate holder_gate;
	std::thread holder{ [&] () {
		auto const hold = [holder_gate] (nano::block_hash const &) {
			holder_gate.wait ();
			return false;
		};
		node.block_processor.rollback_blocking ({ .targets = { sends[0]->hash () }, .filter = hold });
	} };
	EXPECT_TIMELY (5s, 1 == holder_gate.waiting ());

	// Meanwhile a block that does not depend on the sends queues up, and a second request whose filter notes whether the block has landed, then holds the processing thread until its own gate opens
	auto open = builder
				.state ()
				.account (key.pub)
				.previous (0)
				.representative (key.pub)
				.balance (1)
				.link (sends.front ()->hash ())
				.sign (key.prv, key.pub)
				.work (*system.work.generate (key.pub))
				.build ();
	EXPECT_TRUE (node.block_processor.add (open, nano::block_source::live));
	nano::test::shared_gate gate;
	std::optional<bool> throttled_saw_block;
	std::thread throttled{ [&] () {
		auto const hold = [&] (nano::block_hash const &) {
			throttled_saw_block = node.block_or_pruned_exists (open->hash ());
			gate.wait ();
			return false;
		};
		node.block_processor.rollback_blocking ({ .targets = { sends[1]->hash () }, .filter = hold });
	} };
	EXPECT_TIMELY (5s, 2 == node.stats.count (nano::stat::type::block_processor, nano::stat::detail::rollback_request));

	// Released, the processing thread starts the throttle for the block and serves the second request during it
	holder_gate.open ();
	EXPECT_TIMELY (5s, 1 == gate.waiting ());
	EXPECT_EQ (1, node.stats.count (nano::stat::type::block_processor, nano::stat::detail::cooldown_backlog));

	// A third request queues behind it, its filter notes whether the block has landed by the time it is asked
	std::optional<bool> next_saw_block;
	std::thread next{ [&] () {
		auto const note = [&] (nano::block_hash const &) {
			next_saw_block = node.block_or_pruned_exists (open->hash ());
			return false;
		};
		node.block_processor.rollback_blocking ({ .targets = { sends[2]->hash () }, .filter = note });
	} };
	EXPECT_TIMELY (5s, 3 == node.stats.count (nano::stat::type::block_processor, nano::stat::detail::rollback_request));

	// The throttle's deadline passes while the second request holds the processing thread, everything up to the joins is checked without returning early so the threads are always joined
	WAIT (1s);
	gate.open ();
	holder.join ();
	throttled.join ();
	next.join ();

	// The second request was served while the block waited, and once the deadline had passed the block went ahead of the third request
	ASSERT_EQ (std::make_optional (false), throttled_saw_block);
	ASSERT_EQ (std::make_optional (true), next_saw_block);
	ASSERT_EQ (1, node.stats.count (nano::stat::type::block_processor, nano::stat::detail::cooldown_backlog));
}

/*
 * Between two batches of blocks the processing thread serves one rollback request, so requests queued faster than they are served do not hold a block back
 */
TEST (block_processor, rollback_blocking_between_batches)
{
	nano::test::system system;
	auto & node = *system.add_node ();

	// Four sends from genesis for the requests to name, and a fifth to queue as a block
	nano::keypair key;
	nano::block_builder builder;
	std::vector<std::shared_ptr<nano::block>> sends;
	auto latest = nano::dev::genesis->hash ();

	for (int n = 1; n <= 5; ++n)
	{
		auto send = builder
					.state ()
					.account (nano::dev::genesis_key.pub)
					.previous (latest)
					.representative (nano::dev::genesis_key.pub)
					.balance (nano::dev::constants.genesis_amount - n)
					.link (key.pub)
					.sign (nano::dev::genesis_key.prv, nano::dev::genesis_key.pub)
					.work (*system.work.generate (latest))
					.build ();
		latest = send->hash ();
		sends.push_back (send);
	}

	for (int n = 0; n < 4; ++n)
	{
		ASSERT_EQ (nano::block_status::progress, node.process (sends[n]));
	}

	// The first request's filter holds the processing thread until the gate opens, then refuses its target
	nano::test::shared_gate gate;
	std::thread first{ [&] () {
		auto const hold = [gate] (nano::block_hash const &) {
			gate.wait ();
			return false;
		};
		node.block_processor.rollback_blocking ({ .targets = { sends[0]->hash () }, .filter = hold });
	} };
	EXPECT_TIMELY (5s, 1 == gate.waiting ());

	// Three more requests queue behind it, each filter notes whether the block has landed by the time it is asked, then refuses its target
	nano::test::shared_locked<std::vector<bool>> landed;
	std::vector<std::thread> others;

	for (int n = 1; n <= 3; ++n)
	{
		others.emplace_back ([&, n] () {
			auto const note_landed = [&] (nano::block_hash const &) {
				landed->push_back (node.block_or_pruned_exists (sends[4]->hash ()));
				return false;
			};
			node.block_processor.rollback_blocking ({ .targets = { sends[n]->hash () }, .filter = note_landed });
		});
	}

	EXPECT_TIMELY (5s, 4 == node.stats.count (nano::stat::type::block_processor, nano::stat::detail::rollback_request));

	// The block queues behind the requests, everything up to the joins is checked without returning early so the threads are always joined
	EXPECT_TRUE (node.block_processor.add (sends[4], nano::block_source::live));
	EXPECT_EQ (1, node.block_processor.size ());

	// Once released, the processing thread finishes the request it holds and processes the block before serving the next request
	gate.open ();
	first.join ();

	for (auto & thread : others)
	{
		thread.join ();
	}

	// Every request queued with the block found it landed
	auto const answers = *landed.lock ();
	ASSERT_EQ (3, answers.size ());
	ASSERT_EQ (3, std::count (answers.begin (), answers.end (), true));
}

/*
 * A processor told to stop while it serves a rollback request starts no further batch, the blocks queued behind the request are dropped
 */
TEST (block_processor, rollback_blocking_stopped_while_serving)
{
	nano::test::system system;
	auto & node = *system.add_node ();

	// A send for the request to name, and a second one to queue behind it
	nano::keypair key;
	nano::block_builder builder;
	auto send1 = builder
				 .state ()
				 .account (nano::dev::genesis_key.pub)
				 .previous (nano::dev::genesis->hash ())
				 .representative (nano::dev::genesis_key.pub)
				 .balance (nano::dev::constants.genesis_amount - 1)
				 .link (key.pub)
				 .sign (nano::dev::genesis_key.prv, nano::dev::genesis_key.pub)
				 .work (*system.work.generate (nano::dev::genesis->hash ()))
				 .build ();
	auto send2 = builder
				 .state ()
				 .account (nano::dev::genesis_key.pub)
				 .previous (send1->hash ())
				 .representative (nano::dev::genesis_key.pub)
				 .balance (nano::dev::constants.genesis_amount - 2)
				 .link (key.pub)
				 .sign (nano::dev::genesis_key.prv, nano::dev::genesis_key.pub)
				 .work (*system.work.generate (send1->hash ()))
				 .build ();
	ASSERT_EQ (nano::block_status::progress, node.process (send1));

	// The request's filter holds the processing thread until the gate opens, then refuses its target
	nano::test::shared_gate gate;
	std::thread requester{ [&] () {
		auto const hold = [gate] (nano::block_hash const &) {
			gate.wait ();
			return false;
		};
		node.block_processor.rollback_blocking ({ .targets = { send1->hash () }, .filter = hold });
	} };
	EXPECT_TIMELY (5s, 1 == gate.waiting ());

	// The second send queues behind the request, and copies of it are queued until the processor, told to stop on another thread, refuses one
	EXPECT_TRUE (node.block_processor.add (send2, nano::block_source::local));
	std::thread stopper{ [&] () {
		node.block_processor.stop ();
	} };
	EXPECT_TIMELY (5s, !node.block_processor.add (send2, nano::block_source::local));

	// Released, the processing thread finishes the request and exits, everything up to the joins is checked without returning early so the threads are always joined
	gate.open ();
	requester.join ();
	stopper.join ();

	// No block was processed, the queued copies were dropped
	ASSERT_EQ (0, node.stats.count (nano::stat::type::block_processor_result));
	ASSERT_FALSE (node.block_or_pruned_exists (send2->hash ()));
	ASSERT_EQ (0, node.block_processor.size ());
}

/*
 * A processor told to stop while it serves a rollback request during the backlog throttle starts no batch afterwards, the block waiting on the throttle is dropped
 */
TEST (block_processor, rollback_blocking_stopped_while_throttled)
{
	nano::test::system system;

	nano::node_config node_config;
	// Throttle for a minute once more than three blocks are unconfirmed, with nothing else rolling back
	node_config.max_backlog = 2;
	node_config.backlog_scan->enable = false;
	node_config.bounded_backlog->enable = false;
	node_config.block_processor->backlog_throttle = 1min;
	node_config.block_processor->backlog_throttle_max = 1min;
	auto & node = *system.add_node (node_config);

	// Five unconfirmed sends put the backlog over the threshold
	nano::keypair key;
	nano::block_builder builder;
	std::vector<std::shared_ptr<nano::block>> sends;
	auto latest = nano::dev::genesis->hash ();

	for (int n = 1; n <= 5; ++n)
	{
		auto send = builder
					.state ()
					.account (nano::dev::genesis_key.pub)
					.previous (latest)
					.representative (nano::dev::genesis_key.pub)
					.balance (nano::dev::constants.genesis_amount - n)
					.link (key.pub)
					.sign (nano::dev::genesis_key.prv, nano::dev::genesis_key.pub)
					.work (*system.work.generate (latest))
					.build ();
		ASSERT_EQ (nano::block_status::progress, node.process (send));
		latest = send->hash ();
		sends.push_back (send);
	}

	// A queued block that does not depend on the sends makes the processing thread wait on the throttle
	auto open = builder
				.state ()
				.account (key.pub)
				.previous (0)
				.representative (key.pub)
				.balance (1)
				.link (sends.front ()->hash ())
				.sign (key.prv, key.pub)
				.work (*system.work.generate (key.pub))
				.build ();
	ASSERT_TRUE (node.block_processor.add (open, nano::block_source::live));
	ASSERT_TIMELY_EQ (5s, 1, node.stats.count (nano::stat::type::block_processor, nano::stat::detail::cooldown_backlog));

	// A request served during the throttle holds the processing thread until the gate opens, then refuses its target
	nano::test::shared_gate gate;
	std::thread requester{ [&] () {
		auto const hold = [gate] (nano::block_hash const &) {
			gate.wait ();
			return false;
		};
		node.block_processor.rollback_blocking ({ .targets = { sends[0]->hash () }, .filter = hold });
	} };
	EXPECT_TIMELY (5s, 1 == gate.waiting ());

	// The processor is told to stop on another thread while the request holds it, copies of the block are queued until it refuses one
	std::thread stopper{ [&] () {
		node.block_processor.stop ();
	} };
	EXPECT_TIMELY (5s, !node.block_processor.add (open, nano::block_source::local));

	// Released, the processing thread finishes the request and exits, everything up to the joins is checked without returning early so the threads are always joined
	gate.open ();
	requester.join ();
	stopper.join ();

	// No block was processed, the waiting block and its copies were dropped
	ASSERT_EQ (0, node.stats.count (nano::stat::type::block_processor_result));
	ASSERT_FALSE (node.block_or_pruned_exists (open->hash ()));
	ASSERT_EQ (0, node.block_processor.size ());
}
