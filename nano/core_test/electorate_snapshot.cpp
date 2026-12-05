#include <nano/lib/numbers.hpp>
#include <nano/secure/electorate_snapshot.hpp>
#include <nano/secure/network_params.hpp>

#include <gtest/gtest.h>

#include <limits>
#include <vector>

namespace
{
// A quorum of 67 percent, whatever the constants of a network say
nano::election_constants const constants{ .quorum_percent = 67 };

// Neither a trended weight nor a minimum, so the quorum derives from the online weight
nano::uint128_t const no_trend{ 0 };
nano::uint128_t const no_minimum{ 0 };
}

/*
 * The electorate keeps the whole copy of the weights it is given and works the rest out from it:
 * the online weight is what the online representatives weigh in that copy, and the quorum is a share of it.
 */
TEST (electorate_snapshot, make_derives_from_copy)
{
	nano::account const first{ 1 };
	nano::account const second{ 2 };
	nano::account const offline{ 3 };
	nano::rep_weight_map const weights{ { first, 40 }, { second, 30 }, { offline, 20 } };
	std::vector<nano::account> const online{ first, second };

	auto const electorate = nano::electorate_snapshot::make (weights, online, no_trend, no_minimum, constants);

	// Every weight is kept, online or not
	ASSERT_EQ (3, electorate.weights.size ());
	ASSERT_EQ (40, electorate.weight (first));
	ASSERT_EQ (30, electorate.weight (second));
	ASSERT_EQ (20, electorate.weight (offline));

	// The online representatives are the electorate and weigh 70 together, 67 percent of that rounds down to 46
	ASSERT_EQ (2, electorate.online.size ());
	ASSERT_TRUE (electorate.contains (first));
	ASSERT_TRUE (electorate.contains (second));
	ASSERT_FALSE (electorate.contains (offline));
	ASSERT_EQ (70, electorate.online_weight);
	ASSERT_EQ (46, electorate.delta);
}

/*
 * The quorum of an electorate is the one the constants give for its online weight, the trended weight and the minimum it was made with, whichever of the three is the largest.
 */
TEST (electorate_snapshot, make_quorum_floors)
{
	nano::account const representative{ 1 };
	nano::rep_weight_map const weights{ { representative, 70 } };
	std::vector<nano::account> const online{ representative };

	// The online weight is the largest
	{
		nano::uint128_t const trended{ 50 };
		nano::uint128_t const minimum{ 10 };
		auto const electorate = nano::electorate_snapshot::make (weights, online, trended, minimum, constants);
		ASSERT_EQ (70, electorate.online_weight);
		ASSERT_EQ (50, electorate.trended);
		ASSERT_EQ (46, electorate.delta);
	}

	// The trended weight is the largest
	{
		nano::uint128_t const trended{ 100 };
		nano::uint128_t const minimum{ 10 };
		auto const electorate = nano::electorate_snapshot::make (weights, online, trended, minimum, constants);
		ASSERT_EQ (70, electorate.online_weight);
		ASSERT_EQ (100, electorate.trended);
		ASSERT_EQ (67, electorate.delta);
	}

	// The minimum is the largest
	{
		nano::uint128_t const trended{ 100 };
		nano::uint128_t const minimum{ 200 };
		auto const electorate = nano::electorate_snapshot::make (weights, online, trended, minimum, constants);
		ASSERT_EQ (134, electorate.delta);
	}
}

/*
 * A representative named twice is one member of the electorate and its weight counts once.
 */
TEST (electorate_snapshot, make_online_counted_once)
{
	nano::account const representative{ 1 };
	nano::rep_weight_map const weights{ { representative, 100 } };
	std::vector<nano::account> const online{ representative, representative };

	auto const electorate = nano::electorate_snapshot::make (weights, online, no_trend, no_minimum, constants);

	ASSERT_EQ (1, electorate.online.size ());
	ASSERT_EQ (100, electorate.online_weight);
	ASSERT_EQ (67, electorate.delta);
}

/*
 * An online representative without an entry in the copy is part of the electorate and weighs nothing: its weight moved away or dropped out of the table since it was seen.
 */
TEST (electorate_snapshot, make_online_without_weight)
{
	nano::account const weighted{ 1 };
	nano::account const weightless{ 2 };
	nano::rep_weight_map const weights{ { weighted, 100 } };
	std::vector<nano::account> const online{ weighted, weightless };

	auto const electorate = nano::electorate_snapshot::make (weights, online, no_trend, no_minimum, constants);

	ASSERT_TRUE (electorate.contains (weightless));
	ASSERT_EQ (0, electorate.weight (weightless));
	ASSERT_EQ (100, electorate.online_weight);
}

/*
 * The online weight and the quorum hold up at the largest weight there is.
 */
TEST (electorate_snapshot, make_largest_weight)
{
	nano::account const representative{ 1 };
	auto const largest = std::numeric_limits<nano::uint128_t>::max ();
	nano::rep_weight_map const weights{ { representative, largest } };
	std::vector<nano::account> const online{ representative };

	auto const electorate = nano::electorate_snapshot::make (weights, online, no_trend, no_minimum, constants);

	// The whole weight counts as online and the quorum is the share of it
	ASSERT_EQ (largest, electorate.online_weight);
	ASSERT_EQ (constants.quorum_delta (largest, no_trend, no_minimum), electorate.delta);
	ASSERT_LT (electorate.delta, largest);
}

/*
 * A vote can be weighed against the quorum if its representative is part of the electorate, whose weight the quorum was derived from, or has no weight at all.
 * A representative with weight outside the electorate is the one case that cannot: the quorum left that weight out.
 */
TEST (electorate_snapshot, covers)
{
	nano::account const online_weighted{ 1 };
	nano::account const online_weightless{ 2 };
	nano::account const offline_weighted{ 3 };
	nano::account const offline_weightless{ 4 };
	nano::rep_weight_map const weights{ { online_weighted, 60 }, { offline_weighted, 40 } };
	std::vector<nano::account> const online{ online_weighted, online_weightless };

	auto const electorate = nano::electorate_snapshot::make (weights, online, no_trend, no_minimum, constants);

	ASSERT_TRUE (electorate.covers (online_weighted));
	ASSERT_TRUE (electorate.covers (online_weightless));
	ASSERT_FALSE (electorate.covers (offline_weighted));
	ASSERT_TRUE (electorate.covers (offline_weightless));
}
