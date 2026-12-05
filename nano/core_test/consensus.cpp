#include <nano/lib/blockbuilders.hpp>
#include <nano/lib/blocks.hpp>
#include <nano/secure/election_core.hpp>
#include <nano/secure/network_params.hpp>
#include <nano/secure/vote.hpp>
#include <nano/test_common/election_network.hpp>
#include <nano/test_common/testutil.hpp>

#include <gtest/gtest.h>

#include <algorithm>
#include <chrono>
#include <span>
#include <vector>

using namespace std::chrono_literals;

namespace
{
using scenario = nano::test::election_scenario;

std::chrono::steady_clock::time_point constexpr epoch{};

// Blocks of a contested root by letter, in ascending hash order
size_t constexpr block_a{ 0 };
size_t constexpr block_b{ 1 };

// Timestamps of non-final votes, each ranks above the one before; a final vote carries nano::vote::timestamp_final
uint64_t constexpr first_timestamp{ nano::vote::timestamp_min };
uint64_t constexpr second_timestamp{ nano::vote::timestamp_min * 2 };

/*
 * One election with everything it reads set by the test: the weight of each representative and the quorum delta its ticks tally with, and whether the node votes.
 * `low` and `high` are forks of one root, named after the order of their hashes.
 */
class lone_election final
{
public:
	lone_election () :
		queries{
			.voting_query = [this] () { return voting; },
		}
	{
		auto const first = block ();
		auto const second = block ();
		bool const ordered = first->hash () < second->hash ();
		low = ordered ? first : second;
		high = ordered ? second : first;
	}

	// The queries capture the fixture, so it stays where it is
	lone_election (lone_election const &) = delete;

	// A representative with the given weight
	nano::account rep (nano::uint128_t weight)
	{
		nano::account const account{ ++rep_count };
		weights[account] = weight;
		return account;
	}

	// An election that starts on the given block
	nano::election_core start (std::shared_ptr<nano::block> const & initial, std::chrono::steady_clock::time_point now = epoch) const
	{
		return nano::election_core{ initial, nano::election_behavior::priority, constants, queries, now };
	}

	// A tick that tallies with the weights and the quorum delta as they are now
	nano::election_tick_result tick (nano::election_core & election, std::chrono::steady_clock::time_point now) const
	{
		nano::weight_snapshot const snapshot{ .time = now, .weights = weights, .delta = quorum_delta };
		return election.tick (snapshot, now);
	}

	// A live vote of a representative of the highest tier
	nano::election_vote_result vote (nano::election_core & election, nano::account const & representative, uint64_t timestamp, std::shared_ptr<nano::block> const & block, std::chrono::steady_clock::time_point now) const
	{
		return election.vote (representative, timestamp, block->hash (), nano::vote_source::live, nano::rep_tier::tier_3, now);
	}

public:
	nano::rep_weight_map weights;
	nano::uint128_t quorum_delta{ 67 };
	bool voting{ true };
	nano::election_constants constants;
	nano::election_queries queries;
	std::shared_ptr<nano::block> low;
	std::shared_ptr<nano::block> high;

private:
	// Another fork of the fixture's root
	std::shared_ptr<nano::block> block ()
	{
		nano::block_builder builder;
		return builder.send ()
		.previous (nano::block_hash{ 1 })
		.destination (nano::account{ ++block_count })
		.balance (0)
		.sign_zero ()
		.work (0)
		.build ();
	}

	uint64_t rep_count{ 0 };
	uint64_t block_count{ 0 };
};
}

/*
 * Two voters of 60 and 40 and a fork. The lighter voter follows the heavier one, so whichever block each starts on and in whatever order blocks, votes and the nodes' own steps come, both confirm the same block.
 */
TEST (consensus, two_voters_settle)
{
	// Both nodes take their own steps apart: the ledger change, casting a vote and counting it
	nano::test::election_network network{ scenario{ .weights = { 60, 40 }, .gaps = { 0, 1 } } };

	// Every interleaving
	auto const result = network.explore ();
	ASSERT_TRUE (result.complete) << result.states;

	// The nodes agree, their final votes name one block and every end has both confirmed
	ASSERT_FALSE (result.disagreement.has_value ()) << network.narrate (result.disagreement.value ());
	ASSERT_FALSE (result.split.has_value ()) << network.narrate (result.split.value ());
	ASSERT_FALSE (result.dead_end.has_value ()) << network.narrate (result.dead_end.value ());
	ASSERT_GT (result.settled, size_t{ 0 });
}

/*
 * Three voters of 34, 33 and 33 and a single block at the root: without a fork every interleaving ends with all three confirmed.
 */
TEST (consensus, no_fork_settles)
{
	// The first node takes its own steps apart
	nano::test::election_network network{ scenario{ .weights = { 34, 33, 33 }, .forks = 1, .gaps = { 0 } } };

	// Every interleaving
	auto const result = network.explore ();
	ASSERT_TRUE (result.complete) << result.states;

	// Every end has all three confirmed
	ASSERT_FALSE (result.dead_end.has_value ()) << network.narrate (result.dead_end.value ());
	ASSERT_GT (result.settled, size_t{ 0 });
}

/*
 * The two voters of 60 and 40 and a node that only watches. The watcher sees the same votes in some order of its own and confirms the block the voters confirm, in every interleaving.
 */
TEST (consensus, observer_settles)
{
	nano::test::election_network network{ scenario{ .weights = { 60, 40 }, .observers = 1 } };

	// Every interleaving
	auto const result = network.explore ();
	ASSERT_TRUE (result.complete) << result.states;

	// The nodes agree and every end has all three confirmed
	ASSERT_FALSE (result.disagreement.has_value ()) << network.narrate (result.disagreement.value ());
	ASSERT_FALSE (result.dead_end.has_value ()) << network.narrate (result.dead_end.value ());
	ASSERT_GT (result.settled, size_t{ 0 });
}

/*
 * Three honest voters of 34, 33 and 33 and a fork, with the blocks reaching every node in any order.
 * In no interleaving do two nodes confirm different blocks.
 */
TEST (consensus, three_voters_agreement)
{
	nano::test::election_network network{ scenario{ .weights = { 34, 33, 33 } } };

	// Every interleaving
	auto const result = network.explore (/* limit */ 800'000);
	ASSERT_TRUE (result.complete) << result.states;

	// No two nodes confirmed different blocks
	ASSERT_FALSE (result.disagreement.has_value ()) << network.narrate (result.disagreement.value ());
	ASSERT_GT (result.settled, size_t{ 0 });
}

/*
 * The same three voters, the first holding block B and the others block A before each hears of the other block.
 * A final vote is irrevocable, so honest voters must never come to hold final votes for different blocks.
 */
TEST (consensus, three_voters_final_votes)
{
	nano::test::election_network network{ scenario{ .weights = { 34, 33, 33 }, .arrivals = { { block_b, block_a }, { block_a, block_b }, { block_a, block_b } } } };

	// Every interleaving
	auto const result = network.explore ();
	ASSERT_TRUE (result.complete) << result.states;

	// The final votes on record name one block
	ASSERT_FALSE (result.split.has_value ()) << network.narrate (result.split.value ());
}

/*
 * The same three voters and starting blocks. Everyone is honest and online, so every interleaving ends with all three confirmed.
 */
TEST (consensus, three_voters_settle)
{
	nano::test::election_network network{ scenario{ .weights = { 34, 33, 33 }, .arrivals = { { block_b, block_a }, { block_a, block_b }, { block_a, block_b } } } };

	// Every interleaving
	auto const result = network.explore ();
	ASSERT_TRUE (result.complete) << result.states;

	// No end leaves a node unable to confirm
	ASSERT_FALSE (result.dead_end.has_value ()) << result.stuck << " of " << (result.stuck + result.settled) << " ends are stuck, one of them:" << network.narrate (result.dead_end.value ());
}

/*
 * The same three voters, with every node restarting its election whenever the network is stuck, as an election that expires does.
 * A restart replays the cached votes, the ones for the node's own block first. Everyone is honest and online, so in the end all three confirm.
 */
TEST (consensus, three_voters_restart_settles)
{
	nano::test::election_network network{ scenario{ .weights = { 34, 33, 33 }, .arrivals = { { block_b, block_a }, { block_a, block_b }, { block_a, block_b } }, .restarts = 2 } };

	// As many interleavings as the limit allows
	auto const result = network.explore (/* limit */ 50'000);

	// No end leaves a node unable to confirm
	ASSERT_FALSE (result.dead_end.has_value ()) << result.stuck << " of " << (result.stuck + result.settled) << " ends are stuck, one of them:" << network.narrate (result.dead_end.value ());
}

/*
 * The same three voters and three forks, each node starting on a different one. All three confirm the same block in every interleaving.
 */
TEST (consensus, three_forks_settle)
{
	nano::test::election_network network{ scenario{ .weights = { 34, 33, 33 }, .forks = 3, .arrivals = { { 0, 1, 2 }, { 1, 2, 0 }, { 2, 0, 1 } } } };

	// Every interleaving
	auto const result = network.explore ();
	ASSERT_TRUE (result.complete) << result.states;

	// The nodes agree, their final votes name one block and every end has all three confirmed
	ASSERT_FALSE (result.disagreement.has_value ()) << network.narrate (result.disagreement.value ());
	ASSERT_FALSE (result.split.has_value ()) << network.narrate (result.split.value ());
	ASSERT_FALSE (result.dead_end.has_value ()) << network.narrate (result.dead_end.value ());
	ASSERT_GT (result.settled, size_t{ 0 });
}

/*
 * Four honest voters of 25 each, two starting on either block. A quorum takes three of them.
 * Among the first states of the exploration no two nodes confirm different blocks.
 */
TEST (consensus, four_voters_agreement)
{
	nano::test::election_network network{ scenario{ .weights = { 25, 25, 25, 25 }, .arrivals = { { block_a, block_b }, { block_a, block_b }, { block_b, block_a }, { block_b, block_a } } } };

	// As many interleavings as the limit allows
	auto const result = network.explore (/* limit */ 50'000);

	// No two nodes confirmed different blocks
	ASSERT_FALSE (result.disagreement.has_value ()) << network.narrate (result.disagreement.value ());
}

/*
 * The same four voters: honest voters never come to hold final votes for different blocks.
 */
TEST (consensus, four_voters_final_votes)
{
	nano::test::election_network network{ scenario{ .weights = { 25, 25, 25, 25 }, .arrivals = { { block_a, block_b }, { block_a, block_b }, { block_b, block_a }, { block_b, block_a } } } };

	// As many interleavings as the limit allows
	auto const result = network.explore (/* limit */ 50'000);

	// The final votes on record name one block
	ASSERT_FALSE (result.split.has_value ()) << network.narrate (result.split.value ());
}

/*
 * The same four voters: every interleaving ends with all four confirmed.
 */
TEST (consensus, four_voters_settle)
{
	nano::test::election_network network{ scenario{ .weights = { 25, 25, 25, 25 }, .arrivals = { { block_a, block_b }, { block_a, block_b }, { block_b, block_a }, { block_b, block_a } } } };

	// As many interleavings as the limit allows
	auto const result = network.explore (/* limit */ 50'000);

	// No end leaves a node unable to confirm
	ASSERT_FALSE (result.dead_end.has_value ()) << result.stuck << " of " << (result.stuck + result.settled) << " ends are stuck, one of them:" << network.narrate (result.dead_end.value ());
}

/*
 * One node watches a root where 67 of the weight cast final votes for block A and 33 for block B.
 * Final votes worth the quorum delta decide a block for good, so the node confirms A whichever vote it counts first.
 */
TEST (consensus, final_quorum_confirms)
{
	nano::test::election_network network{ scenario{
	.weights = { 67, 33 },
	.outside = 2,
	.menu = { { .voter = 0, .block = block_a, .final = true }, { .voter = 1, .block = block_b, .final = true } },
	.observers = 1,
	.arrivals = { { block_a, block_b } },
	} };

	// Both orders of the two votes
	auto const result = network.explore ();
	ASSERT_TRUE (result.complete) << result.states;

	// The node confirms in both
	ASSERT_FALSE (result.dead_end.has_value ()) << network.narrate (result.dead_end.value ());
	ASSERT_GT (result.settled, size_t{ 0 });
}

/*
 * The same root, with the node restarting its election once it is stuck, as an election that expires does.
 * The next election is handed the cached votes of its own block before those of the fork, and confirms as soon as the former are in.
 */
TEST (consensus, final_quorum_restart_confirms)
{
	nano::test::election_network network{ scenario{
	.weights = { 67, 33 },
	.outside = 2,
	.menu = { { .voter = 0, .block = block_a, .final = true }, { .voter = 1, .block = block_b, .final = true } },
	.observers = 1,
	.arrivals = { { block_a, block_b } },
	.restarts = 1,
	} };

	// Both orders of the two votes
	auto const result = network.explore ();
	ASSERT_TRUE (result.complete) << result.states;

	// The node confirms in both
	ASSERT_FALSE (result.dead_end.has_value ()) << network.narrate (result.dead_end.value ());
	ASSERT_GT (result.settled, size_t{ 0 });
}

/*
 * The same restart with the cached votes of the fork handed over first, an order the node's vote cache may as well replay them in.
 * Block A has the final votes it needs either way, so the node confirms it.
 */
TEST (consensus, final_quorum_restart_forks_first)
{
	nano::test::election_network network{ scenario{
	.weights = { 67, 33 },
	.outside = 2,
	.menu = { { .voter = 0, .block = block_a, .final = true }, { .voter = 1, .block = block_b, .final = true } },
	.observers = 1,
	.arrivals = { { block_a, block_b } },
	.restarts = 1,
	.forks_first = true,
	} };

	// Both orders of the two votes
	auto const result = network.explore ();
	ASSERT_TRUE (result.complete) << result.states;

	// The node confirms in both
	ASSERT_FALSE (result.dead_end.has_value ()) << network.narrate (result.dead_end.value ());
	ASSERT_GT (result.settled, size_t{ 0 });
}

/*
 * A voter of 10 decides a root where 74 of the weight cast final votes for block A and 16 are bound to block B by theirs.
 * With 16 against it A still leads by the quorum delta once the voter joins, so the node confirms A in every order.
 */
TEST (consensus, bound_weight_16_settles)
{
	nano::test::election_network network{ scenario{
	.weights = { 10, 74, 16 },
	.outside = 2,
	.menu = { { .voter = 1, .block = block_a, .final = true }, { .voter = 2, .block = block_b, .final = true } },
	.arrivals = { { block_a, block_b } },
	} };

	// Every interleaving
	auto const result = network.explore ();
	ASSERT_TRUE (result.complete) << result.states;

	// The node confirms in all of them
	ASSERT_FALSE (result.dead_end.has_value ()) << network.narrate (result.dead_end.value ());
	ASSERT_GT (result.settled, size_t{ 0 });
}

/*
 * The same root with 73 for block A and 17 bound to block B. A can still gather 83 of final votes where 67 are needed, so the node confirms A in every order.
 */
TEST (consensus, bound_weight_17_settles)
{
	nano::test::election_network network{ scenario{
	.weights = { 10, 73, 17 },
	.outside = 2,
	.menu = { { .voter = 1, .block = block_a, .final = true }, { .voter = 2, .block = block_b, .final = true } },
	.arrivals = { { block_a, block_b } },
	} };

	// Every interleaving
	auto const result = network.explore ();
	ASSERT_TRUE (result.complete) << result.states;

	// The node confirms in all of them
	ASSERT_FALSE (result.dead_end.has_value ()) << result.stuck << " of " << (result.stuck + result.settled) << " ends are stuck, one of them:" << network.narrate (result.dead_end.value ());
	ASSERT_GT (result.settled, size_t{ 0 });
}

/*
 * The same root with 65 for block A and 35 bound to block B, watched by a node. A block then moves 19 of the bound weight to the voter of A.
 * That leaves 16 against A, so the node confirms A once it has processed that block, whenever that is.
 */
TEST (consensus, bound_weight_moving_away_settles)
{
	nano::test::election_network network{ scenario{
	.weights = { 65, 35 },
	.outside = 2,
	.menu = { { .voter = 0, .block = block_a, .final = true }, { .voter = 1, .block = block_b, .final = true } },
	.observers = 1,
	.arrivals = { { block_a, block_b } },
	.views = 2,
	.weight = [] (size_t view, size_t voter, size_t) -> nano::uint128_t {
		bool const moved = view == 1;
		if (voter == 0)
		{
			return moved ? 84 : 65;
		}
		return moved ? 16 : 35;
	},
	} };

	// Every interleaving
	auto const result = network.explore ();
	ASSERT_TRUE (result.complete) << result.states;

	// The node confirms in all of them
	ASSERT_FALSE (result.dead_end.has_value ()) << network.narrate (result.dead_end.value ());
	ASSERT_GT (result.settled, size_t{ 0 });
}

/*
 * Two honest voters of 34 and 33 and a byzantine one of 33 that hands every node whichever of its votes suits it.
 * A third of the weight cannot make two honest nodes confirm different blocks.
 */
TEST (consensus, byzantine_33_agreement)
{
	nano::test::election_network network{ scenario{
	.weights = { 34, 33, 33 },
	.outside = 1,
	.menu = { { .voter = 2, .block = block_a, .final = false }, { .voter = 2, .block = block_b, .final = false }, { .voter = 2, .block = block_a, .final = true }, { .voter = 2, .block = block_b, .final = true } },
	} };

	// Every interleaving
	auto const result = network.explore (/* limit */ 500'000);
	ASSERT_TRUE (result.complete) << result.states;

	// No two nodes confirmed different blocks
	ASSERT_FALSE (result.disagreement.has_value ()) << network.narrate (result.disagreement.value ());
}

/*
 * With 34 the byzantine voter completes a quorum with either honest voter, which is the most any quorum of 67 can withstand.
 * The exploration finds the two honest nodes confirming different blocks, which also shows that it would find one below that weight.
 */
TEST (consensus, byzantine_34_disagreement)
{
	nano::test::election_network network{ scenario{
	.weights = { 33, 33, 34 },
	.outside = 1,
	.menu = { { .voter = 2, .block = block_a, .final = true }, { .voter = 2, .block = block_b, .final = true } },
	} };

	// Every interleaving
	auto const result = network.explore (/* limit */ 400'000);
	ASSERT_TRUE (result.complete) << result.states;

	// Two nodes confirmed different blocks
	ASSERT_TRUE (result.disagreement.has_value ());
}

/*
 * Two honest voters of 49 each, starting on different blocks, and a byzantine voter of 2.
 * So little weight must not bring the honest voters to hold final votes for different blocks.
 */
TEST (consensus, byzantine_2_final_votes)
{
	nano::test::election_network network{ scenario{
	.weights = { 49, 49, 2 },
	.outside = 1,
	.menu = { { .voter = 2, .block = block_a, .final = false }, { .voter = 2, .block = block_b, .final = false }, { .voter = 2, .block = block_a, .final = true }, { .voter = 2, .block = block_b, .final = true } },
	.arrivals = { { block_a, block_b }, { block_b, block_a } },
	} };

	// Every interleaving
	auto const result = network.explore (/* limit */ 400'000);
	ASSERT_TRUE (result.complete) << result.states;

	// The final votes on record name one block
	ASSERT_FALSE (result.split.has_value ()) << network.narrate (result.split.value ());
}

/*
 * Two honest voters of 40 each on the same block and a byzantine voter of 20, well below a third.
 * The honest voters hold a quorum between them, so every interleaving ends with both confirmed.
 */
TEST (consensus, byzantine_20_settles)
{
	nano::test::election_network network{ scenario{
	.weights = { 40, 40, 20 },
	.outside = 1,
	.menu = { { .voter = 2, .block = block_a, .final = true }, { .voter = 2, .block = block_b, .final = true } },
	.arrivals = { { block_a, block_b }, { block_a, block_b } },
	} };

	// Every interleaving
	auto const result = network.explore (/* limit */ 400'000);
	ASSERT_TRUE (result.complete) << result.states;

	// No end leaves a node unable to confirm
	ASSERT_FALSE (result.dead_end.has_value ()) << result.stuck << " of " << (result.stuck + result.settled) << " ends are stuck, one of them:" << network.narrate (result.dead_end.value ());
}

/*
 * The same voters with a single block at the root: without a fork the byzantine voter has nothing to vote for but that block, and both honest nodes confirm it.
 */
TEST (consensus, byzantine_20_no_fork_settles)
{
	nano::test::election_network network{ scenario{
	.weights = { 40, 40, 20 },
	.outside = 1,
	.menu = { { .voter = 2, .block = block_a, .final = false }, { .voter = 2, .block = block_a, .final = true } },
	.forks = 1,
	} };

	// Every interleaving
	auto const result = network.explore ();
	ASSERT_TRUE (result.complete) << result.states;

	// Every end has both confirmed
	ASSERT_FALSE (result.dead_end.has_value ()) << network.narrate (result.dead_end.value ());
	ASSERT_GT (result.settled, size_t{ 0 });
}

/*
 * Two honest voters of 50 each on a node without a trended online weight, where the quorum delta falls to 67% of the minimum online weight of 60.
 * Each voter exceeds that delta alone, which must not let them confirm different blocks before they hear of each other.
 */
TEST (consensus, low_delta_agreement)
{
	nano::test::election_network network{ scenario{ .weights = { 50, 50 }, .quorum_delta = 40 } };

	// Every interleaving
	auto const result = network.explore ();
	ASSERT_TRUE (result.complete) << result.states;

	// No two nodes confirmed different blocks
	ASSERT_FALSE (result.disagreement.has_value ()) << network.narrate (result.disagreement.value ());
}

/*
 * Two honest voters with 34 and 33 of their own, and an honest account whose block moves 33 from the first voter to the second.
 * A node that has processed that block weighs the voters 34 and 66, one that has not 67 and 33.
 * Nobody misbehaves, so the voters never come to hold final votes for different blocks.
 */
TEST (consensus, redelegation_final_votes)
{
	nano::test::election_network network{ scenario{
	.weights = { 67, 33 },
	.views = 2,
	.weight = [] (size_t view, size_t voter, size_t) -> nano::uint128_t {
		bool const moved = view == 1;
		if (voter == 0)
		{
			return moved ? 34 : 67;
		}
		return moved ? 66 : 33;
	},
	} };

	// Every interleaving
	auto const result = network.explore (/* limit */ 400'000);
	ASSERT_TRUE (result.complete) << result.states;

	// The final votes on record name one block
	ASSERT_FALSE (result.split.has_value ()) << network.narrate (result.split.value ());
}

/*
 * Two honest voters with 33 each of their own and an honest account whose block moves 34 from the first to the second: the views are 67 and 33 against 33 and 67.
 * Nobody misbehaves, so no two nodes confirm different blocks.
 */
TEST (consensus, redelegation_agreement)
{
	nano::test::election_network network{ scenario{
	.weights = { 67, 33 },
	.views = 2,
	.weight = [] (size_t view, size_t voter, size_t) -> nano::uint128_t {
		bool const moved = view == 1;
		if (voter == 0)
		{
			return moved ? 33 : 67;
		}
		return moved ? 67 : 33;
	},
	} };

	// Every interleaving
	auto const result = network.explore (/* limit */ 400'000);
	ASSERT_TRUE (result.complete) << result.states;

	// No two nodes confirmed different blocks
	ASSERT_FALSE (result.disagreement.has_value ()) << network.narrate (result.disagreement.value ());
}

/*
 * The forked account holds 20 itself: block A delegates it to the first voter and block B to the second, each of which has 40.
 * A node therefore weighs the voter its own ledger block names at 60. Both voters are honest, so every interleaving ends with both confirmed.
 */
TEST (consensus, weighted_fork_settles)
{
	nano::test::election_network network{ scenario{
	.weights = { 40, 40 },
	.weight = [] (size_t, size_t voter, size_t ledger) -> nano::uint128_t {
		bool const named = (voter == 0 && ledger == block_a) || (voter == 1 && ledger == block_b);
		return named ? 60 : 40;
	},
	} };

	// Every interleaving
	auto const result = network.explore (/* limit */ 400'000);
	ASSERT_TRUE (result.complete) << result.states;

	// No end leaves a node unable to confirm
	ASSERT_FALSE (result.dead_end.has_value ()) << result.stuck << " of " << (result.stuck + result.settled) << " ends are stuck, one of them:" << network.narrate (result.dead_end.value ());
}

/*
 * No fork: an account delegated to the first voter sends 34 of the weight, which belongs to no representative until the receiver accepts it, and the receiver waits for the send to confirm.
 * A node that holds the send weighs the voters 33 and 33. Everyone is honest and online, so the send confirms.
 */
TEST (consensus, weight_in_transit_settles)
{
	nano::test::election_network network{ scenario{
	.weights = { 67, 33 },
	.forks = 1,
	.weight = [] (size_t, size_t voter, size_t ledger) -> nano::uint128_t {
		bool const sent = ledger == block_a;
		return (voter == 0 && !sent) ? 67 : 33;
	},
	} };

	// Every interleaving
	auto const result = network.explore ();
	ASSERT_TRUE (result.complete) << result.states;

	// No end leaves a node unable to confirm
	ASSERT_FALSE (result.dead_end.has_value ()) << network.narrate (result.dead_end.value ());
}

/*
 * Three honest voters, the first of which takes its own steps apart: between its election asking for a vote and the vote being cast, and between a winner change and the ledger following it, anything may happen.
 * No two nodes confirm different blocks, and no election asks for the node's final vote for two blocks.
 */
TEST (consensus, separate_steps_agreement)
{
	nano::test::election_network network{ scenario{ .weights = { 34, 33, 33 }, .arrivals = { { block_b, block_a }, { block_a, block_b }, { block_a, block_b } }, .gaps = { 0 } } };

	// Every interleaving
	auto const result = network.explore (/* limit */ 450'000);
	ASSERT_TRUE (result.complete) << result.states;

	// The nodes agree and each asked for final votes for one block at most
	ASSERT_FALSE (result.disagreement.has_value ()) << network.narrate (result.disagreement.value ());
	ASSERT_FALSE (result.two_finals.has_value ()) << network.narrate (result.two_finals.value ());
}

/*
 * Three honest voters whose elections restart once the network is stuck. A node gives its final vote at a root once, to one block,
 * so the elections it runs there one after the other never ask for final votes for different blocks.
 */
TEST (consensus, restart_final_vote_requests)
{
	nano::test::election_network network{ scenario{ .weights = { 34, 33, 33 }, .arrivals = { { block_b, block_a }, { block_a, block_b }, { block_a, block_b } }, .restarts = 1 } };

	// As many interleavings as the limit allows
	auto const result = network.explore (/* limit */ 50'000);

	// Every node's elections asked for final votes for one block at most
	ASSERT_FALSE (result.two_finals.has_value ()) << network.narrate (result.two_finals.value ());
}

/*
 * Random walks through a larger network: seven honest voters of uneven weight, three forks, every node taking its own steps apart.
 * In no walk do two nodes confirm different blocks.
 */
TEST (consensus, random_walks_agreement)
{
	nano::test::election_network network{ scenario{ .weights = { 30, 20, 15, 12, 10, 8, 5 }, .forks = 3, .gaps = { 0, 1, 2, 3, 4, 5, 6 } } };

	// One walk per seed
	auto const result = network.walk (/* seeds */ 100);

	// No two nodes confirmed different blocks
	ASSERT_FALSE (result.disagreement.has_value ()) << network.narrate (result.disagreement.value ());
	ASSERT_GT (result.settled, size_t{ 0 });
}

/*
 * Random walks of four honest voters of 25 each, every node taking its own steps apart: every walk ends with all four confirmed.
 */
TEST (consensus, random_walks_settle)
{
	nano::test::election_network network{ scenario{ .weights = { 25, 25, 25, 25 }, .gaps = { 0, 1, 2, 3 } } };

	// One walk per seed
	auto const result = network.walk (/* seeds */ 500);
	ASSERT_TRUE (result.complete);

	// No walk left a node unable to confirm
	ASSERT_FALSE (result.dead_end.has_value ()) << result.stuck << " of " << result.states << " walks are stuck, one of them:" << network.narrate (result.dead_end.value ());
}

/*
 * Final votes can come to hold the quorum delta without another vote arriving, for one when the delta follows the online weight down.
 * An election in that position has everything it needs: it confirms on its next tick instead of waiting for a vote that may never come.
 */
TEST (consensus, tick_confirms_final_quorum)
{
	lone_election fixture;
	auto const rep1 = fixture.rep (40);
	auto const rep2 = fixture.rep (20);
	auto election = fixture.start (fixture.low);
	election.transition_active (epoch);

	// Two final votes that fall short of the delta
	ASSERT_EQ (nano::vote_code::vote, fixture.vote (election, rep1, nano::vote::timestamp_final, fixture.low, epoch).code);
	ASSERT_EQ (nano::vote_code::vote, fixture.vote (election, rep2, nano::vote::timestamp_final, fixture.low, epoch).code);
	fixture.tick (election, epoch);
	ASSERT_FALSE (election.confirmed ());

	// The delta drops to the weight of those votes, both representatives have voted and send nothing new
	fixture.quorum_delta = 60;

	// The next tick sees a winner with all the final votes it needs
	fixture.tick (election, epoch + 1s);
	ASSERT_TRUE (election.confirmed ());
}

/*
 * An election asks for the node's final vote once its winner leads by the quorum delta, and that vote is given for good.
 * So the election stands by the block it asked for: when that lead is lost and another block gains one, it does not ask for a final vote for that block too.
 */
TEST (consensus, final_vote_asked_for_one_block)
{
	lone_election fixture;
	auto const rep1 = fixture.rep (34);
	auto const rep2 = fixture.rep (33);
	auto const rep3 = fixture.rep (33);
	auto election = fixture.start (fixture.low);
	election.transition_active (epoch);
	ASSERT_EQ (nano::election_ballot::insert_outcome::inserted, election.publish (fixture.high, /* cached tally */ 0, epoch).outcome.value ());

	// Two representatives back the low block, which leads by the delta with nothing against it
	fixture.vote (election, rep1, first_timestamp, fixture.low, epoch);
	fixture.vote (election, rep2, first_timestamp, fixture.low, epoch);
	auto const quorum = fixture.tick (election, epoch);
	nano::vote_intent const asked{ fixture.low->qualified_root (), fixture.low->hash (), nano::vote_type::final };
	ASSERT_EQ (asked, quorum.effects.vote.value ());

	// The third one backs the fork and both others follow it there, they had cast no final vote
	auto const later = epoch + fixture.constants.vote_broadcast_interval;
	fixture.vote (election, rep3, first_timestamp, fixture.high, later);
	fixture.vote (election, rep1, second_timestamp, fixture.high, later);
	fixture.vote (election, rep2, second_timestamp, fixture.high, later);

	// The node's next vote is not a final vote for the fork
	auto const tick = fixture.tick (election, later);
	ASSERT_EQ (fixture.high->hash (), election.ballot ().winner ()->hash ());
	ASSERT_TRUE (tick.effects.vote.has_value ());
	bool const second_final = tick.effects.vote.value ().type == nano::vote_type::final && tick.effects.vote.value ().hash == fixture.high->hash ();
	ASSERT_FALSE (second_final);
}

/*
 * A node caches the votes it sees for a root without an election. When the election starts it gets the cached votes of its own block first, the ones of a fork after.
 * Two representatives voted for the low block and then moved to the high one, and the node cached both rounds.
 * The votes for the low block are superseded by votes the node already holds, so they do not make the election ask for the node's final vote for that block.
 */
TEST (consensus, cached_votes_stale_quorum)
{
	lone_election fixture;
	auto const rep1 = fixture.rep (34);
	auto const rep2 = fixture.rep (33);
	fixture.rep (33);
	auto election = fixture.start (fixture.low);
	ASSERT_EQ (nano::election_ballot::insert_outcome::inserted, election.publish (fixture.high, /* cached tally */ 0, epoch).outcome.value ());

	// The cached votes for the election's own block come first, enough to reach the delta with nothing against it
	auto const first = election.vote (rep1, first_timestamp, fixture.low->hash (), nano::vote_source::cache, nano::rep_tier::tier_3, epoch);
	auto const second = election.vote (rep2, first_timestamp, fixture.low->hash (), nano::vote_source::cache, nano::rep_tier::tier_3, epoch);
	ASSERT_EQ (nano::vote_code::vote, first.code);
	ASSERT_EQ (nano::vote_code::vote, second.code);

	// The newer cached votes of the same representatives follow before the election is ticked
	election.vote (rep1, second_timestamp, fixture.high->hash (), nano::vote_source::cache, nano::rep_tier::tier_3, epoch);
	election.vote (rep2, second_timestamp, fixture.high->hash (), nano::vote_source::cache, nano::rep_tier::tier_3, epoch);

	// The tick tallies what the representatives vote for now: the winner moves and no final vote is asked for the block both had left
	auto const tick = fixture.tick (election, epoch);
	ASSERT_EQ (fixture.high->hash (), election.ballot ().winner ()->hash ());
	bool const stale_final = tick.effects.vote.has_value () && tick.effects.vote.value ().type == nano::vote_type::final && tick.effects.vote.value ().hash == fixture.low->hash ();
	ASSERT_FALSE (stale_final);
}

/*
 * A representative sends its vote once per vote broadcast interval, and the ballot takes a non-final vote of a low tier only once that same time has passed since the last one it took.
 * A vote that travels a little faster than the one before it therefore arrives inside the cooldown.
 * When that vote names another block the representative has moved, and the election counts it instead of weighing the representative for the block it left.
 */
TEST (consensus, vote_change_within_cooldown)
{
	lone_election fixture;
	fixture.quorum_delta = 1000;
	auto const rep = fixture.rep (10);
	auto election = fixture.start (fixture.low);
	ASSERT_EQ (nano::election_ballot::insert_outcome::inserted, election.publish (fixture.high, /* cached tally */ 0, epoch).outcome.value ());
	auto const interval = fixture.constants.vote_broadcast_interval;
	ASSERT_EQ (interval, std::chrono::milliseconds{ fixture.constants.vote_cooldown });

	// The first vote takes 200 ms to arrive
	ASSERT_EQ (nano::vote_code::vote, election.vote (rep, first_timestamp, fixture.low->hash (), nano::vote_source::live, nano::rep_tier::tier_1, epoch + 200ms).code);

	// The next one is sent an interval later for the fork and takes 100 ms
	auto const moved = election.vote (rep, second_timestamp, fixture.high->hash (), nano::vote_source::live, nano::rep_tier::tier_1, epoch + interval + 100ms);
	ASSERT_EQ (nano::vote_code::vote, moved.code);
	ASSERT_EQ (fixture.high->hash (), election.ballot ().find_vote (rep).value ().hash);
}

/*
 * An election that starts records the cached votes as if they had arrived that moment.
 * A live vote of one of those representatives that follows is newer than the cached one however close behind it comes, so it is counted.
 */
TEST (consensus, vote_change_after_cache_replay)
{
	lone_election fixture;
	fixture.quorum_delta = 1000;
	auto const rep = fixture.rep (10);
	auto election = fixture.start (fixture.low);
	ASSERT_EQ (nano::election_ballot::insert_outcome::inserted, election.publish (fixture.high, /* cached tally */ 0, epoch).outcome.value ());

	// A vote the representative cast long ago is replayed from the cache
	ASSERT_EQ (nano::vote_code::vote, election.vote (rep, first_timestamp, fixture.low->hash (), nano::vote_source::cache, nano::rep_tier::tier_3, epoch).code);

	// Its current vote, for the fork, arrives 100 ms later
	auto const moved = election.vote (rep, second_timestamp, fixture.high->hash (), nano::vote_source::live, nano::rep_tier::tier_3, epoch + 100ms);
	ASSERT_EQ (nano::vote_code::vote, moved.code);
	ASSERT_EQ (fixture.high->hash (), election.ballot ().find_vote (rep).value ().hash);
}

/*
 * Weight that was offline comes back: its vote counts for the block and raises the quorum delta with the online weight in the same moment.
 * 55 have final votes for the low block, 30 are bound to the high one by theirs, and 15 return with a final vote for the low block, which then has 70 where 67 are needed.
 * The election confirms the low block whichever order the three votes arrive in.
 */
TEST (consensus, returning_weight_any_order)
{
	lone_election fixture;
	auto const rest = fixture.rep (55);
	auto const bound = fixture.rep (30);
	auto const away = fixture.rep (15);
	std::vector<nano::account> const reps{ rest, bound, away };

	std::vector<size_t> order{ 0, 1, 2 };
	do
	{
		SCOPED_TRACE (testing::PrintToString (order));

		// Without the returning weight the delta is 67% of 85
		fixture.quorum_delta = 56;
		auto election = fixture.start (fixture.low);
		ASSERT_EQ (nano::election_ballot::insert_outcome::inserted, election.publish (fixture.high, /* cached tally */ 0, epoch).outcome.value ());

		for (auto const index : order)
		{
			// The returning representative counts as online from its vote on
			if (reps[index] == away)
			{
				fixture.quorum_delta = 67;
			}
			auto const block = reps[index] == bound ? fixture.high : fixture.low;
			fixture.vote (election, reps[index], nano::vote::timestamp_final, block, epoch);

			// Each vote is tallied before the next one arrives
			fixture.tick (election, epoch);
		}

		// 70 of final votes for the low block
		ASSERT_EQ (nano::uint128_t{ 70 }, election.ballot ().weights ().find (fixture.low->hash ())->second.final_weight);
		ASSERT_TRUE (election.confirmed ());
	} while (std::next_permutation (order.begin (), order.end ()));
}
