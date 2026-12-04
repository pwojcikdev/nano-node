#include <nano/test_common/election_network.hpp>
#include <nano/test_common/testutil.hpp>

#include <gtest/gtest.h>

#include <iostream>
#include <vector>

namespace
{
using scenario = nano::test::election_scenario;

// Blocks of a contested root by letter, in ascending hash order
size_t constexpr block_a{ 0 };
size_t constexpr block_b{ 1 };

// Three voters of 34, 33 and 33: the first holds block B, the others block A, and each hears of the other block right after
std::vector<std::vector<size_t>> const three_split{ { block_b, block_a }, { block_a, block_b }, { block_a, block_b } };

// Prints how an exploration went: the states it visited and how the ends among them ended
void report (std::string const & name, nano::test::election_network::findings const & result)
{
	std::cout << name << ": " << result.states << " states, " << (result.complete ? "all of them" : "cut off") << ", ends: " << result.settled << " settled, " << result.stuck << " stuck, " << result.truncated << " out of votes" << std::endl;
}
}

/*
 * Three honest voters of 34, 33 and 33 and a fork, with votes reaching a node at one instant unless a tick passes in between.
 * The ballot's cooldown then drops votes that change block, which no two nodes may answer by confirming different blocks.
 */
TEST (consensus, three_voters_throttled_agreement)
{
	nano::test::election_network network{ scenario{ .weights = { 34, 33, 33 }, .arrivals = three_split, .throttle = true } };

	// Every interleaving
	auto const result = network.explore (/* limit */ 2'000'000);
	report ("throttled", result);
	ASSERT_TRUE (result.complete);

	// No two nodes confirmed different blocks
	ASSERT_FALSE (result.disagreement.has_value ()) << network.narrate (result.disagreement.value ());
}

/*
 * The same voters, every node taking its own steps apart: the ledger change after a winner change, casting a vote the election asked for, counting its own vote.
 * Whatever happens in between, no two nodes confirm different blocks.
 */
TEST (consensus, three_voters_separate_steps_agreement)
{
	nano::test::election_network network{ scenario{ .weights = { 34, 33, 33 }, .arrivals = three_split, .gaps = { 0, 1, 2 } } };

	// As many interleavings as the limit allows
	auto const result = network.explore (/* limit */ 4'000'000);
	report ("separate steps", result);

	// No two nodes confirmed different blocks
	ASSERT_FALSE (result.disagreement.has_value ()) << network.narrate (result.disagreement.value ());
}

/*
 * The same voters, with an election ending undecided and starting again at any moment, twice in all.
 * The election that follows is built from the vote cache and the fork cache; no two nodes confirm different blocks.
 */
TEST (consensus, three_voters_expiry_agreement)
{
	nano::test::election_network network{ scenario{ .weights = { 34, 33, 33 }, .arrivals = three_split, .expiries = 2 } };

	// As many interleavings as the limit allows
	auto const result = network.explore (/* limit */ 4'000'000);
	report ("expiry", result);

	// No two nodes confirmed different blocks
	ASSERT_FALSE (result.disagreement.has_value ()) << network.narrate (result.disagreement.value ());
}

/*
 * The same voters, each restarting its election twice once the network is stuck. No two nodes confirm different blocks.
 */
TEST (consensus, three_voters_restart_agreement)
{
	nano::test::election_network network{ scenario{ .weights = { 34, 33, 33 }, .arrivals = three_split, .restarts = 2 } };

	// As many interleavings as the limit allows
	auto const result = network.explore (/* limit */ 4'000'000);
	report ("restart", result);

	// No two nodes confirmed different blocks
	ASSERT_FALSE (result.disagreement.has_value ()) << network.narrate (result.disagreement.value ());
}

/*
 * Four honest voters of 25 each, the blocks reaching every node in any order. No two nodes confirm different blocks.
 */
TEST (consensus, four_voters_agreement)
{
	nano::test::election_network network{ scenario{ .weights = { 25, 25, 25, 25 } } };

	// As many interleavings as the limit allows
	auto const result = network.explore (/* limit */ 6'000'000);
	report ("four voters", result);

	// No two nodes confirmed different blocks
	ASSERT_FALSE (result.disagreement.has_value ()) << network.narrate (result.disagreement.value ());
}

/*
 * Two honest voters of 34 and 33 and a byzantine one of 33, every honest node taking its own steps apart and restarting its election once stuck.
 * A third of the weight cannot make the two honest nodes confirm different blocks.
 */
TEST (consensus, byzantine_33_separate_steps_agreement)
{
	nano::test::election_network network{ scenario{
	.weights = { 34, 33, 33 },
	.outside = 1,
	.menu = { { .voter = 2, .block = block_a, .final = false }, { .voter = 2, .block = block_b, .final = false }, { .voter = 2, .block = block_a, .final = true }, { .voter = 2, .block = block_b, .final = true } },
	.restarts = 1,
	.gaps = { 0, 1 },
	} };

	// As many interleavings as the limit allows
	auto const result = network.explore (/* limit */ 4'000'000);
	report ("byzantine 33", result);

	// No two nodes confirmed different blocks
	ASSERT_FALSE (result.disagreement.has_value ()) << network.narrate (result.disagreement.value ());
}

/*
 * Random walks over networks of several weight profiles, every node taking its own steps apart and restarting its election once stuck.
 * In no walk do two nodes confirm different blocks; the share of walks that end stuck is printed per profile.
 */
TEST (consensus, random_walks_agreement)
{
	struct profile
	{
		std::string name;
		std::vector<nano::uint128_t> weights;
		size_t forks;
		uint64_t seeds;
	};
	std::vector<profile> const profiles{
		{ "three equal", { 34, 33, 33 }, 2, 2000 },
		{ "four equal", { 25, 25, 25, 25 }, 2, 2000 },
		{ "six equal", { 17, 17, 17, 17, 16, 16 }, 2, 1000 },
		{ "two large", { 34, 33, 9, 8, 8, 8 }, 2, 1000 },
		{ "skewed", { 30, 20, 15, 12, 10, 8, 5 }, 3, 300 },
		{ "one heavy", { 55, 15, 15, 15 }, 3, 1000 },
	};

	for (auto const & profile : profiles)
	{
		SCOPED_TRACE (profile.name);
		std::vector<size_t> everyone;
		for (size_t node = 0; node < profile.weights.size (); ++node)
		{
			everyone.push_back (node);
		}
		nano::test::election_network network{ scenario{ .weights = profile.weights, .forks = profile.forks, .restarts = 2, .gaps = everyone } };

		// One walk per seed
		auto const result = network.walk (profile.seeds);
		std::cout << profile.name << ": " << result.states << " walks, " << result.settled << " settled, " << result.stuck << " stuck, " << result.truncated << " out of votes" << std::endl;

		// No two nodes confirmed different blocks
		ASSERT_FALSE (result.disagreement.has_value ()) << network.narrate (result.disagreement.value ());
	}
}
