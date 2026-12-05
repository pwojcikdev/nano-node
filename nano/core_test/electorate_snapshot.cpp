#include <nano/lib/numbers.hpp>
#include <nano/secure/electorate_snapshot.hpp>

#include <gtest/gtest.h>

#include <limits>
#include <vector>

namespace
{
unsigned constexpr quorum_percent{ 67 };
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

	auto const electorate = nano::electorate_snapshot::make (weights, online, 0, 0, quorum_percent);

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
 * The quorum derives from the largest of the online weight, the trended weight and the minimum, so a node that sees few representatives online does not confirm on their weight alone.
 */
TEST (electorate_snapshot, make_quorum_floors)
{
	nano::account const representative{ 1 };
	nano::rep_weight_map const weights{ { representative, 70 } };
	std::vector<nano::account> const online{ representative };

	// The online weight is the largest
	auto const by_online = nano::electorate_snapshot::make (weights, online, 50, 10, quorum_percent);
	ASSERT_EQ (70, by_online.online_weight);
	ASSERT_EQ (50, by_online.trended);
	ASSERT_EQ (46, by_online.delta);

	// The trended weight is the largest
	auto const by_trended = nano::electorate_snapshot::make (weights, online, 100, 10, quorum_percent);
	ASSERT_EQ (70, by_trended.online_weight);
	ASSERT_EQ (100, by_trended.trended);
	ASSERT_EQ (67, by_trended.delta);

	// The minimum is the largest
	auto const by_minimum = nano::electorate_snapshot::make (weights, online, 100, 200, quorum_percent);
	ASSERT_EQ (134, by_minimum.delta);
}

/*
 * A representative named twice is one member of the electorate and its weight counts once.
 */
TEST (electorate_snapshot, make_online_counted_once)
{
	nano::account const representative{ 1 };
	nano::rep_weight_map const weights{ { representative, 100 } };
	std::vector<nano::account> const online{ representative, representative };

	auto const electorate = nano::electorate_snapshot::make (weights, online, 0, 0, quorum_percent);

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

	auto const electorate = nano::electorate_snapshot::make (weights, online, 0, 0, quorum_percent);

	ASSERT_TRUE (electorate.contains (weightless));
	ASSERT_EQ (0, electorate.weight (weightless));
	ASSERT_EQ (100, electorate.online_weight);
}

/*
 * The share is taken with more room than a weight has, so the largest possible weight does not wrap around on the way.
 */
TEST (electorate_snapshot, make_largest_weight)
{
	nano::account const representative{ 1 };
	auto const largest = std::numeric_limits<nano::uint128_t>::max ();
	nano::rep_weight_map const weights{ { representative, largest } };
	std::vector<nano::account> const online{ representative };

	auto const electorate = nano::electorate_snapshot::make (weights, online, 0, 0, quorum_percent);

	// A weight this large divided first loses at most 99 to the rounding, which the multiplication cannot make up for
	ASSERT_EQ (largest, electorate.online_weight);
	ASSERT_GE (electorate.delta, largest / 100 * quorum_percent);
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

	auto const electorate = nano::electorate_snapshot::make (weights, online, 0, 0, quorum_percent);

	ASSERT_TRUE (electorate.covers (online_weighted));
	ASSERT_TRUE (electorate.covers (online_weightless));
	ASSERT_FALSE (electorate.covers (offline_weighted));
	ASSERT_TRUE (electorate.covers (offline_weightless));
}
