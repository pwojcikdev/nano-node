#include <nano/lib/blockbuilders.hpp>
#include <nano/lib/blocks.hpp>
#include <nano/lib/logging.hpp>
#include <nano/lib/stats.hpp>
#include <nano/messages/confirm.hpp>
#include <nano/node/active_elections.hpp>
#include <nano/node/backlog_scan.hpp>
#include <nano/node/election.hpp>
#include <nano/node/network.hpp>
#include <nano/node/nodeconfig.hpp>
#include <nano/node/online_reps.hpp>
#include <nano/node/repcrawler.hpp>
#include <nano/node/scheduler/component.hpp>
#include <nano/node/scheduler/priority.hpp>
#include <nano/node/transport/inproc.hpp>
#include <nano/node/vote_cache.hpp>
#include <nano/node/vote_router.hpp>
#include <nano/node/wallet.hpp>
#include <nano/secure/ledger.hpp>
#include <nano/secure/vote.hpp>
#include <nano/test_common/chains.hpp>
#include <nano/test_common/system.hpp>
#include <nano/test_common/testutil.hpp>

#include <gtest/gtest.h>

#include <algorithm>
#include <deque>
#include <functional>
#include <span>

using namespace std::chrono_literals;

namespace
{
// Ticks an election that no loop ticks, with the node's electorate as it is now, so that it tallies what it recorded
nano::election_actions tick (nano::node & node, std::shared_ptr<nano::election> const & election)
{
	return election->tick (node.electorate (), std::chrono::steady_clock::now ());
}
}

TEST (election, construction)
{
	nano::test::system system (1);
	auto & node = *system.nodes[0];
	auto election = std::make_shared<nano::election> (node.active.host, nano::dev::genesis, nano::election_behavior::priority, 0);
}

// Ticking an active election broadcasts a vote for the current winner via the vote generator
TEST (election, tick_broadcast_vote)
{
	nano::test::system system (1);
	auto & node = *system.nodes[0];
	system.wallet (0)->insert_adhoc (nano::dev::genesis_key.prv); // Local representative that can vote
	auto election = std::make_shared<nano::election> (node.active.host, nano::dev::genesis, nano::election_behavior::priority, 42);
	ASSERT_TRUE (election->transition_active ());
	auto const now = std::chrono::steady_clock::now ();
	election->tick (node.electorate (), now);
	ASSERT_EQ (1, node.stats.count (nano::stat::type::election, nano::stat::detail::broadcast_vote_normal));
	// Vote broadcasts are paced, an immediate second tick does not vote again
	election->tick (node.electorate (), now);
	ASSERT_EQ (1, node.stats.count (nano::stat::type::election, nano::stat::detail::broadcast_vote_normal));
}

// A confirmed election broadcasts a final vote
TEST (election, broadcast_vote_final)
{
	nano::test::system system (1);
	auto & node = *system.nodes[0];
	system.wallet (0)->insert_adhoc (nano::dev::genesis_key.prv); // Local representative that can vote
	auto election = std::make_shared<nano::election> (node.active.host, nano::dev::genesis, nano::election_behavior::priority, 42);
	ASSERT_TRUE (election->transition_active ());
	election->force_confirm ();
	election->broadcast_vote ();
	ASSERT_EQ (1, node.stats.count (nano::stat::type::election, nano::stat::detail::broadcast_vote_final));
}

// Confirmation seals the record: a later vote is answered as late and leaves the ballot untouched
TEST (election, sealed_after_confirmation)
{
	nano::test::system system (1);
	auto & node = *system.nodes[0];
	auto election = std::make_shared<nano::election> (node.active.host, nano::dev::genesis, nano::election_behavior::priority, 42);
	election->force_confirm ();
	ASSERT_TRUE (election->confirmed ());
	ASSERT_EQ (nano::vote_code::late, election->vote (nano::dev::genesis_key.pub, nano::vote::timestamp_final, nano::dev::genesis->hash (), nano::vote_source::live));
	ASSERT_EQ (0, election->voter_count ());
	// A repeated confirmation attempt is a no-op
	election->force_confirm ();
	ASSERT_EQ (1, node.stats.count (nano::stat::type::election, nano::stat::detail::confirm_once));
	ASSERT_EQ (1, node.stats.count (nano::stat::type::election, nano::stat::detail::confirm_once_failed));
}

// Cancellation seals the record: even a final vote carrying quorum weight is answered as indeterminate and cannot resurrect the election
TEST (election, sealed_after_cancellation)
{
	nano::test::system system (1);
	auto & node = *system.nodes[0];
	auto election = std::make_shared<nano::election> (node.active.host, nano::dev::genesis, nano::election_behavior::priority, 42);
	ASSERT_EQ (nano::election_state::cancelled, election->cancel ().current);
	ASSERT_EQ (nano::vote_code::indeterminate, election->vote (nano::dev::genesis_key.pub, nano::vote::timestamp_final, nano::dev::genesis->hash (), nano::vote_source::live));
	ASSERT_FALSE (election->confirmed ());
	ASSERT_EQ (nano::election_state::cancelled, election->state ());
	ASSERT_EQ (0, election->voter_count ());
	// Even a direct confirmation attempt cannot resurrect the sealed record
	election->force_confirm ();
	ASSERT_FALSE (election->confirmed ());
	ASSERT_EQ (nano::election_state::cancelled, election->state ());
}

// Expiry seals the record like cancellation: late votes are answered as indeterminate and cannot resurrect the election
TEST (election, sealed_after_expiry)
{
	nano::test::system system (1);
	auto & node = *system.nodes[0];
	auto election = std::make_shared<nano::election> (node.active.host, nano::dev::genesis, nano::election_behavior::priority, 42);
	// Tick past the time to live so the election expires
	auto const actions = election->tick (node.electorate (), std::chrono::steady_clock::now () + 10min);
	ASSERT_TRUE (actions.cleanup);
	ASSERT_TRUE (election->failed ());
	ASSERT_EQ (nano::vote_code::indeterminate, election->vote (nano::dev::genesis_key.pub, nano::vote::timestamp_final, nano::dev::genesis->hash (), nano::vote_source::live));
	ASSERT_FALSE (election->confirmed ());
	ASSERT_TRUE (election->failed ());
	ASSERT_EQ (0, election->voter_count ());
}

// A sealed election never moves again: cancellation, activation, confirmation and ticks leave every sealed state as it is
TEST (election, sealed_state_transitions)
{
	nano::test::system system (1);
	auto & node = *system.nodes[0];
	auto make_election = [&node] () {
		return std::make_shared<nano::election> (node.active.host, nano::dev::genesis, nano::election_behavior::priority, 42);
	};

	// Confirmed stays confirmed, a tick only asks for its cleanup
	auto confirmed = make_election ();
	confirmed->force_confirm ();
	ASSERT_EQ (nano::election_state::confirmed, confirmed->state ());
	auto transition = confirmed->cancel ();
	ASSERT_EQ (nano::election_state::confirmed, transition.previous);
	ASSERT_EQ (nano::election_state::confirmed, transition.current);
	ASSERT_FALSE (confirmed->transition_active ());
	ASSERT_TRUE (confirmed->tick (node.electorate (), std::chrono::steady_clock::now ()).cleanup);
	ASSERT_EQ (nano::election_state::confirmed, confirmed->state ());
	ASSERT_TRUE (confirmed->confirmed ());

	// Expired unconfirmed stays expired
	auto expired = make_election ();
	ASSERT_TRUE (expired->tick (node.electorate (), std::chrono::steady_clock::now () + 10min).cleanup);
	ASSERT_EQ (nano::election_state::expired_unconfirmed, expired->state ());
	transition = expired->cancel ();
	ASSERT_EQ (nano::election_state::expired_unconfirmed, transition.previous);
	ASSERT_EQ (nano::election_state::expired_unconfirmed, transition.current);
	ASSERT_FALSE (expired->transition_active ());
	expired->force_confirm ();
	ASSERT_EQ (nano::election_state::expired_unconfirmed, expired->state ());

	// Cancelled stays cancelled
	auto cancelled = make_election ();
	transition = cancelled->cancel ();
	ASSERT_EQ (nano::election_state::passive, transition.previous);
	ASSERT_EQ (nano::election_state::cancelled, transition.current);
	transition = cancelled->cancel ();
	ASSERT_EQ (nano::election_state::cancelled, transition.previous);
	ASSERT_EQ (nano::election_state::cancelled, transition.current);
	ASSERT_FALSE (cancelled->transition_active ());
	cancelled->force_confirm ();
	ASSERT_EQ (nano::election_state::cancelled, cancelled->state ());
}

// A sealed election admits no further blocks
TEST (election, sealed_no_publish)
{
	nano::test::system system (1);
	auto & node = *system.nodes[0];
	auto election = std::make_shared<nano::election> (node.active.host, nano::dev::genesis, nano::election_behavior::priority, 42);
	ASSERT_EQ (nano::election_state::cancelled, election->cancel ().current);
	nano::keypair key;
	auto fork = nano::send_block_builder{}.make_block ().previous (nano::dev::genesis->hash ()).destination (key.pub).balance (0).sign (nano::dev::genesis_key.prv, nano::dev::genesis_key.pub).work (0).build ();
	ASSERT_FALSE (election->publish (fork));
	ASSERT_FALSE (election->contains_block (fork->hash ()));
}

// Confirmation freezes the reported round: the status keeps the confirming tally while later votes bounce off the sealed record
TEST (election, sealed_round_frozen)
{
	nano::test::system system (1);
	auto & node = *system.nodes[0];
	auto election = std::make_shared<nano::election> (node.active.host, nano::dev::genesis, nano::election_behavior::priority, 42);
	// A tally counts the representatives that are online, which the router sees to for the votes it matches and the test does here
	node.online_reps.observe (nano::dev::genesis_key.pub);

	// A final vote carrying the full genesis weight reaches final quorum, the tick that tallies it confirms
	ASSERT_EQ (nano::vote_code::vote, election->vote (nano::dev::genesis_key.pub, nano::vote::timestamp_final, nano::dev::genesis->hash (), nano::vote_source::live));
	ASSERT_FALSE (election->confirmed ());
	tick (node, election);
	ASSERT_TRUE (election->confirmed ());
	auto const status = election->get_status ();
	ASSERT_EQ (nano::dev::genesis->hash (), status.winner->hash ());
	ASSERT_EQ (nano::dev::constants.genesis_amount, status.tally.number ());
	ASSERT_EQ (nano::dev::constants.genesis_amount, status.final_tally.number ());
	ASSERT_EQ (1, election->voter_count ());
	// A later vote bounces off and the frozen record does not change
	nano::keypair other;
	ASSERT_EQ (nano::vote_code::late, election->vote (other.pub, nano::vote::timestamp_final, nano::dev::genesis->hash (), nano::vote_source::live));
	ASSERT_EQ (1, election->voter_count ());
	ASSERT_EQ (nano::dev::constants.genesis_amount, election->get_status ().tally.number ());
}

// The reported final tally follows the winner across a fork switch: final votes behind the displaced block are neither carried over to the new winner nor pooled into its final tally once it confirms
TEST (election, final_tally_follows_winner_switch)
{
	nano::test::system system;
	nano::node_config node_config = system.default_config ();
	node_config.online_weight_minimum = nano::dev::constants.genesis_amount;
	node_config.backlog_scan->enable = false;
	auto & node = *system.add_node (node_config);

	// Split the weight so that only genesis can reach the quorum of two thirds: a minor rep holds a tenth of the supply and genesis keeps the rest
	auto const minor = nano::test::setup_rep (system, node, nano::dev::constants.genesis_amount / 10);
	auto const genesis_weight = node.ledger.weight (nano::dev::genesis_key.pub);
	ASSERT_LT (node.ledger.weight (minor.pub), node.online_reps.delta ());
	ASSERT_GE (genesis_weight, node.online_reps.delta ());

	// Fork the minor rep's chain so that reprocessing the winning fork never moves genesis weight; send1 enters the ledger, send2 only the election
	auto const latest = node.latest (minor.pub);
	auto const balance = node.balance (minor.pub);
	nano::state_block_builder builder;
	auto send1 = builder.make_block ()
				 .account (minor.pub)
				 .previous (latest)
				 .representative (minor.pub)
				 .balance (balance - 1)
				 .link (nano::keypair{}.pub)
				 .sign (minor.prv, minor.pub)
				 .work (*system.work.generate (latest))
				 .build ();
	auto send2 = builder.make_block ()
				 .account (minor.pub)
				 .previous (latest)
				 .representative (minor.pub)
				 .balance (balance - 1)
				 .link (nano::keypair{}.pub)
				 .sign (minor.prv, minor.pub)
				 .work (*system.work.generate (latest))
				 .build ();
	ASSERT_NE (send1->hash (), send2->hash ());
	ASSERT_TRUE (nano::test::process (node, { send1 }));
	auto const minor_weight = node.ledger.weight (minor.pub);

	auto election = std::make_shared<nano::election> (node.active.host, send1, nano::election_behavior::priority, 42);
	ASSERT_TRUE (election->publish (send2));
	ASSERT_EQ (2, election->blocks ().size ());

	// A tally counts the representatives that are online, which the router sees to for the votes it matches and the test does here
	node.online_reps.observe (minor.pub);
	node.online_reps.observe (nano::dev::genesis_key.pub);

	// The minor rep commits to send1 with a final vote: send1 stays the winner with that final weight behind it, short of final quorum
	ASSERT_EQ (nano::vote_code::vote, election->vote (minor.pub, nano::vote::timestamp_final, send1->hash (), nano::vote_source::live));
	tick (node, election);
	auto status = election->get_status ();
	ASSERT_EQ (send1->hash (), status.winner->hash ());
	ASSERT_EQ (minor_weight, status.tally.number ());
	ASSERT_EQ (minor_weight, status.final_tally.number ());
	ASSERT_FALSE (election->confirmed ());

	// A normal vote from genesis moves the winner to send2, which has no final votes: the final tally must not keep the minor rep's weight
	ASSERT_EQ (nano::vote_code::vote, election->vote (nano::dev::genesis_key.pub, nano::vote::timestamp_min, send2->hash (), nano::vote_source::live));
	tick (node, election);
	status = election->get_status ();
	ASSERT_EQ (send2->hash (), status.winner->hash ());
	ASSERT_EQ (genesis_weight, status.tally.number ());
	ASSERT_EQ (0, status.final_tally.number ());
	ASSERT_FALSE (election->confirmed ());

	// Genesis finalizes send2: the election confirms on genesis weight alone and the frozen record reports only that, not the minor rep's final vote for send1
	ASSERT_EQ (nano::vote_code::vote, election->vote (nano::dev::genesis_key.pub, nano::vote::timestamp_final, send2->hash (), nano::vote_source::live));
	tick (node, election);
	ASSERT_TRUE (election->confirmed ());
	status = election->get_status ();
	ASSERT_EQ (send2->hash (), status.winner->hash ());
	ASSERT_EQ (genesis_weight, status.tally.number ());
	ASSERT_EQ (genesis_weight, status.final_tally.number ());
}

// Only a confirmed election keeps voting after sealing, a cancelled one must not vote
TEST (election, sealed_no_broadcast_vote)
{
	nano::test::system system (1);
	auto & node = *system.nodes[0];
	system.wallet (0)->insert_adhoc (nano::dev::genesis_key.prv); // Local representative that can vote
	auto election = std::make_shared<nano::election> (node.active.host, nano::dev::genesis, nano::election_behavior::priority, 42);
	ASSERT_TRUE (election->transition_active ());
	ASSERT_EQ (nano::election_state::cancelled, election->cancel ().current);
	election->broadcast_vote ();
	ASSERT_EQ (0, node.stats.count (nano::stat::type::election, nano::stat::detail::broadcast_vote));
}

TEST (election, behavior)
{
	nano::test::system system (1);
	auto chain = nano::test::setup_chain (system, *system.nodes[0], 1, nano::dev::genesis_key, false);
	auto election = nano::test::start_election (system, *system.nodes[0], chain[0]->hash ());
	ASSERT_NE (nullptr, election);
	ASSERT_EQ (nano::election_behavior::manual, election->behavior ());
	ASSERT_EQ (nano::election_behavior::manual, election->get_extended_status ().behavior);
}

TEST (election, quorum_minimum_flip_success)
{
	nano::test::system system{};

	nano::node_config node_config = system.default_config ();
	node_config.online_weight_minimum = nano::dev::constants.genesis_amount;
	node_config.backlog_scan->enable = false;

	auto & node1 = *system.add_node (node_config);
	auto const latest_hash = nano::dev::genesis->hash ();
	nano::state_block_builder builder{};

	nano::keypair key1{};
	auto send1 = builder.make_block ()
				 .previous (latest_hash)
				 .account (nano::dev::genesis_key.pub)
				 .representative (nano::dev::genesis_key.pub)
				 .balance (node1.online_reps.delta ())
				 .link (key1.pub)
				 .work (*system.work.generate (latest_hash))
				 .sign (nano::dev::genesis_key.prv, nano::dev::genesis_key.pub)
				 .build ();

	nano::keypair key2{};
	auto send2 = builder.make_block ()
				 .previous (latest_hash)
				 .account (nano::dev::genesis_key.pub)
				 .representative (nano::dev::genesis_key.pub)
				 .balance (node1.online_reps.delta ())
				 .link (key2.pub)
				 .work (*system.work.generate (latest_hash))
				 .sign (nano::dev::genesis_key.prv, nano::dev::genesis_key.pub)
				 .build ();

	node1.process_active (send1);
	ASSERT_TIMELY (5s, node1.active.election (send1->qualified_root ()) != nullptr)

	node1.process_active (send2);
	std::shared_ptr<nano::election> election{};
	ASSERT_TIMELY (5s, (election = node1.active.election (send2->qualified_root ())) != nullptr)
	ASSERT_TIMELY_EQ (5s, election->blocks ().size (), 2);

	auto vote = nano::test::make_final_vote (nano::dev::genesis_key, { send2->hash () });
	ASSERT_EQ (nano::vote_code::vote, node1.route_vote (vote).at (send2->hash ()));

	ASSERT_TIMELY (5s, election->confirmed ());
	auto const winner = election->winner ();
	ASSERT_NE (nullptr, winner);
	ASSERT_EQ (*winner, *send2);
}

TEST (election, quorum_minimum_flip_fail)
{
	nano::test::system system;
	nano::node_config node_config = system.default_config ();
	node_config.online_weight_minimum = nano::dev::constants.genesis_amount;
	node_config.backlog_scan->enable = false;
	auto & node = *system.add_node (node_config);
	nano::state_block_builder builder;

	auto send1 = builder.make_block ()
				 .previous (nano::dev::genesis->hash ())
				 .account (nano::dev::genesis_key.pub)
				 .representative (nano::dev::genesis_key.pub)
				 .balance (node.online_reps.delta () - 1)
				 .link (nano::keypair{}.pub)
				 .work (*system.work.generate (nano::dev::genesis->hash ()))
				 .sign (nano::dev::genesis_key.prv, nano::dev::genesis_key.pub)
				 .build ();

	auto send2 = builder.make_block ()
				 .previous (nano::dev::genesis->hash ())
				 .account (nano::dev::genesis_key.pub)
				 .representative (nano::dev::genesis_key.pub)
				 .balance (node.online_reps.delta () - 1)
				 .link (nano::keypair{}.pub)
				 .work (*system.work.generate (nano::dev::genesis->hash ()))
				 .sign (nano::dev::genesis_key.prv, nano::dev::genesis_key.pub)
				 .build ();

	// process send1 and wait until its election appears
	node.process_active (send1);
	ASSERT_TIMELY (5s, node.active.election (send1->qualified_root ()))

	// process send2 and wait until it is added to the existing election
	node.process_active (send2);
	std::shared_ptr<nano::election> election;
	ASSERT_TIMELY (5s, election = node.active.election (send2->qualified_root ()))
	ASSERT_TIMELY_EQ (5s, election->blocks ().size (), 2);

	// genesis generates a final vote for send2 but it should not be enough to reach quorum due to the online_weight_minimum being so high
	auto vote = nano::test::make_final_vote (nano::dev::genesis_key, { send2->hash () });
	ASSERT_EQ (nano::vote_code::vote, node.route_vote (vote).at (send2->hash ()));

	// give the election some time before asserting it is not confirmed so that in case
	// it would be wrongfully confirmed, have that immediately fail instead of race
	WAIT (1s);
	ASSERT_FALSE (election->confirmed ());
	ASSERT_FALSE (node.block_confirmed (send2->hash ()));
}

// This test ensures blocks can be confirmed precisely at the quorum minimum
TEST (election, quorum_minimum_confirm_success)
{
	nano::test::system system;
	nano::node_config node_config = system.default_config ();
	node_config.online_weight_minimum = nano::dev::constants.genesis_amount;
	node_config.backlog_scan->enable = false;
	auto & node1 = *system.add_node (node_config);
	nano::keypair key1;
	nano::block_builder builder;
	auto send1 = builder.state ()
				 .account (nano::dev::genesis_key.pub)
				 .previous (nano::dev::genesis->hash ())
				 .representative (nano::dev::genesis_key.pub)
				 .balance (node1.online_reps.delta ()) // Only minimum quorum remains
				 .link (key1.pub)
				 .work (0)
				 .sign (nano::dev::genesis_key.prv, nano::dev::genesis_key.pub)
				 .build ();
	node1.work_generate_blocking (*send1);

	nano::test::process (node1, { send1 });
	auto election = nano::test::start_election (system, node1, send1->hash ());
	ASSERT_NE (nullptr, election);
	ASSERT_EQ (1, election->blocks ().size ());

	auto vote = nano::test::make_final_vote (nano::dev::genesis_key, { send1->hash () });
	ASSERT_EQ (nano::vote_code::vote, node1.route_vote (vote).at (send1->hash ()));
	ASSERT_NE (nullptr, node1.block (send1->hash ()));
	ASSERT_TIMELY (5s, election->confirmed ());
}

// checks that block cannot be confirmed if there is no enough votes to reach quorum
TEST (election, quorum_minimum_confirm_fail)
{
	nano::test::system system;
	nano::node_config node_config = system.default_config ();
	node_config.online_weight_minimum = nano::dev::constants.genesis_amount;
	node_config.backlog_scan->enable = false;
	auto & node1 = *system.add_node (node_config);

	nano::block_builder builder;
	auto send1 = builder.state ()
				 .account (nano::dev::genesis_key.pub)
				 .previous (nano::dev::genesis->hash ())
				 .representative (nano::dev::genesis_key.pub)
				 .balance (node1.online_reps.delta () - 1)
				 .link (nano::keypair{}.pub)
				 .work (*system.work.generate (nano::dev::genesis->hash ()))
				 .sign (nano::dev::genesis_key.prv, nano::dev::genesis_key.pub)
				 .build ();

	nano::test::process (node1, { send1 });
	auto election = nano::test::start_election (system, node1, send1->hash ());
	ASSERT_NE (nullptr, election);
	ASSERT_EQ (1, election->blocks ().size ());

	auto vote = nano::test::make_final_vote (nano::dev::genesis_key, { send1->hash () });
	ASSERT_EQ (nano::vote_code::vote, node1.route_vote (vote).at (send1->hash ()));

	// give the election a chance to confirm
	WAIT (1s);

	// it should not confirm because there should not be enough quorum
	ASSERT_TRUE (node1.block (send1->hash ()));
	ASSERT_FALSE (election->confirmed ());
}

// FIXME: this test fails on rare occasions. It needs a review.
TEST (election, quorum_minimum_update_weight_before_quorum_checks)
{
	nano::test::system system;

	nano::node_config node_config = system.default_config ();
	node_config.backlog_scan->enable = false;

	auto & node1 = *system.add_node (node_config);
	system.wallet (0)->insert_adhoc (nano::dev::genesis_key.prv);

	nano::keypair key1;
	nano::send_block_builder builder;
	// One raw short of what confirms a block while nothing is online and nothing has trended, the share of the configured minimum
	nano::uint128_t const nothing{ 0 };
	auto const amount = node_config.network_params.election.quorum_delta (nothing, nothing, node_config.online_weight_minimum.number ()) - 1;

	auto const latest = node1.latest (nano::dev::genesis_key.pub);
	auto const send1 = builder.make_block ()
					   .previous (latest)
					   .destination (key1.pub)
					   .balance (amount)
					   .sign (nano::dev::genesis_key.prv, nano::dev::genesis_key.pub)
					   .work (*system.work.generate (latest))
					   .build ();
	node1.process_active (send1);
	ASSERT_TIMELY (5s, node1.block (send1->hash ()) != nullptr);

	auto const open1 = nano::open_block_builder{}.make_block ().account (key1.pub).source (send1->hash ()).representative (key1.pub).sign (key1.prv, key1.pub).work (*system.work.generate (key1.pub)).build ();
	ASSERT_EQ (nano::block_status::progress, node1.process (open1));

	nano::keypair key2;
	auto const send2 = builder.make_block ()
					   .previous (open1->hash ())
					   .destination (key2.pub)
					   .balance (3)
					   .sign (key1.prv, key1.pub)
					   .work (*system.work.generate (open1->hash ()))
					   .build ();
	ASSERT_EQ (nano::block_status::progress, node1.process (send2));
	ASSERT_TIMELY_EQ (5s, node1.ledger.block_count (), 4);

	node_config.peering_port = system.get_available_port ();
	auto & node2 = *system.add_node (node_config);

	system.wallet (1)->insert_adhoc (key1.prv);
	ASSERT_TIMELY_EQ (10s, node2.ledger.block_count (), 4);

	std::shared_ptr<nano::election> election;
	ASSERT_TIMELY (5s, (election = node1.active.election (send1->qualified_root ())) != nullptr);
	ASSERT_EQ (1, election->blocks ().size ());

	auto vote1 = nano::test::make_final_vote (nano::dev::genesis_key, { send1->hash () });
	ASSERT_EQ (nano::vote_code::vote, node1.route_vote (vote1).at (send1->hash ()));

	auto channel = node1.network.find_node_id (node2.get_node_id ());
	ASSERT_NE (channel, nullptr);

	auto vote2 = nano::test::make_final_vote (key1, { send1->hash () });
	node1.rep_crawler.force_process (vote2, channel);

	ASSERT_FALSE (election->confirmed ());

	// Modify online_m for online_reps to more than is available, this checks that voting below updates it to current online reps.
	node1.online_reps.force_online_weight (node_config.online_weight_minimum.number () + 20);
	ASSERT_EQ (nano::vote_code::vote, node1.route_vote (vote2).at (send1->hash ()));
	ASSERT_TIMELY (5s, election->confirmed ());
	ASSERT_NE (nullptr, node1.block (send1->hash ()));
}

TEST (election, continuous_voting)
{
	nano::test::system system{};
	auto & node1 = *system.add_node ();
	system.wallet (0)->insert_adhoc (nano::dev::genesis_key.prv);

	// We want genesis to have just enough voting weight to be a principal rep, but not enough to confirm blocks on their own
	nano::keypair key1{};
	nano::send_block_builder builder{};
	auto send1 = builder.make_block ()
				 .previous (nano::dev::genesis->hash ())
				 .destination (key1.pub)
				 .balance (node1.balance (nano::dev::genesis_key.pub) / 10 * 1)
				 .sign (nano::dev::genesis_key.prv, nano::dev::genesis_key.pub)
				 .work (*system.work.generate (nano::dev::genesis->hash ()))
				 .build ();

	ASSERT_TRUE (nano::test::process (node1, { send1 }));
	nano::test::confirm (node1.ledger, send1);

	node1.stats.clear ();

	// Create a block that should be staying in AEC but not get confirmed
	auto send2 = builder.make_block ()
				 .previous (send1->hash ())
				 .destination (key1.pub)
				 .balance (node1.balance (nano::dev::genesis_key.pub) - 1)
				 .sign (nano::dev::genesis_key.prv, nano::dev::genesis_key.pub)
				 .work (*system.work.generate (send1->hash ()))
				 .build ();

	ASSERT_TRUE (nano::test::process (node1, { send2 }));
	ASSERT_TIMELY (5s, node1.active.active (*send2));

	// Ensure votes are broadcasted in continuous manner
	ASSERT_TIMELY (5s, node1.stats.count (nano::stat::type::election, nano::stat::detail::broadcast_vote) >= 5);
}

namespace
{
// Election filled to capacity with forks, one of them evicted by an incoming fork backed by cached rep weight
struct eviction_fixture
{
	std::shared_ptr<nano::election> election;
	std::vector<std::shared_ptr<nano::block>> forks; // The ten original forks, election started on forks[0]
	std::shared_ptr<nano::block> fork_new; // The incoming fork whose admission caused the eviction
	std::shared_ptr<nano::block> evicted; // The fork evicted to make room
	nano::account evicted_voter; // Zero-weight representative retaining the evicted fork's route
};

// Hands a fork to the node under test
using fork_publisher = std::function<void (std::shared_ptr<nano::block> const &)>;

// Fill a fresh election with ten genesis-chain forks handed over by `publish`, then evict one by admitting an eleventh fork carrying cached vote weight from `rep_key`
eviction_fixture setup_evicted_fork (nano::test::system & system, nano::node & node, nano::keypair const & rep_key, fork_publisher const & publish)
{
	nano::state_block_builder builder;

	// A second representative just above the principal minimum, the lowest weight that still has a tier, to drive evictions with cached weight
	auto const rep_weight = node.minimum_principal_weight () + 1;
	auto send_rep = builder.make_block ()
					.account (nano::dev::genesis_key.pub)
					.previous (nano::dev::genesis->hash ())
					.representative (nano::dev::genesis_key.pub)
					.balance (nano::dev::constants.genesis_amount - rep_weight)
					.link (rep_key.pub)
					.sign (nano::dev::genesis_key.prv, nano::dev::genesis_key.pub)
					.work (*system.work.generate (nano::dev::genesis->hash ()))
					.build ();
	auto open_rep = builder.make_block ()
					.account (rep_key.pub)
					.previous (0)
					.representative (rep_key.pub)
					.balance (rep_weight)
					.link (send_rep->hash ())
					.sign (rep_key.prv, rep_key.pub)
					.work (*system.work.generate (rep_key.pub))
					.build ();
	EXPECT_EQ (nano::block_status::progress, node.process (send_rep));
	EXPECT_EQ (nano::block_status::progress, node.process (open_rep));
	// Cement the setup chain so the fork elections are next in line for activation
	nano::test::confirm (node.ledger, send_rep);
	nano::test::confirm (node.ledger, open_rep);

	eviction_fixture fixture;

	// Ten forks of the same root fill the election to its block limit
	nano::keypair destination;
	auto const balance = nano::dev::constants.genesis_amount - rep_weight;
	auto make_fork = [&] (nano::uint128_t amount) {
		return builder.make_block ()
		.account (nano::dev::genesis_key.pub)
		.previous (send_rep->hash ())
		.representative (nano::dev::genesis_key.pub)
		.balance (balance - amount)
		.link (destination.pub)
		.sign (nano::dev::genesis_key.prv, nano::dev::genesis_key.pub)
		.work (*system.work.generate (send_rep->hash ()))
		.build ();
	};
	for (auto i = 0; i < 10; ++i)
	{
		fixture.forks.push_back (make_fork (1 + i));
	}

	publish (fixture.forks[0]);
	EXPECT_TIMELY (5s, (fixture.election = node.active.election (fixture.forks[0]->qualified_root ())) != nullptr);
	for (auto i = 1; i < 10; ++i)
	{
		publish (fixture.forks[i]);
	}
	EXPECT_TIMELY (5s, fixture.election->blocks ().size () == 10);

	// Give the lowest-hash non-winner a vote without changing its zero tally
	auto expected_evicted = *std::min_element (fixture.forks.begin () + 1, fixture.forks.end (), [] (auto const & lhs, auto const & rhs) {
		return lhs->hash () < rhs->hash ();
	});
	nano::keypair evicted_voter;
	fixture.evicted_voter = evicted_voter.pub;
	EXPECT_EQ (nano::vote_code::vote, fixture.election->vote (evicted_voter.pub, nano::vote::timestamp_min, expected_evicted->hash (), nano::vote_source::live));

	// An eleventh fork backed by cached rep weight evicts the lowest-hash zero-weight fork
	fixture.fork_new = make_fork (100);
	auto cached_vote = nano::test::make_vote (rep_key, { fixture.fork_new }, 0, 0);
	node.route_vote (cached_vote); // No election holds the hash yet, the vote parks in the vote cache
	publish (fixture.fork_new);
	EXPECT_TIMELY (5s, fixture.election->contains_block (fixture.fork_new->hash ()));

	// The cached vote follows the fork into the election, a full ballot weighs it from the next tick on
	EXPECT_TIMELY (5s, fixture.election->tally ().begin ()->first.weight > 0);

	// Exactly one of the original forks was evicted to make room, never the winner
	auto const held = fixture.election->blocks ();
	for (auto const & fork : fixture.forks)
	{
		if (!held.contains (fork->hash ()))
		{
			EXPECT_EQ (nullptr, fixture.evicted);
			fixture.evicted = fork;
		}
	}
	EXPECT_NE (nullptr, fixture.evicted);
	EXPECT_NE (fixture.forks[0], fixture.evicted);
	EXPECT_EQ (expected_evicted, fixture.evicted);
	return fixture;
}

// Fill a fresh election with forks submitted as live blocks, then evict one as above
eviction_fixture setup_evicted_fork (nano::test::system & system, nano::node & node, nano::keypair const & rep_key)
{
	return setup_evicted_fork (system, node, rep_key, [&node] (std::shared_ptr<nano::block> const & fork) {
		node.process_active (fork);
	});
}
}

// Eviction drops only the block: the vote route survives, so a representative voting for the evicted fork keeps updating this election instead of falling back to the vote cache
TEST (election, evicted_fork_keeps_receiving_votes)
{
	nano::test::system system;
	nano::node_config node_config = system.default_config ();
	node_config.backlog_scan->enable = false;
	auto & node = *system.add_node (node_config);
	nano::keypair rep_key;
	auto fixture = setup_evicted_fork (system, node, rep_key);

	// The route for the evicted fork survives the eviction
	ASSERT_TRUE (node.vote_router.contains (fixture.evicted->hash ()));

	// A vote for the evicted fork still reaches the election and is recorded against the rep
	auto vote = nano::test::make_vote (nano::dev::genesis_key, { fixture.evicted }, 0, 0);
	ASSERT_EQ (nano::vote_code::vote, node.route_vote (vote).at (fixture.evicted->hash ()));
	ASSERT_EQ (fixture.evicted->hash (), fixture.election->votes ().at (nano::dev::genesis_key.pub).hash);
}

/*
 * An evicted hash keeps its route only while at least one representative's current vote names it.
 * Moving the last such vote removes the route; a held block keeps its route without current vote support.
 */
TEST (election, evicted_route_released_after_last_vote_moves)
{
	nano::test::system system;
	nano::node_config node_config = system.default_config ();
	node_config.backlog_scan->enable = false;
	auto & node = *system.add_node (node_config);
	nano::keypair rep_key;
	auto fixture = setup_evicted_fork (system, node, rep_key);

	ASSERT_TRUE (node.vote_router.contains (fixture.evicted->hash ()));
	// Add a second current vote for the evicted hash
	ASSERT_EQ (nano::vote_code::vote, fixture.election->vote (nano::dev::genesis_key.pub, nano::vote::timestamp_min, fixture.evicted->hash (), nano::vote_source::cache));

	// Moving one representative away leaves the route supported by the other
	ASSERT_EQ (nano::vote_code::vote, fixture.election->vote (fixture.evicted_voter, nano::vote::timestamp_min + 1, fixture.fork_new->hash (), nano::vote_source::cache));
	ASSERT_TRUE (node.vote_router.contains (fixture.evicted->hash ()));

	// Moving the last representative away releases the route
	ASSERT_EQ (nano::vote_code::vote, fixture.election->vote (nano::dev::genesis_key.pub, nano::vote::timestamp_min + 1, fixture.fork_new->hash (), nano::vote_source::cache));
	ASSERT_FALSE (node.vote_router.contains (fixture.evicted->hash ()));

	// Moving the sole vote away from a held block leaves its route intact
	ASSERT_EQ (nano::vote_code::vote, fixture.election->vote (nano::dev::genesis_key.pub, nano::vote::timestamp_min + 2, fixture.forks[0]->hash (), nano::vote_source::cache));
	ASSERT_EQ (nano::vote_code::vote, fixture.election->vote (nano::dev::genesis_key.pub, nano::vote::timestamp_min + 3, fixture.fork_new->hash (), nano::vote_source::cache));
	ASSERT_TRUE (node.vote_router.contains (fixture.forks[0]->hash ()));
}

/*
 * Eviction erases the evicted fork from the duplicate filter, so a later copy of it can be received again, while the forks the election still holds stay filtered
 */
TEST (election, evicted_fork_leaves_duplicate_filter)
{
	nano::test::system system;
	nano::node_config node_config = system.default_config ();
	node_config.backlog_scan->enable = false;
	auto & node = *system.add_node (node_config);
	nano::keypair rep_key;

	// Each fork arrives as a peer's publish would, through the duplicate filter and on to the block processor
	auto const publish = [&node] (std::shared_ptr<nano::block> const & fork) {
		node.network.filter.insert (node.network.filter.hash (*fork));
		node.process_active (fork);
	};
	auto fixture = setup_evicted_fork (system, node, rep_key, publish);

	// The evicted fork went through the filter on arrival and is erased from it once evicted
	ASSERT_TIMELY (5s, !node.network.filter.contains (node.network.filter.hash (*fixture.evicted)));

	// The forks the election holds, the one admitted in its place included, are still filtered
	ASSERT_TRUE (node.network.filter.contains (node.network.filter.hash (*fixture.fork_new)));
	for (auto const & fork : fixture.forks)
	{
		if (fork != fixture.evicted)
		{
			ASSERT_TRUE (node.network.filter.contains (node.network.filter.hash (*fork)));
		}
	}
}

/*
 * The router looks a route up under its own lock and releases it before delivering the vote, so a vote for an evicted fork can be dispatched while the route exists and arrive after the last supporting vote moved away and released it.
 * The delivered vote makes the evicted hash current again and the election must route it again, otherwise later votes for it no longer reach this election.
 * The late delivery is modelled by calling the election directly once the route is gone.
 */
TEST (election, in_flight_vote_restores_released_route)
{
	nano::test::system system;
	nano::node_config node_config = system.default_config ();
	node_config.backlog_scan->enable = false;
	auto & node = *system.add_node (node_config);
	nano::keypair rep_key;
	auto fixture = setup_evicted_fork (system, node, rep_key);

	// The sole supporting vote moves away and releases the route
	ASSERT_TRUE (node.vote_router.contains (fixture.evicted->hash ()));
	ASSERT_EQ (nano::vote_code::vote, fixture.election->vote (fixture.evicted_voter, nano::vote::timestamp_min + 1, fixture.fork_new->hash (), nano::vote_source::cache));
	ASSERT_FALSE (node.vote_router.contains (fixture.evicted->hash ()));

	// A vote dispatched before the release arrives and is recorded for the evicted hash
	nano::keypair late_voter;
	ASSERT_EQ (nano::vote_code::vote, fixture.election->vote (late_voter.pub, nano::vote::timestamp_min, fixture.evicted->hash (), nano::vote_source::live));
	ASSERT_EQ (fixture.evicted->hash (), fixture.election->votes ().at (late_voter.pub).hash);

	// A current vote names the evicted hash again, so it is routed and later votes for it reach the election
	ASSERT_TRUE (node.vote_router.contains (fixture.evicted->hash ()));
	nano::keypair next_voter;
	auto vote = nano::test::make_vote (next_voter, { fixture.evicted }, 0, 0);
	ASSERT_EQ (nano::vote_code::vote, node.route_vote (vote).at (fixture.evicted->hash ()));
	ASSERT_EQ (fixture.evicted->hash (), fixture.election->votes ().at (next_voter.pub).hash);
}

/*
 * A vote for a held block can be dispatched by the router while its route exists and arrive after a publish evicted the block and released its unsupported route.
 * The delivered vote names an unheld hash, so the election must route it again for later votes to reach this election.
 * The late delivery is modelled by calling the election directly once the block is evicted.
 */
TEST (election, in_flight_vote_restores_evicted_route)
{
	nano::test::system system;
	nano::node_config node_config = system.default_config ();
	node_config.backlog_scan->enable = false;
	auto & node = *system.add_node (node_config);
	nano::keypair rep_key;
	auto fixture = setup_evicted_fork (system, node, rep_key);
	auto reference = std::dynamic_pointer_cast<nano::state_block> (fixture.fork_new);
	ASSERT_NE (nullptr, reference);

	// Wait for the rep's replayed vote to back the admitted fork, so the next eviction picks a fork nobody voted for
	ASSERT_TIMELY (5s, fixture.election->votes ().contains (rep_key.pub));

	// Another fork backed by cached rep weight evicts a held block without votes, releasing its route with it
	auto const held_before = fixture.election->blocks ();
	nano::state_block_builder builder;
	auto fork = builder.make_block ()
				.account (reference->account_field ().value ())
				.previous (reference->previous ())
				.representative (reference->representative_field ().value ())
				.balance (reference->balance_field ().value ().number () - 1)
				.link (reference->link_field ().value ())
				.sign (nano::dev::genesis_key.prv, nano::dev::genesis_key.pub)
				.work (0)
				.build ();
	node.vote_cache.insert (nano::test::make_vote (rep_key, { fork }, 1, 0), 0 /* any weight */);
	ASSERT_TRUE (fixture.election->publish (fork));
	std::shared_ptr<nano::block> evicted;
	for (auto const & [hash, block] : held_before)
	{
		if (!fixture.election->contains_block (hash))
		{
			ASSERT_EQ (nullptr, evicted);
			evicted = block;
		}
	}
	ASSERT_NE (nullptr, evicted);
	ASSERT_FALSE (node.vote_router.contains (evicted->hash ()));

	// A vote dispatched before the eviction arrives and is recorded for the now unheld hash
	nano::keypair late_voter;
	ASSERT_EQ (nano::vote_code::vote, fixture.election->vote (late_voter.pub, nano::vote::timestamp_min, evicted->hash (), nano::vote_source::live));
	ASSERT_EQ (evicted->hash (), fixture.election->votes ().at (late_voter.pub).hash);

	// A current vote names the evicted hash, so it is routed and later votes for it reach the election
	ASSERT_TRUE (node.vote_router.contains (evicted->hash ()));
	nano::keypair next_voter;
	auto vote = nano::test::make_vote (next_voter, { evicted }, 0, 0);
	ASSERT_EQ (nano::vote_code::vote, node.route_vote (vote).at (evicted->hash ()));
	ASSERT_EQ (evicted->hash (), fixture.election->votes ().at (next_voter.pub).hash);
}

/*
 * Repeated replacement must not retain every route an election has created.
 * Route count stays bounded by held blocks plus evicted hashes still named by current votes.
 */
TEST (election, evicted_routes_do_not_accumulate)
{
	nano::test::system system;
	nano::node_config node_config = system.default_config ();
	node_config.backlog_scan->enable = false;
	auto & node = *system.add_node (node_config);
	nano::keypair rep_key;
	auto fixture = setup_evicted_fork (system, node, rep_key);
	auto reference = std::dynamic_pointer_cast<nano::state_block> (fixture.fork_new);
	ASSERT_NE (nullptr, reference);

	// Track every block seen while repeatedly replacing a full ballot
	std::vector<std::shared_ptr<nano::block>> observed = fixture.forks;
	observed.push_back (fixture.fork_new);
	nano::state_block_builder builder;
	// Each fork carries enough cached weight to enter and force another replacement
	for (uint64_t i = 0; i < 20; ++i)
	{
		auto fork = builder.make_block ()
					.account (reference->account_field ().value ())
					.previous (reference->previous ())
					.representative (reference->representative_field ().value ())
					.balance (reference->balance_field ().value ().number () - 1 - i)
					.link (reference->link_field ().value ())
					.sign (nano::dev::genesis_key.prv, nano::dev::genesis_key.pub)
					.work (0)
					.build ();
		node.vote_cache.insert (nano::test::make_vote (rep_key, { fork }, i + 1, 0), 0 /* any weight */);
		ASSERT_TRUE (fixture.election->publish (fork));
		observed.push_back (fork);
	}

	// Only held blocks and the one vote-backed evicted fork retain routes
	auto const route_count = std::count_if (observed.begin (), observed.end (), [&node] (auto const & block) {
		return node.vote_router.contains (block->hash ());
	});
	ASSERT_EQ (fixture.election->block_count () + 1, route_count);
}

// Erasing an election removes the vote routes of its evicted forks along with those of the held blocks, so no route outlives the election it points to
TEST (election, erase_disconnects_evicted_forks)
{
	nano::test::system system;
	nano::node_config node_config = system.default_config ();
	node_config.backlog_scan->enable = false;
	auto & node = *system.add_node (node_config);
	nano::keypair rep_key;
	auto fixture = setup_evicted_fork (system, node, rep_key);

	// Held and evicted hashes are all routed while the election lives
	ASSERT_TRUE (node.vote_router.contains (fixture.evicted->hash ()));
	ASSERT_TRUE (node.vote_router.contains (fixture.fork_new->hash ()));

	ASSERT_TRUE (node.active.erase (fixture.forks[0]->qualified_root ()));
	for (auto const & fork : fixture.forks)
	{
		ASSERT_FALSE (node.vote_router.contains (fork->hash ()));
	}
	ASSERT_FALSE (node.vote_router.contains (fixture.fork_new->hash ()));
}

/*
 * A representative can finalize a fork while it is evicted: the retained route delivers the final vote to the election, where it accumulates behind the unheld hash without confirming anything, since only a held block can win.
 * When the finalized block then returns, its retained weight readmits it and the election re-evaluates immediately, reaching final quorum on the returned winner.
 * This is the votes-before-block principle inside a live election: consensus completes the moment the missing block arrives.
 */
TEST (election, evicted_fork_readmission_confirms)
{
	nano::test::system system;
	nano::node_config node_config = system.default_config ();
	node_config.backlog_scan->enable = false;
	auto & node = *system.add_node (node_config);
	nano::keypair rep_key;
	auto fixture = setup_evicted_fork (system, node, rep_key);

	// The rep finalizes the evicted fork; the vote is recorded, but nothing confirms while the block is unheld
	auto final_vote = nano::test::make_final_vote (nano::dev::genesis_key, { fixture.evicted });
	ASSERT_EQ (nano::vote_code::vote, node.route_vote (final_vote).at (fixture.evicted->hash ()));
	ASSERT_EQ (fixture.evicted->hash (), fixture.election->votes ().at (nano::dev::genesis_key.pub).hash);
	WAIT (500ms);
	ASSERT_FALSE (fixture.election->confirmed ());

	// The finalized block returns: its retained weight readmits it and the election confirms it on the spot
	node.process_active (fixture.evicted);
	ASSERT_TIMELY (5s, fixture.election->confirmed ());
	ASSERT_EQ (fixture.evicted->hash (), fixture.election->winner ()->hash ());
}

/*
 * A final vote from a representative with no weight is recorded on the election but confirms nothing
 */
TEST (election, confirm_insufficient_pos)
{
	nano::test::system system (1);
	auto & node = *system.nodes[0];

	// A send from genesis with an election started for it
	nano::block_builder builder;
	auto block = builder
				 .send ()
				 .previous (nano::dev::genesis->hash ())
				 .destination (0)
				 .balance (nano::dev::constants.genesis_amount - 1)
				 .sign (nano::dev::genesis_key.prv, nano::dev::genesis_key.pub)
				 .work (*system.work.generate (nano::dev::genesis->hash ()))
				 .build ();
	ASSERT_EQ (nano::block_status::progress, node.process (block));
	auto election = nano::test::start_election (system, node, block->hash ());
	ASSERT_NE (nullptr, election);
	ASSERT_EQ (0, election->votes ().size ());

	// The vote arrives as a message over a loopback channel, from a key that holds nothing
	nano::keypair weightless;
	nano::messages::confirm_ack const message{ nano::dev::network_params.network, nano::test::make_final_vote (weightless, { block }) };
	node.inbound (message, std::make_shared<nano::transport::inproc::channel> (node, node));

	// Counted among the votes without confirming the election
	ASSERT_TIMELY_EQ (5s, 1, election->votes ().size ());
	ASSERT_FALSE (election->confirmed ());
}

/*
 * A final vote from the representative holding the whole supply confirms the election by itself
 */
TEST (election, confirm_sufficient_pos)
{
	nano::test::system system (1);
	auto & node = *system.nodes[0];

	// A send from genesis with an election started for it
	nano::block_builder builder;
	auto block = builder
				 .send ()
				 .previous (nano::dev::genesis->hash ())
				 .destination (0)
				 .balance (nano::dev::constants.genesis_amount - 1)
				 .sign (nano::dev::genesis_key.prv, nano::dev::genesis_key.pub)
				 .work (*system.work.generate (nano::dev::genesis->hash ()))
				 .build ();
	ASSERT_EQ (nano::block_status::progress, node.process (block));
	auto election = nano::test::start_election (system, node, block->hash ());
	ASSERT_NE (nullptr, election);
	ASSERT_EQ (0, election->votes ().size ());

	// The genesis key holds all the weight there is, so its final vote is quorum on its own
	nano::messages::confirm_ack const message{ nano::dev::network_params.network, nano::test::make_final_vote (nano::dev::genesis_key, { block }) };
	node.inbound (message, std::make_shared<nano::transport::inproc::channel> (node, node));

	// Counted and enough to confirm once the election is ticked
	ASSERT_TIMELY_EQ (5s, 1, election->votes ().size ());
	ASSERT_TIMELY (5s, election->confirmed ());
}

/*
 * An election that starts passive, as one whose block arrived after its votes does, only listens for the passive duration before it turns active and requests votes
 */
TEST (election, passive_duration)
{
	nano::test::system system (1);
	auto & node = *system.nodes[0];
	auto const passive_duration = node.network_params.election.passive_duration;

	// The election's passive phase starts between the two readings
	auto const before = std::chrono::steady_clock::now ();
	auto election = std::make_shared<nano::election> (node.active.host, nano::dev::genesis, nano::election_behavior::priority, /* bucket */ 0);
	auto const after = std::chrono::steady_clock::now ();
	ASSERT_EQ (nano::election_state::passive, election->state ());

	// No time has passed yet, so it keeps listening without requesting votes
	ASSERT_FALSE (election->tick (node.electorate (), before).request_votes);
	ASSERT_EQ (nano::election_state::passive, election->state ());

	// Past the passive duration it turns active
	auto const later = after + passive_duration * 2;
	ASSERT_FALSE (election->tick (node.electorate (), later).request_votes);
	ASSERT_EQ (nano::election_state::active, election->state ());

	// The first tick as an active election requests votes
	ASSERT_TRUE (election->tick (node.electorate (), later).request_votes);
}

/*
 * A voting node votes normal for the winner of an open election that has not reached quorum
 */
TEST (election, voting_for_normal)
{
	nano::test::system system (1);
	auto & node = *system.nodes[0];
	system.wallet (0)->insert_adhoc (nano::dev::genesis_key.prv); // Local representative that can vote
	auto election = std::make_shared<nano::election> (node.active.host, nano::dev::genesis, nano::election_behavior::priority, /* bucket */ 0);
	ASSERT_TRUE (election->transition_active ());

	// Without votes the initial block is the winner and nowhere near quorum
	nano::vote_intent const expected{ nano::dev::genesis->qualified_root (), nano::dev::genesis->hash (), nano::vote_type::normal };
	ASSERT_EQ (expected, election->voting_for ().value ());
}

/*
 * The vote turns final once a tick finds the winner at quorum, before final votes confirm the election, and stays final after confirmation.
 * That tick also queues the final vote at once, through the same intent.
 */
TEST (election, voting_for_final)
{
	nano::test::system system (1);
	auto & node = *system.nodes[0];
	system.wallet (0)->insert_adhoc (nano::dev::genesis_key.prv); // Local representative that can vote
	auto election = std::make_shared<nano::election> (node.active.host, nano::dev::genesis, nano::election_behavior::priority, /* bucket */ 0);
	ASSERT_TRUE (election->transition_active ());

	// Genesis holds enough weight to reach quorum on its own
	ASSERT_GE (node.ledger.weight (nano::dev::genesis_key.pub), node.online_reps.delta ());

	// A normal vote from genesis, online as a representative whose vote came through the router is, puts the winner past quorum without confirming the election
	node.online_reps.observe (nano::dev::genesis_key.pub);
	ASSERT_EQ (nano::vote_code::vote, election->vote (nano::dev::genesis_key.pub, nano::vote::timestamp_min, nano::dev::genesis->hash (), nano::vote_source::live));
	tick (node, election);
	ASSERT_FALSE (election->confirmed ());
	nano::vote_intent const expected{ nano::dev::genesis->qualified_root (), nano::dev::genesis->hash (), nano::vote_type::final };
	ASSERT_EQ (expected, election->voting_for ().value ());

	// The first quorum handed the final vote to the generator right away, counted like every vote the election broadcasts
	ASSERT_EQ (1, node.stats.count (nano::stat::type::vote_generator_final, nano::stat::detail::queue));
	ASSERT_EQ (1, election->get_status ().vote_broadcast_count);
	ASSERT_EQ (1, node.stats.count (nano::stat::type::election, nano::stat::detail::broadcast_vote));
	ASSERT_EQ (1, node.stats.count (nano::stat::type::election, nano::stat::detail::broadcast_vote_final));

	// A confirmed election keeps voting final
	election->force_confirm ();
	ASSERT_TRUE (election->confirmed ());
	ASSERT_EQ (expected, election->voting_for ().value ());
}

/*
 * A node without a voting representative casts no vote in an open election, and reaching quorum queues none
 */
TEST (election, voting_for_not_voting)
{
	nano::test::system system (1);
	auto & node = *system.nodes[0];
	ASSERT_FALSE (node.is_voting ());
	auto election = std::make_shared<nano::election> (node.active.host, nano::dev::genesis, nano::election_behavior::priority, /* bucket */ 0);
	ASSERT_TRUE (election->transition_active ());

	// No vote before quorum
	ASSERT_FALSE (election->voting_for ());

	// Nor after it, and no final vote went to the generator
	ASSERT_EQ (nano::vote_code::vote, election->vote (nano::dev::genesis_key.pub, nano::vote::timestamp_min, nano::dev::genesis->hash (), nano::vote_source::live));
	ASSERT_FALSE (election->voting_for ());
	ASSERT_EQ (0, node.stats.count (nano::stat::type::vote_generator_final, nano::stat::detail::queue));
	ASSERT_EQ (0, election->get_status ().vote_broadcast_count);
}

/*
 * An election that ended without a decision, cancelled or expired, casts no vote even on a voting node
 */
TEST (election, voting_for_sealed_without_decision)
{
	nano::test::system system (1);
	auto & node = *system.nodes[0];
	system.wallet (0)->insert_adhoc (nano::dev::genesis_key.prv); // Local representative that can vote

	// A cancelled election
	auto cancelled = std::make_shared<nano::election> (node.active.host, nano::dev::genesis, nano::election_behavior::priority, /* bucket */ 0);
	ASSERT_EQ (nano::election_state::cancelled, cancelled->cancel ().current);
	ASSERT_FALSE (cancelled->voting_for ());

	// An election ticked past its time to live expires
	auto expired = std::make_shared<nano::election> (node.active.host, nano::dev::genesis, nano::election_behavior::priority, /* bucket */ 0);
	ASSERT_TRUE (expired->tick (node.electorate (), std::chrono::steady_clock::now () + 10min).cleanup);
	ASSERT_TRUE (expired->failed ());
	ASSERT_FALSE (expired->voting_for ());
}

namespace
{
// A block that is not in any ledger, enough for an election to hold as a fork
std::shared_ptr<nano::block> make_unchecked_fork ()
{
	nano::keypair key;
	nano::block_builder builder;
	return builder.send ()
	.previous (nano::dev::genesis->hash ())
	.destination (key.pub)
	.balance (0)
	.sign (key.prv, key.pub)
	.work (0)
	.build ();
}
}

/*
 * An election needs no node, only a host and the electorate it is ticked with. This one runs on a host of the test's own, with an electorate where a single final vote reaches quorum.
 * The host receives the confirmation as the core reported it, and the election adds the wall-clock time of its end to the status it reports itself.
 */
TEST (election, host_receives_confirmation)
{
	// A host of a voting node that records what the election asks for
	nano::logger logger;
	nano::stats stats{ logger };
	std::deque<nano::election_effects> performed;
	nano::election_host const host{
		.network_params = nano::dev::network_params,
		.stats = stats,
		.logger = logger,
		.queries = {
		.voting_query = [] () { return true; },
		},
		.cached_tally_query = [] (nano::block_hash const &) { return nano::uint128_t{ 0 }; },
		.perform = [&performed] (std::shared_ptr<nano::election> const &, nano::election_effects const & effects) { performed.push_back (effects); },
	};
	auto election = std::make_shared<nano::election> (host, nano::dev::genesis, nano::election_behavior::priority);

	// One final vote is recorded, which asks for nothing yet
	auto const before = std::chrono::system_clock::now ();
	nano::keypair representative;
	ASSERT_EQ (nano::vote_code::vote, election->vote (representative.pub, nano::vote::timestamp_final, nano::dev::genesis->hash (), nano::vote_source::live));
	ASSERT_FALSE (election->confirmed ());
	ASSERT_TRUE (performed.empty ());

	// A tick with an electorate where that representative outweighs the quorum delta confirms
	nano::electorate_snapshot const electorate{ .weights = { { representative.pub, 100 } }, .online = { representative.pub }, .online_weight = 100, .delta = 67 };
	election->tick (electorate, std::chrono::steady_clock::now ());
	ASSERT_TRUE (election->confirmed ());

	// The host got one set of effects: the final vote of this node, the winner to process and the confirmation
	ASSERT_EQ (1, performed.size ());
	auto const & effects = performed.front ();
	ASSERT_EQ (nano::vote_type::final, effects.vote.value ().type);
	ASSERT_NE (nullptr, effects.process);
	ASSERT_EQ (nano::dev::genesis->hash (), effects.process->hash ());
	ASSERT_TRUE (effects.changed);
	ASSERT_EQ (nano::dev::genesis->hash (), effects.confirmed.value ().winner->hash ());

	// The election reports the same status with the wall-clock end of its confirmation added
	auto const status = election->get_status ();
	ASSERT_EQ (effects.confirmed.value ().election_duration, status.election_duration);
	ASSERT_EQ (effects.confirmed.value ().final_tally, status.final_tally);
	ASSERT_GE (status.election_end, before);
	ASSERT_EQ (1, stats.count (nano::stat::type::election, nano::stat::detail::confirm_once));
}

/*
 * With a full ballot publish () releases the election mutex while the host looks up the cached weight of a new fork.
 * Whatever seals the election in that window wins: here the lookup itself cancels the election, as another thread could at that point.
 * The fork is not admitted and the election asks for nothing on its behalf, neither a route nor a filter erase.
 * A ballot with room, a block already held and a sealed election take no lookup.
 */
TEST (election, publish_cancelled_during_cached_tally_lookup)
{
	// A host whose cached tally lookup cancels the election it is asked by, recording what the election asks for
	nano::logger logger;
	nano::stats stats{ logger };
	std::shared_ptr<nano::election> election;
	std::deque<nano::election_effects> performed;
	size_t lookups{ 0 };
	nano::election_host const host{
		.network_params = nano::dev::network_params,
		.stats = stats,
		.logger = logger,
		.queries = {
		.voting_query = [] () { return false; },
		},
		.cached_tally_query = [&] (nano::block_hash const &) {
			// Runs while publish () has released the election mutex, so the election can be cancelled from here
			++lookups;
			auto const transition = election->cancel ();
			EXPECT_EQ (nano::election_state::cancelled, transition.current);
			return nano::uint128_t{ 1 }; },
		.perform = [&performed] (std::shared_ptr<nano::election> const &, nano::election_effects const & effects) { performed.push_back (effects); },
	};
	election = std::make_shared<nano::election> (host, nano::dev::genesis, nano::election_behavior::priority);

	// Fill the ballot, which never needs the lookup
	std::shared_ptr<nano::block> held;
	while (election->block_count () < nano::election_ballot::default_max_blocks)
	{
		held = make_unchecked_fork ();
		ASSERT_TRUE (election->publish (held));
	}
	ASSERT_EQ (0, lookups);

	// Neither does a block the full ballot already holds
	ASSERT_FALSE (election->publish (held));
	ASSERT_EQ (0, lookups);
	performed.clear ();

	// One more fork would be weighed against the held ones, and the election is cancelled while its cached weight is looked up
	auto const fork = make_unchecked_fork ();
	ASSERT_FALSE (election->publish (fork));
	ASSERT_EQ (1, lookups);
	ASSERT_EQ (nano::election_state::cancelled, election->state ());
	ASSERT_FALSE (election->contains_block (fork->hash ()));

	// The cancellation asked to be ticked, the fork asked for nothing and so never reached the host
	ASSERT_EQ (1, performed.size ());
	auto const & effects = performed.front ();
	ASSERT_TRUE (effects.changed);
	ASSERT_FALSE (effects.connect.has_value ());
	ASSERT_FALSE (effects.disconnect.has_value ());
	ASSERT_EQ (nullptr, effects.unfilter);

	// A sealed election admits nothing, so another fork is not looked up at all
	ASSERT_FALSE (election->publish (make_unchecked_fork ()));
	ASSERT_EQ (1, lookups);
}

/*
 * A representative that was not online casts its vote after the round's electorate was read.
 * The router marks it online before the election records the vote, but the electorate at hand does not know that, and its quorum was derived without the representative:
 * here the vote of the larger representative alone outweighs the quorum that the smaller one gives, although it is short of the quorum of both.
 * The election defers its tick instead of weighing the vote against that quorum. The next electorate holds both representatives and the election is tallied against the quorum of both.
 */
TEST (election, vote_after_electorate_defers_tick)
{
	nano::test::system system;
	nano::node_flags flags;
	flags.disable_aec_loop = true; // The test ticks the election itself
	flags.disable_rep_crawler = true; // Only votes mark a representative online
	auto & node = *system.add_node (flags);

	// Two representatives: the second key gets two fifths of the supply, genesis keeps the rest
	nano::keypair key;
	auto const amount = nano::dev::constants.genesis_amount / 5 * 2;
	nano::state_block_builder builder;
	auto send = builder.make_block ()
				.account (nano::dev::genesis_key.pub)
				.previous (nano::dev::genesis->hash ())
				.representative (nano::dev::genesis_key.pub)
				.balance (nano::dev::constants.genesis_amount - amount)
				.link (key.pub)
				.sign (nano::dev::genesis_key.prv, nano::dev::genesis_key.pub)
				.work (*system.work.generate (nano::dev::genesis->hash ()))
				.build ();
	auto open = builder.make_block ()
				.account (key.pub)
				.previous (0)
				.representative (key.pub)
				.balance (amount)
				.link (send->hash ())
				.sign (key.prv, key.pub)
				.work (*system.work.generate (key.pub))
				.build ();
	ASSERT_TRUE (nano::test::process (node, { send, open }));
	nano::test::confirm (node.ledger, open);
	ASSERT_TIMELY_EQ (5s, amount, node.weight (key.pub));

	// An election on the next block of genesis; nobody has voted yet, so no representative is online
	auto block = builder.make_block ()
				 .account (nano::dev::genesis_key.pub)
				 .previous (send->hash ())
				 .representative (nano::dev::genesis_key.pub)
				 .balance (nano::dev::constants.genesis_amount - amount - 1)
				 .link (nano::keypair{}.pub)
				 .sign (nano::dev::genesis_key.prv, nano::dev::genesis_key.pub)
				 .work (*system.work.generate (send->hash ()))
				 .build ();
	ASSERT_TRUE (nano::test::process (node, { block }));
	auto election = nano::test::start_election (system, node, block->hash ());
	ASSERT_NE (nullptr, election);
	ASSERT_TRUE (node.online_reps.list ().empty ());

	// The smaller representative votes and is tallied, which leaves it as the only one online
	ASSERT_EQ (nano::vote_code::vote, node.route_vote (nano::test::make_vote (key, { block }, nano::vote::timestamp_min)).at (block->hash ()));
	tick (node, election);
	ASSERT_EQ (amount, election->get_status ().tally.number ());

	// The electorate of the next round is read before genesis votes: its quorum derives from the smaller representative alone and genesis outweighs it
	auto const before = node.electorate ();
	auto const genesis_weight = before.weight (nano::dev::genesis_key.pub);
	ASSERT_TRUE (before.contains (key.pub));
	ASSERT_FALSE (before.contains (nano::dev::genesis_key.pub));
	ASSERT_GT (genesis_weight, before.delta);

	// The final vote of genesis reaches the election through the router
	ASSERT_EQ (nano::vote_code::vote, node.route_vote (nano::test::make_final_vote (nano::dev::genesis_key, { block })).at (block->hash ()));
	ASSERT_TRUE (election->votes ().contains (nano::dev::genesis_key.pub));

	// Ticked with the electorate from before, the election defers: the vote is not weighed and the last tally stands
	election->tick (before, std::chrono::steady_clock::now ());
	ASSERT_EQ (1, node.stats.count (nano::stat::type::election, nano::stat::detail::tally_deferred));
	ASSERT_EQ (amount, election->get_status ().tally.number ());
	ASSERT_EQ (0, election->get_status ().final_tally.number ());
	ASSERT_FALSE (election->confirmed ());

	// The next electorate holds genesis as well and derives its quorum from both, which the final vote of genesis alone does not reach
	auto const after = node.electorate ();
	ASSERT_TRUE (after.contains (nano::dev::genesis_key.pub));
	ASSERT_EQ (genesis_weight + amount, after.online_weight);
	ASSERT_LT (genesis_weight, after.delta);
	election->tick (after, std::chrono::steady_clock::now ());
	ASSERT_EQ (1, node.stats.count (nano::stat::type::election, nano::stat::detail::tally_deferred));
	ASSERT_EQ (genesis_weight, election->get_status ().final_tally.number ());
	ASSERT_FALSE (election->confirmed ());

	// With the final vote of the smaller representative the quorum of both is met
	ASSERT_EQ (nano::vote_code::vote, node.route_vote (nano::test::make_final_vote (key, { block })).at (block->hash ()));
	tick (node, election);
	ASSERT_TRUE (election->confirmed ());
}
