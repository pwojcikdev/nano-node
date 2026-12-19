#include <nano/lib/blockbuilders.hpp>
#include <nano/lib/blocks.hpp>
#include <nano/lib/config.hpp>
#include <nano/lib/logging.hpp>
#include <nano/lib/stats.hpp>
#include <nano/lib/work.hpp>
#include <nano/secure/ledger.hpp>
#include <nano/secure/ledger_set_any.hpp>
#include <nano/store/ledger/confirmation_height.hpp>
#include <nano/store/ledger/pending.hpp>
#include <nano/test_common/hooked_backend.hpp>
#include <nano/test_common/ledger_context.hpp>
#include <nano/test_common/store_dump.hpp>
#include <nano/test_common/testutil.hpp>

#include <gtest/gtest.h>

#include <boost/thread.hpp>

#include <algorithm>
#include <deque>
#include <functional>
#include <map>
#include <random>
#include <string>
#include <string_view>
#include <unordered_set>
#include <vector>

namespace
{
// A test account with the head, balance and representative its next block builds on
struct test_chain
{
	nano::keypair key;
	nano::block_hash head{ 0 };
	nano::uint128_t balance{ 0 };
	nano::account representative{ 0 };
};

// The genesis account as the dev ledger starts
test_chain genesis_chain ()
{
	return { .key = nano::dev::genesis_key, .head = nano::dev::genesis->hash (), .balance = nano::dev::constants.genesis_amount, .representative = nano::dev::genesis_key.pub };
}

// A new account without blocks, which represents itself
test_chain fresh_chain ()
{
	test_chain chain;
	chain.representative = chain.key.pub;
	return chain;
}

// The root the chain's next block is worked on: its head, or its account before it has blocks
nano::root next_root (test_chain const & chain)
{
	return chain.head.is_zero () ? nano::root{ chain.key.pub } : nano::root{ chain.head };
}

// A state block sending the amount from the chain to the destination
std::shared_ptr<nano::block> state_send (nano::work_pool & pool, test_chain & chain, nano::account const & destination, nano::uint128_t const & amount)
{
	chain.balance -= amount;
	nano::block_builder builder;
	auto block = builder
				 .state ()
				 .account (chain.key.pub)
				 .previous (chain.head)
				 .representative (chain.representative)
				 .balance (chain.balance)
				 .link (destination)
				 .sign (chain.key.prv, chain.key.pub)
				 .work (*pool.generate (next_root (chain)))
				 .build ();
	chain.head = block->hash ();
	return block;
}

// A state block receiving the amount the send sent, which opens the chain when it has no blocks
std::shared_ptr<nano::block> state_receive (nano::work_pool & pool, test_chain & chain, nano::block_hash const & send, nano::uint128_t const & amount)
{
	chain.balance += amount;
	nano::block_builder builder;
	auto block = builder
				 .state ()
				 .account (chain.key.pub)
				 .previous (chain.head)
				 .representative (chain.representative)
				 .balance (chain.balance)
				 .link (send)
				 .sign (chain.key.prv, chain.key.pub)
				 .work (*pool.generate (next_root (chain)))
				 .build ();
	chain.head = block->hash ();
	return block;
}

// A state block moving the chain's weight to another representative
std::shared_ptr<nano::block> state_change (nano::work_pool & pool, test_chain & chain, nano::account const & representative)
{
	chain.representative = representative;
	nano::block_builder builder;
	auto block = builder
				 .state ()
				 .account (chain.key.pub)
				 .previous (chain.head)
				 .representative (chain.representative)
				 .balance (chain.balance)
				 .link (0)
				 .sign (chain.key.prv, chain.key.pub)
				 .work (*pool.generate (next_root (chain)))
				 .build ();
	chain.head = block->hash ();
	return block;
}

// An epoch block signed by the dev network's epoch signer, which opens the chain without a representative when it has no blocks
std::shared_ptr<nano::block> epoch_upgrade (nano::work_pool & pool, test_chain & chain, nano::epoch epoch)
{
	auto const representative = chain.head.is_zero () ? nano::account{ 0 } : chain.representative;
	nano::block_builder builder;
	auto block = builder
				 .state ()
				 .account (chain.key.pub)
				 .previous (chain.head)
				 .representative (representative)
				 .balance (chain.balance)
				 .link (nano::dev::network_params.ledger.epochs.link (epoch))
				 .sign (nano::dev::genesis_key.prv, nano::dev::genesis_key.pub)
				 .work (*pool.generate (next_root (chain)))
				 .build ();
	chain.head = block->hash ();
	return block;
}

// A legacy send of the amount from the chain to the destination
std::shared_ptr<nano::block> legacy_send (nano::work_pool & pool, test_chain & chain, nano::account const & destination, nano::uint128_t const & amount)
{
	chain.balance -= amount;
	nano::block_builder builder;
	auto block = builder
				 .send ()
				 .previous (chain.head)
				 .destination (destination)
				 .balance (chain.balance)
				 .sign (chain.key.prv, chain.key.pub)
				 .work (*pool.generate (chain.head))
				 .build ();
	chain.head = block->hash ();
	return block;
}

// A legacy open receiving the amount the send sent
std::shared_ptr<nano::block> legacy_open (nano::work_pool & pool, test_chain & chain, nano::block_hash const & send, nano::uint128_t const & amount)
{
	chain.balance += amount;
	nano::block_builder builder;
	auto block = builder
				 .open ()
				 .source (send)
				 .representative (chain.representative)
				 .account (chain.key.pub)
				 .sign (chain.key.prv, chain.key.pub)
				 .work (*pool.generate (chain.key.pub))
				 .build ();
	chain.head = block->hash ();
	return block;
}

// A legacy receive of the amount the send sent
std::shared_ptr<nano::block> legacy_receive (nano::work_pool & pool, test_chain & chain, nano::block_hash const & send, nano::uint128_t const & amount)
{
	chain.balance += amount;
	nano::block_builder builder;
	auto block = builder
				 .receive ()
				 .previous (chain.head)
				 .source (send)
				 .sign (chain.key.prv, chain.key.pub)
				 .work (*pool.generate (chain.head))
				 .build ();
	chain.head = block->hash ();
	return block;
}

// A legacy change of the chain's representative
std::shared_ptr<nano::block> legacy_change (nano::work_pool & pool, test_chain & chain, nano::account const & representative)
{
	chain.representative = representative;
	nano::block_builder builder;
	auto block = builder
				 .change ()
				 .previous (chain.head)
				 .representative (chain.representative)
				 .sign (chain.key.prv, chain.key.pub)
				 .work (*pool.generate (chain.head))
				 .build ();
	chain.head = block->hash ();
	return block;
}

// The hashes of the blocks in order, which an assertion prints readably
std::vector<nano::block_hash> hashes (std::deque<std::shared_ptr<nano::block>> const & blocks)
{
	std::vector<nano::block_hash> result;
	for (auto const & block : blocks)
	{
		result.push_back (block->hash ());
	}
	return result;
}

// Point accesses of one operation, per table
struct access_counts
{
	std::map<std::string_view, size_t> reads; // Gets and probes per table
	std::map<std::string_view, size_t> writes; // Puts and deletions per table
};

// Counts the point accesses the operation makes through the hooked backend
access_counts count_accesses (nano::test::hooked_backend & backend, std::function<void ()> const & operation)
{
	access_counts counts;
	backend.before_access = [&counts] (nano::test::point_access const & access) {
		auto const read = access.kind == nano::test::access_kind::get || access.kind == nano::test::access_kind::exists;
		auto & counted = read ? counts.reads : counts.writes;
		++counted[nano::store::to_string (access.table)];
	};
	operation ();
	backend.before_access = nullptr;
	return counts;
}
}

/*
 * A send whose receive is in the ledger waits until the destination's chain is rolled back down to that receive.
 * Along a relay through three accounts every block comes off after the blocks that depend on it, and the store ends as it was before the first send.
 */
TEST (ledger_rollback, relay)
{
	auto ctx = nano::test::ledger_empty ();
	auto & ledger = ctx.ledger ();
	auto & pool = ctx.pool ();
	auto transaction = ledger.tx_begin_write ();
	auto genesis = genesis_chain ();
	auto a = fresh_chain ();
	auto b = fresh_chain ();
	auto c = fresh_chain ();

	// Genesis funds a, which funds b, which funds c
	auto const before = nano::test::dump_store (ctx.store (), transaction);
	auto const send_genesis = state_send (pool, genesis, a.key.pub, 300);
	auto const open_a = state_receive (pool, a, send_genesis->hash (), 300);
	auto const send_a = state_send (pool, a, b.key.pub, 200);
	auto const open_b = state_receive (pool, b, send_a->hash (), 200);
	auto const send_b = state_send (pool, b, c.key.pub, 100);
	auto const open_c = state_receive (pool, c, send_b->hash (), 100);
	for (auto const & block : { send_genesis, open_a, send_a, open_b, send_b, open_c })
	{
		ASSERT_EQ (nano::block_status::progress, ledger.process (transaction, block));
	}

	// Rolling back the first send takes every later block along, the deepest account's first
	auto const result = ledger.rollback (transaction, send_genesis->hash ());
	ASSERT_EQ (nano::rollback_status::rolled_back, result.status);
	ASSERT_EQ (hashes ({ open_c, send_b, open_b, send_a, open_a, send_genesis }), hashes (result.blocks));

	// The store holds exactly what it held before the first send
	ASSERT_EQ (std::vector<std::string>{}, nano::test::dump_difference (before, nano::test::dump_store (ctx.store (), transaction)));
}

/*
 * Sends from one account to several that each received theirs come off the sender's chain from its head down, each right after the block that received it.
 */
TEST (ledger_rollback, fan_out)
{
	auto ctx = nano::test::ledger_empty ();
	auto & ledger = ctx.ledger ();
	auto & pool = ctx.pool ();
	auto transaction = ledger.tx_begin_write ();
	auto genesis = genesis_chain ();
	auto a = fresh_chain ();
	auto b = fresh_chain ();
	auto c = fresh_chain ();

	// Genesis funds a, b and c in that order, and each opens with its send
	auto const before = nano::test::dump_store (ctx.store (), transaction);
	auto const send_a = state_send (pool, genesis, a.key.pub, 100);
	auto const send_b = state_send (pool, genesis, b.key.pub, 200);
	auto const send_c = state_send (pool, genesis, c.key.pub, 300);
	auto const open_a = state_receive (pool, a, send_a->hash (), 100);
	auto const open_b = state_receive (pool, b, send_b->hash (), 200);
	auto const open_c = state_receive (pool, c, send_c->hash (), 300);
	for (auto const & block : { send_a, send_b, send_c, open_a, open_b, open_c })
	{
		ASSERT_EQ (nano::block_status::progress, ledger.process (transaction, block));
	}

	// Rolling back the first send pairs each later send with its open block, starting at the head
	auto const result = ledger.rollback (transaction, send_a->hash ());
	ASSERT_EQ (nano::rollback_status::rolled_back, result.status);
	ASSERT_EQ (hashes ({ open_c, send_c, open_b, send_b, open_a, send_a }), hashes (result.blocks));

	// The store holds exactly what it held before the first send
	ASSERT_EQ (std::vector<std::string>{}, nano::test::dump_difference (before, nano::test::dump_store (ctx.store (), transaction)));
}

/*
 * A send to its own account never waits on another chain: its receive sits above it on the same chain and comes off first.
 */
TEST (ledger_rollback, self_send)
{
	auto ctx = nano::test::ledger_empty ();
	auto & ledger = ctx.ledger ();
	auto & pool = ctx.pool ();
	auto transaction = ledger.tx_begin_write ();
	auto genesis = genesis_chain ();
	nano::keypair representative;

	// Genesis sends to itself, receives it and then changes its representative
	auto const before = nano::test::dump_store (ctx.store (), transaction);
	auto const send = state_send (pool, genesis, genesis.key.pub, 100);
	auto const receive = state_receive (pool, genesis, send->hash (), 100);
	auto const change = state_change (pool, genesis, representative.pub);
	for (auto const & block : { send, receive, change })
	{
		ASSERT_EQ (nano::block_status::progress, ledger.process (transaction, block));
	}

	// Rolling back the send takes the chain down from its head, the receive before the send
	auto const result = ledger.rollback (transaction, send->hash ());
	ASSERT_EQ (nano::rollback_status::rolled_back, result.status);
	ASSERT_EQ (hashes ({ change, receive, send }), hashes (result.blocks));

	// The store holds exactly what it held before the send
	ASSERT_EQ (std::vector<std::string>{}, nano::test::dump_difference (before, nano::test::dump_store (ctx.store (), transaction)));
}

/*
 * Two accounts sending back and forth roll back as one interleaved sequence.
 * A send waits only for the account that received it, and a receive coming off first brings back the receivable an earlier send of the other account needs.
 */
TEST (ledger_rollback, ping_pong)
{
	auto ctx = nano::test::ledger_empty ();
	auto & ledger = ctx.ledger ();
	auto & pool = ctx.pool ();
	auto transaction = ledger.tx_begin_write ();
	auto genesis = genesis_chain ();
	auto a = fresh_chain ();

	// Genesis funds a, a sends part back, genesis receives it and sends to a again, and a receives that
	auto const before = nano::test::dump_store (ctx.store (), transaction);
	auto const send_genesis1 = state_send (pool, genesis, a.key.pub, 300);
	auto const open_a = state_receive (pool, a, send_genesis1->hash (), 300);
	auto const send_a = state_send (pool, a, genesis.key.pub, 100);
	auto const receive_genesis = state_receive (pool, genesis, send_a->hash (), 100);
	auto const send_genesis2 = state_send (pool, genesis, a.key.pub, 50);
	auto const receive_a = state_receive (pool, a, send_genesis2->hash (), 50);
	for (auto const & block : { send_genesis1, open_a, send_a, receive_genesis, send_genesis2, receive_a })
	{
		ASSERT_EQ (nano::block_status::progress, ledger.process (transaction, block));
	}

	// Rolling back the first send alternates between the two chains
	auto const result = ledger.rollback (transaction, send_genesis1->hash ());
	ASSERT_EQ (nano::rollback_status::rolled_back, result.status);
	ASSERT_EQ (hashes ({ receive_a, send_genesis2, receive_genesis, send_a, open_a, send_genesis1 }), hashes (result.blocks));

	// The store holds exactly what it held before the first send
	ASSERT_EQ (std::vector<std::string>{}, nano::test::dump_difference (before, nano::test::dump_store (ctx.store (), transaction)));
}

/*
 * A cascade through every legacy block type and state blocks rolls back the same way: a legacy send waits for its receive like a state send does.
 * Genesis funds a with a legacy send, a funds b the same way, b upgrades and funds c with a state send, and c sends back to genesis, which receives it with a legacy receive.
 */
TEST (ledger_rollback, legacy_and_state)
{
	auto ctx = nano::test::ledger_empty ();
	auto & ledger = ctx.ledger ();
	auto & pool = ctx.pool ();
	auto transaction = ledger.tx_begin_write ();
	auto genesis = genesis_chain ();
	auto a = fresh_chain ();
	auto b = fresh_chain ();
	auto c = fresh_chain ();
	nano::keypair representative;

	// A relay from genesis through a and b to c, which sends back to genesis
	auto const before = nano::test::dump_store (ctx.store (), transaction);
	auto const send_genesis = legacy_send (pool, genesis, a.key.pub, 300);
	auto const change_genesis = legacy_change (pool, genesis, representative.pub);
	auto const open_a = legacy_open (pool, a, send_genesis->hash (), 300);
	auto const send_a = legacy_send (pool, a, b.key.pub, 200);
	auto const open_b = legacy_open (pool, b, send_a->hash (), 200);
	auto const send_b = state_send (pool, b, c.key.pub, 100);
	auto const open_c = state_receive (pool, c, send_b->hash (), 100);
	auto const send_c = state_send (pool, c, genesis.key.pub, 50);
	auto const receive_genesis = legacy_receive (pool, genesis, send_c->hash (), 50);
	for (auto const & block : { send_genesis, change_genesis, open_a, send_a, open_b, send_b, open_c, send_c, receive_genesis })
	{
		ASSERT_EQ (nano::block_status::progress, ledger.process (transaction, block));
	}

	// Rolling back genesis's first block takes its later blocks off first, then every chain it funded, the deepest first
	auto const result = ledger.rollback (transaction, send_genesis->hash ());
	ASSERT_EQ (nano::rollback_status::rolled_back, result.status);
	ASSERT_EQ (hashes ({ receive_genesis, change_genesis, send_c, open_c, send_b, open_b, send_a, open_a, send_genesis }), hashes (result.blocks));

	// The store holds exactly what it held before the first send
	ASSERT_EQ (std::vector<std::string>{}, nano::test::dump_difference (before, nano::test::dump_store (ctx.store (), transaction)));
}

/*
 * Rolling back a block undoes exactly what processing it wrote, for every kind of block.
 * Each block is processed, rolled back and compared with the store from before it, then processed again for the next block to build on.
 * The extended ledger indexes are on, so their tables are compared too.
 */
TEST (ledger_rollback, round_trip)
{
	auto ctx = nano::test::ledger_empty ({ .enable_extended_ledger_index = true });
	auto & ledger = ctx.ledger ();
	auto & pool = ctx.pool ();
	auto transaction = ledger.tx_begin_write ();
	auto genesis = genesis_chain ();
	auto a = fresh_chain ();
	auto b = fresh_chain ();
	auto c = fresh_chain ();
	nano::keypair representative1, representative2;

	// One block of every kind, legacy blocks first since an account that has a state block takes no more legacy blocks
	std::deque<std::shared_ptr<nano::block>> blocks;
	blocks.push_back (legacy_send (pool, genesis, a.key.pub, 300));
	blocks.push_back (legacy_open (pool, a, blocks.back ()->hash (), 300));
	blocks.push_back (legacy_send (pool, genesis, a.key.pub, 100));
	blocks.push_back (legacy_receive (pool, a, blocks.back ()->hash (), 100));
	blocks.push_back (legacy_change (pool, genesis, representative1.pub));
	blocks.push_back (state_send (pool, genesis, b.key.pub, 300));
	blocks.push_back (state_receive (pool, b, blocks.back ()->hash (), 300));
	blocks.push_back (state_send (pool, genesis, b.key.pub, 100));
	blocks.push_back (state_receive (pool, b, blocks.back ()->hash (), 100));
	blocks.push_back (state_change (pool, b, representative2.pub));
	blocks.push_back (epoch_upgrade (pool, b, nano::epoch::epoch_1));
	blocks.push_back (state_send (pool, genesis, c.key.pub, 100));
	auto const send_c = blocks.back ();
	blocks.push_back (epoch_upgrade (pool, c, nano::epoch::epoch_1));
	blocks.push_back (state_receive (pool, c, send_c->hash (), 100));
	blocks.push_back (state_send (pool, a, genesis.key.pub, 50));

	for (auto const & block : blocks)
	{
		// The block applies on top of everything before it
		auto const before = nano::test::dump_store (ctx.store (), transaction);
		ASSERT_EQ (nano::block_status::progress, ledger.process (transaction, block));

		// Rolling it back removes the block alone
		auto const result = ledger.rollback (transaction, block->hash ());
		ASSERT_EQ (nano::rollback_status::rolled_back, result.status);
		ASSERT_EQ (hashes ({ block }), hashes (result.blocks));

		// The store holds exactly what it held before the block, then the block goes back for the next one
		ASSERT_EQ (std::vector<std::string>{}, nano::test::dump_difference (before, nano::test::dump_store (ctx.store (), transaction))) << block->hash ().to_string ();
		ASSERT_EQ (nano::block_status::progress, ledger.process (transaction, block));
	}
}

/*
 * A rollback that reaches a cemented block stops there and keeps what it removed until then, which leaves a consistent ledger.
 * Cementing covers a block's dependencies first, so only a cleared confirmation height leaves a cemented block above uncemented ones: here b's open block is cemented while the genesis send it received is not.
 */
TEST (ledger_rollback, cemented_dependent)
{
	auto ctx = nano::test::ledger_empty ();
	auto & ledger = ctx.ledger ();
	auto & pool = ctx.pool ();
	auto transaction = ledger.tx_begin_write ();
	auto genesis = genesis_chain ();
	auto a = fresh_chain ();
	auto b = fresh_chain ();

	// Genesis funds b, whose open block is cemented on its own
	auto const send_b = state_send (pool, genesis, b.key.pub, 100);
	auto const open_b = state_receive (pool, b, send_b->hash (), 100);
	ASSERT_EQ (nano::block_status::progress, ledger.process (transaction, send_b));
	ASSERT_EQ (nano::block_status::progress, ledger.process (transaction, open_b));
	ctx.store ().confirmation_height.put (transaction, b.key.pub, { 1, open_b->hash () });

	// Genesis then funds a, which nothing cements
	auto const before = nano::test::dump_store (ctx.store (), transaction);
	auto const send_a = state_send (pool, genesis, a.key.pub, 100);
	auto const open_a = state_receive (pool, a, send_a->hash (), 100);
	ASSERT_EQ (nano::block_status::progress, ledger.process (transaction, send_a));
	ASSERT_EQ (nano::block_status::progress, ledger.process (transaction, open_a));

	// Rolling back the send to b removes the later send to a and its open block, then stops at b's cemented open block
	auto const result = ledger.rollback (transaction, send_b->hash ());
	ASSERT_EQ (nano::rollback_status::cemented, result.status);
	ASSERT_EQ (hashes ({ open_a, send_a }), hashes (result.blocks));

	// The store holds what it held before the send to a, the send to b and b's open block included
	ASSERT_EQ (std::vector<std::string>{}, nano::test::dump_difference (before, nano::test::dump_store (ctx.store (), transaction)));
}

/*
 * A rollback whose target is at or below its account's confirmation height removes nothing, the blocks above the target included.
 */
TEST (ledger_rollback, cemented_target)
{
	auto ctx = nano::test::ledger_empty ();
	auto & ledger = ctx.ledger ();
	auto & pool = ctx.pool ();
	auto transaction = ledger.tx_begin_write ();
	auto genesis = genesis_chain ();
	auto a = fresh_chain ();

	// Genesis funds a and the send is cemented, a's open block is not
	auto const send = state_send (pool, genesis, a.key.pub, 100);
	auto const open = state_receive (pool, a, send->hash (), 100);
	ASSERT_EQ (nano::block_status::progress, ledger.process (transaction, send));
	ASSERT_EQ (nano::block_status::progress, ledger.process (transaction, open));
	ledger.cement (transaction, send->hash ());

	// Rolling back the cemented send stops before any change
	auto const before = nano::test::dump_store (ctx.store (), transaction);
	auto const result = ledger.rollback (transaction, send->hash ());
	ASSERT_EQ (nano::rollback_status::cemented, result.status);
	ASSERT_TRUE (result.blocks.empty ());

	// The store holds exactly what it held before
	ASSERT_EQ (std::vector<std::string>{}, nano::test::dump_difference (before, nano::test::dump_store (ctx.store (), transaction)));
}

/*
 * Pins the store accesses of rolling back one state send at the head of its chain whose receivable nobody took, the rollback a lost fork mostly needs.
 * Debug builds also run the reads of their debug_asserts, which the counts include, so the test runs only in those builds.
 */
TEST (ledger_rollback, accesses_unreceived_send)
{
	if (!nano::is_debug_build ())
	{
		GTEST_SKIP () << "The counts include the reads of debug_asserts";
	}

	auto hooked = nano::test::make_hooked_store ();
	nano::logger logger;
	nano::stats stats{ logger };
	nano::ledger ledger{ *hooked.store, nano::dev::network_params, stats, logger };
	nano::work_pool pool{ nano::dev::network_params.network, 1 };
	auto transaction = ledger.tx_begin_write ();
	auto genesis = genesis_chain ();
	nano::keypair destination;

	// A send at the head of genesis that nobody received
	auto const send = state_send (pool, genesis, destination.pub, 100);
	ASSERT_EQ (nano::block_status::progress, ledger.process (transaction, send));

	// The rollback removes the send alone
	nano::rollback_result result;
	auto const counts = count_accesses (hooked.backend, [&] {
		result = ledger.rollback (transaction, send->hash ());
	});
	ASSERT_EQ (nano::rollback_status::rolled_back, result.status);
	ASSERT_EQ (hashes ({ send }), hashes (result.blocks));

	// What it looked up and what it changed, per table
	ASSERT_EQ ((std::map<std::string_view, size_t>{ { "accounts", 2 }, { "blocks", 7 }, { "confirmation_height", 1 }, { "pending", 2 }, { "pruned", 1 }, { "rep_weights", 2 } }), counts.reads);
	ASSERT_EQ ((std::map<std::string_view, size_t>{ { "accounts", 1 }, { "blocks", 1 }, { "pending", 1 }, { "rep_weights", 1 }, { "successor", 1 }, { "topology", 1 } }), counts.writes);
}

/*
 * Pins the store accesses of rolling back the relay through three accounts, what a cascade costs for each account it passes through.
 * Debug builds also run the reads of their debug_asserts, which the counts include, so the test runs only in those builds.
 */
TEST (ledger_rollback, accesses_relay)
{
	if (!nano::is_debug_build ())
	{
		GTEST_SKIP () << "The counts include the reads of debug_asserts";
	}

	auto hooked = nano::test::make_hooked_store ();
	nano::logger logger;
	nano::stats stats{ logger };
	nano::ledger ledger{ *hooked.store, nano::dev::network_params, stats, logger };
	nano::work_pool pool{ nano::dev::network_params.network, 1 };
	auto transaction = ledger.tx_begin_write ();
	auto genesis = genesis_chain ();
	auto a = fresh_chain ();
	auto b = fresh_chain ();
	auto c = fresh_chain ();

	// Genesis funds a, which funds b, which funds c
	auto const send_genesis = state_send (pool, genesis, a.key.pub, 300);
	auto const open_a = state_receive (pool, a, send_genesis->hash (), 300);
	auto const send_a = state_send (pool, a, b.key.pub, 200);
	auto const open_b = state_receive (pool, b, send_a->hash (), 200);
	auto const send_b = state_send (pool, b, c.key.pub, 100);
	auto const open_c = state_receive (pool, c, send_b->hash (), 100);
	for (auto const & block : { send_genesis, open_a, send_a, open_b, send_b, open_c })
	{
		ASSERT_EQ (nano::block_status::progress, ledger.process (transaction, block));
	}

	// The rollback removes the whole relay
	nano::rollback_result result;
	auto const counts = count_accesses (hooked.backend, [&] {
		result = ledger.rollback (transaction, send_genesis->hash ());
	});
	ASSERT_EQ (nano::rollback_status::rolled_back, result.status);
	ASSERT_EQ (6, result.blocks.size ());

	// What it looked up and what it changed, per table
	ASSERT_EQ ((std::map<std::string_view, size_t>{ { "accounts", 12 }, { "blocks", 32 }, { "confirmation_height", 9 }, { "pending", 14 }, { "pruned", 3 }, { "rep_weights", 12 } }), counts.reads);
	ASSERT_EQ ((std::map<std::string_view, size_t>{ { "accounts", 6 }, { "blocks", 6 }, { "pending", 6 }, { "rep_weights", 6 }, { "successor", 3 }, { "topology", 6 } }), counts.writes);
}

/*
 * A relay through 1500 accounts rolls back on a thread with a 1 MiB stack, so the depth of a cascade costs no stack.
 * A nested call per account would need more stack than that.
 */
TEST (ledger_rollback, deep_relay_small_stack)
{
	auto ctx = nano::test::ledger_empty ();
	auto & ledger = ctx.ledger ();
	auto & pool = ctx.pool ();
	size_t const count = 1500;

	// Genesis funds the first account, and each account passes the raw it received on to the next
	auto const before = nano::test::dump_store (ctx.store (), ledger.tx_begin_read ());
	auto genesis = genesis_chain ();
	std::deque<test_chain> chains;
	std::shared_ptr<nano::block> first_send;
	{
		auto transaction = ledger.tx_begin_write ();
		auto * sender = &genesis;
		for (size_t i = 0; i < count; ++i)
		{
			auto & receiver = chains.emplace_back (fresh_chain ());
			auto const send = state_send (pool, *sender, receiver.key.pub, 1);
			auto const open = state_receive (pool, receiver, send->hash (), 1);
			ASSERT_EQ (nano::block_status::progress, ledger.process (transaction, send));
			ASSERT_EQ (nano::block_status::progress, ledger.process (transaction, open));
			first_send = first_send ? first_send : send;
			sender = &receiver;
		}
	}

	// The rollback of the first send runs on its own small stack, transaction included
	nano::rollback_result result;
	boost::thread::attributes attributes;
	attributes.set_stack_size (1024 * 1024);
	boost::thread thread{ attributes, [&] {
							 auto transaction = ledger.tx_begin_write ();
							 result = ledger.rollback (transaction, first_send->hash ());
						 } };
	thread.join ();

	// Every block of the relay is gone and the store is as it was before the first send
	ASSERT_EQ (nano::rollback_status::rolled_back, result.status);
	ASSERT_EQ (2 * count, result.blocks.size ());
	ASSERT_EQ (std::vector<std::string>{}, nano::test::dump_difference (before, nano::test::dump_store (ctx.store (), ledger.tx_begin_read ())));
}

/*
 * A cascade that comes back to an account it is already rolling back stops the node, since only an inconsistent ledger can ask for it.
 * Two accounts send to each other and both receivables are deleted, so each send waits for the other account's head to go first.
 */
TEST (ledger_rollback_DeathTest, cascade_back_to_account)
{
	testing::FLAGS_gtest_death_test_style = "threadsafe";

	auto ctx = nano::test::ledger_empty ();
	auto & ledger = ctx.ledger ();
	auto & pool = ctx.pool ();
	auto transaction = ledger.tx_begin_write ();
	auto genesis = genesis_chain ();
	auto a = fresh_chain ();
	auto b = fresh_chain ();

	// Genesis funds a and b, and then a and b send to each other
	auto const send_genesis_a = state_send (pool, genesis, a.key.pub, 100);
	auto const open_a = state_receive (pool, a, send_genesis_a->hash (), 100);
	auto const send_genesis_b = state_send (pool, genesis, b.key.pub, 100);
	auto const open_b = state_receive (pool, b, send_genesis_b->hash (), 100);
	auto const send_a = state_send (pool, a, b.key.pub, 10);
	auto const send_b = state_send (pool, b, a.key.pub, 10);
	for (auto const & block : { send_genesis_a, open_a, send_genesis_b, open_b, send_a, send_b })
	{
		ASSERT_EQ (nano::block_status::progress, ledger.process (transaction, block));
	}

	// Without their receivables each send looks received by an account whose head is the other send
	ctx.store ().pending.del (transaction, nano::pending_key{ b.key.pub, send_a->hash () });
	ctx.store ().pending.del (transaction, nano::pending_key{ a.key.pub, send_b->hash () });

	// Rolling back a's send waits on b, whose send waits on a again
	ASSERT_DEATH_IF_SUPPORTED (ledger.rollback (transaction, send_a->hash ()), "already rolling back");
}

/*
 * A call that reaches its limit answers incomplete and leaves a consistent ledger: what it removed is gone with everything that depended on it, and the rest is untouched.
 * The next call goes on from there.
 */
TEST (ledger_rollback, incomplete_resumes)
{
	auto ctx = nano::test::ledger_empty ();
	auto & ledger = ctx.ledger ();
	auto & pool = ctx.pool ();
	auto transaction = ledger.tx_begin_write ();
	auto genesis = genesis_chain ();
	auto a = fresh_chain ();
	auto b = fresh_chain ();
	auto c = fresh_chain ();

	// Genesis funds a
	auto const before = nano::test::dump_store (ctx.store (), transaction);
	auto const send_genesis = state_send (pool, genesis, a.key.pub, 300);
	auto const open_a = state_receive (pool, a, send_genesis->hash (), 300);
	ASSERT_EQ (nano::block_status::progress, ledger.process (transaction, send_genesis));
	ASSERT_EQ (nano::block_status::progress, ledger.process (transaction, open_a));

	// Then a funds b, which funds c
	auto const partway = nano::test::dump_store (ctx.store (), transaction);
	auto const send_a = state_send (pool, a, b.key.pub, 200);
	auto const open_b = state_receive (pool, b, send_a->hash (), 200);
	auto const send_b = state_send (pool, b, c.key.pub, 100);
	auto const open_c = state_receive (pool, c, send_b->hash (), 100);
	for (auto const & block : { send_a, open_b, send_b, open_c })
	{
		ASSERT_EQ (nano::block_status::progress, ledger.process (transaction, block));
	}

	// A call that may remove four blocks takes the four that nothing else depends on, and the first send is still there
	auto const first = ledger.rollback (transaction, send_genesis->hash (), /* max_blocks */ 4);
	ASSERT_EQ (nano::rollback_status::incomplete, first.status);
	ASSERT_EQ (hashes ({ open_c, send_b, open_b, send_a }), hashes (first.blocks));
	ASSERT_TRUE (ledger.any.block_exists (transaction, send_genesis->hash ()));

	// The store holds exactly what it held before those four
	ASSERT_EQ (std::vector<std::string>{}, nano::test::dump_difference (partway, nano::test::dump_store (ctx.store (), transaction)));

	// The next call removes the other two
	auto const second = ledger.rollback (transaction, send_genesis->hash (), /* max_blocks */ 4);
	ASSERT_EQ (nano::rollback_status::rolled_back, second.status);
	ASSERT_EQ (hashes ({ open_a, send_genesis }), hashes (second.blocks));
	ASSERT_EQ (std::vector<std::string>{}, nano::test::dump_difference (before, nano::test::dump_store (ctx.store (), transaction)));
}

/*
 * However small the limit, repeated calls remove the same blocks in the same order as one call that removes them all.
 * A limit below the depth of the relay also leaves no room to keep the whole way down in memory, so a call finds it again, and every call still removes blocks.
 */
TEST (ledger_rollback, limits_keep_order)
{
	for (size_t const max_blocks : { 0, 1, 2, 3, 5 })
	{
		auto ctx = nano::test::ledger_empty ();
		auto & ledger = ctx.ledger ();
		auto & pool = ctx.pool ();
		auto transaction = ledger.tx_begin_write ();
		auto genesis = genesis_chain ();
		auto a = fresh_chain ();
		auto b = fresh_chain ();
		auto c = fresh_chain ();

		// Genesis funds a, which funds b, which funds c
		auto const before = nano::test::dump_store (ctx.store (), transaction);
		auto const send_genesis = state_send (pool, genesis, a.key.pub, 300);
		auto const open_a = state_receive (pool, a, send_genesis->hash (), 300);
		auto const send_a = state_send (pool, a, b.key.pub, 200);
		auto const open_b = state_receive (pool, b, send_a->hash (), 200);
		auto const send_b = state_send (pool, b, c.key.pub, 100);
		auto const open_c = state_receive (pool, c, send_b->hash (), 100);
		for (auto const & block : { send_genesis, open_a, send_a, open_b, send_b, open_c })
		{
			ASSERT_EQ (nano::block_status::progress, ledger.process (transaction, block));
		}

		// Calls repeat while the rollback is incomplete, each removing at least one block and no more than its limit, where zero acts as one
		std::vector<nano::block_hash> removed;
		auto status = nano::rollback_status::incomplete;
		while (status == nano::rollback_status::incomplete)
		{
			auto const result = ledger.rollback (transaction, send_genesis->hash (), max_blocks);
			ASSERT_GE (result.blocks.size (), 1);
			ASSERT_LE (result.blocks.size (), std::max<size_t> (max_blocks, 1));
			for (auto const & block : result.blocks)
			{
				removed.push_back (block->hash ());
			}
			status = result.status;
		}

		// Together they removed the relay from its far end, and the store is as it was before the first send
		ASSERT_EQ (nano::rollback_status::rolled_back, status);
		ASSERT_EQ (hashes ({ open_c, send_b, open_b, send_a, open_a, send_genesis }), removed) << max_blocks;
		ASSERT_EQ (std::vector<std::string>{}, nano::test::dump_difference (before, nano::test::dump_store (ctx.store (), transaction)));
	}
}

/*
 * A rollback that takes several calls still stops at a cemented block: the calls before it answer incomplete, the call that reaches it answers cemented.
 * As in cemented_dependent, b's open block is cemented while the genesis send it received is not.
 */
TEST (ledger_rollback, incomplete_then_cemented)
{
	auto ctx = nano::test::ledger_empty ();
	auto & ledger = ctx.ledger ();
	auto & pool = ctx.pool ();
	auto transaction = ledger.tx_begin_write ();
	auto genesis = genesis_chain ();
	auto a = fresh_chain ();
	auto b = fresh_chain ();

	// Genesis funds b, whose open block is cemented on its own
	auto const send_b = state_send (pool, genesis, b.key.pub, 100);
	auto const open_b = state_receive (pool, b, send_b->hash (), 100);
	ASSERT_EQ (nano::block_status::progress, ledger.process (transaction, send_b));
	ASSERT_EQ (nano::block_status::progress, ledger.process (transaction, open_b));
	ctx.store ().confirmation_height.put (transaction, b.key.pub, { 1, open_b->hash () });

	// Genesis then funds a, which nothing cements
	auto const before = nano::test::dump_store (ctx.store (), transaction);
	auto const send_a = state_send (pool, genesis, a.key.pub, 100);
	auto const open_a = state_receive (pool, a, send_a->hash (), 100);
	ASSERT_EQ (nano::block_status::progress, ledger.process (transaction, send_a));
	ASSERT_EQ (nano::block_status::progress, ledger.process (transaction, open_a));

	// One block at a time, the first two calls remove a's open block and the send to a
	auto const first = ledger.rollback (transaction, send_b->hash (), /* max_blocks */ 1);
	ASSERT_EQ (nano::rollback_status::incomplete, first.status);
	ASSERT_EQ (hashes ({ open_a }), hashes (first.blocks));
	auto const second = ledger.rollback (transaction, send_b->hash (), /* max_blocks */ 1);
	ASSERT_EQ (nano::rollback_status::incomplete, second.status);
	ASSERT_EQ (hashes ({ send_a }), hashes (second.blocks));

	// The third call reaches b's cemented open block and removes nothing
	auto const third = ledger.rollback (transaction, send_b->hash (), /* max_blocks */ 1);
	ASSERT_EQ (nano::rollback_status::cemented, third.status);
	ASSERT_TRUE (third.blocks.empty ());

	// The store holds what it held before the send to a, the send to b and b's open block included
	ASSERT_EQ (std::vector<std::string>{}, nano::test::dump_difference (before, nano::test::dump_store (ctx.store (), transaction)));
}

/*
 * Random histories of sends, receives and representative changes among five accounts, each rolled back from a random block.
 * Whatever limit cuts the rollback into calls, it removes the same blocks in the same order as a single call and leaves the same store.
 */
TEST (ledger_rollback, limits_match_single_call)
{
	auto ctx = nano::test::ledger_empty ();
	auto & ledger = ctx.ledger ();
	auto & pool = ctx.pool ();
	auto transaction = ledger.tx_begin_write ();
	auto const empty = nano::test::dump_store (ctx.store (), transaction);
	size_t several_calls = 0;

	for (uint32_t seed = 1; seed <= 25; ++seed)
	{
		std::mt19937 rng{ seed };

		// Each step one account sends a raw to any account, receives one sent to it or changes its representative
		std::vector<test_chain> chains{ genesis_chain (), fresh_chain (), fresh_chain (), fresh_chain (), fresh_chain () };
		std::vector<std::deque<nano::block_hash>> receivable (chains.size ());
		std::deque<std::shared_ptr<nano::block>> blocks;
		for (int step = 0; step < 80; ++step)
		{
			auto const index = rng () % chains.size ();
			auto & chain = chains[index];
			auto const action = rng () % 10;
			std::shared_ptr<nano::block> block;
			if (action < 5 && chain.balance > 0)
			{
				auto const destination = rng () % chains.size ();
				block = state_send (pool, chain, chains[destination].key.pub, 1);
				receivable[destination].push_back (block->hash ());
			}
			else if (action < 9 && !receivable[index].empty ())
			{
				auto const picked = receivable[index].begin () + rng () % receivable[index].size ();
				block = state_receive (pool, chain, *picked, 1);
				receivable[index].erase (picked);
			}
			else if (!chain.head.is_zero ())
			{
				block = state_change (pool, chain, chains[rng () % chains.size ()].key.pub);
			}
			if (block != nullptr)
			{
				ASSERT_EQ (nano::block_status::progress, ledger.process (transaction, block));
				blocks.push_back (block);
			}
		}
		ASSERT_FALSE (blocks.empty ());

		// One call rolls back a random block, which gives the order and the store to match
		auto const target = blocks[rng () % blocks.size ()];
		auto const single = ledger.rollback (transaction, target->hash ());
		ASSERT_EQ (nano::rollback_status::rolled_back, single.status);
		auto const after = nano::test::dump_store (ctx.store (), transaction);
		auto const expected = hashes (single.blocks);
		std::unordered_set<nano::block_hash> const gone{ expected.begin (), expected.end () };

		for (size_t const max_blocks : { 1, 2, 3 })
		{
			// The removed blocks go back in the order they were made
			for (auto const & block : blocks)
			{
				if (gone.contains (block->hash ()))
				{
					ASSERT_EQ (nano::block_status::progress, ledger.process (transaction, block));
				}
			}

			// Calls with the limit repeat until the target is gone
			std::vector<nano::block_hash> removed;
			size_t calls = 0;
			auto status = nano::rollback_status::incomplete;
			while (status == nano::rollback_status::incomplete)
			{
				auto const result = ledger.rollback (transaction, target->hash (), max_blocks);
				ASSERT_GE (result.blocks.size (), 1);
				ASSERT_LE (result.blocks.size (), max_blocks);
				for (auto const & block : result.blocks)
				{
					removed.push_back (block->hash ());
				}
				status = result.status;
				++calls;
			}
			several_calls += calls > 1 ? 1 : 0;

			// The same blocks in the same order, and the same store
			ASSERT_EQ (nano::rollback_status::rolled_back, status);
			ASSERT_EQ (expected, removed) << seed << " " << max_blocks;
			ASSERT_EQ (std::vector<std::string>{}, nano::test::dump_difference (after, nano::test::dump_store (ctx.store (), transaction))) << seed << " " << max_blocks;
		}

		// The rest of the history comes off too, so the next one starts from the genesis block alone
		for (auto block = blocks.rbegin (); block != blocks.rend (); ++block)
		{
			if (ledger.any.block_exists (transaction, (*block)->hash ()))
			{
				ASSERT_EQ (nano::rollback_status::rolled_back, ledger.rollback (transaction, (*block)->hash ()).status);
			}
		}
		ASSERT_EQ (std::vector<std::string>{}, nano::test::dump_difference (empty, nano::test::dump_store (ctx.store (), transaction))) << seed;
	}

	// Most of the rollbacks were large enough for their limit to cut them into several calls
	ASSERT_GE (several_calls, 50);
}
