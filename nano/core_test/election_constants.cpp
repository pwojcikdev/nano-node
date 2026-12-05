#include <nano/lib/numbers.hpp>
#include <nano/lib/ratios.hpp>
#include <nano/secure/network_params.hpp>

#include <gtest/gtest.h>

#include <limits>
#include <vector>

namespace
{
// The quorum of a weight that is online with neither a trended weight nor a minimum above it, which is the share of that weight
nano::uint128_t share (nano::election_constants const & constants, nano::uint128_t const & online)
{
	nano::uint128_t const trended{ 0 };
	nano::uint128_t const minimum{ 0 };
	return constants.quorum_delta (online, trended, minimum);
}
}

/*
 * The quorum is the quorum percent of the weight votes are measured against, 67 on every network.
 */
TEST (election_constants, quorum_delta_share)
{
	nano::election_constants const constants;
	ASSERT_EQ (67, constants.quorum_percent);

	ASSERT_EQ (0, share (constants, 0));
	ASSERT_EQ (67, share (constants, 100));
	ASSERT_EQ (670, share (constants, 1000));
	ASSERT_EQ (67 * nano::nano_ratio, share (constants, 100 * nano::nano_ratio));
}

/*
 * Votes are measured against the largest of the online weight, the trended weight and the configured minimum, whichever of the three that is.
 * A node that sees little weight online therefore does not confirm on that weight alone.
 */
TEST (election_constants, quorum_delta_takes_largest)
{
	nano::election_constants const constants;

	// The online weight is the largest
	{
		nano::uint128_t const online{ 300 };
		nano::uint128_t const trended{ 200 };
		nano::uint128_t const minimum{ 100 };
		ASSERT_EQ (201, constants.quorum_delta (online, trended, minimum));
	}

	// The trended weight is the largest
	{
		nano::uint128_t const online{ 100 };
		nano::uint128_t const trended{ 300 };
		nano::uint128_t const minimum{ 200 };
		ASSERT_EQ (201, constants.quorum_delta (online, trended, minimum));
	}

	// The minimum is the largest
	{
		nano::uint128_t const online{ 200 };
		nano::uint128_t const trended{ 100 };
		nano::uint128_t const minimum{ 300 };
		ASSERT_EQ (201, constants.quorum_delta (online, trended, minimum));
	}

	// Two of them tie for the largest
	{
		nano::uint128_t const online{ 300 };
		nano::uint128_t const trended{ 300 };
		nano::uint128_t const minimum{ 100 };
		ASSERT_EQ (201, constants.quorum_delta (online, trended, minimum));
	}
}

/*
 * Only the largest of the three weights counts: the other two change nothing, whatever they are, and it does not matter which of the three is which.
 */
TEST (election_constants, quorum_delta_ignores_smaller_weights)
{
	nano::election_constants const constants;
	nano::uint128_t const largest{ 1000 * nano::nano_ratio };
	auto const expected = share (constants, largest);

	// Every pair of smaller weights next to the largest one, in each of the three places
	std::vector<nano::uint128_t> const smaller{ 0, 1, nano::nano_ratio, largest - 1, largest };
	for (auto const & first : smaller)
	{
		for (auto const & second : smaller)
		{
			ASSERT_EQ (expected, constants.quorum_delta (largest, first, second));
			ASSERT_EQ (expected, constants.quorum_delta (first, largest, second));
			ASSERT_EQ (expected, constants.quorum_delta (first, second, largest));
		}
	}
}

/*
 * The quorum never falls below the share of the configured minimum, however little weight is online or has trended.
 */
TEST (election_constants, quorum_delta_never_below_minimum)
{
	nano::election_constants const constants;
	nano::uint128_t const minimum{ 60000 * nano::Knano_ratio };
	auto const floor = share (constants, minimum);

	// Nothing online and nothing trended: the quorum is the share of the minimum
	nano::uint128_t const nothing{ 0 };
	ASSERT_EQ (floor, constants.quorum_delta (nothing, nothing, minimum));

	// Less than the minimum online or trended changes nothing
	for (auto const & weight : std::vector<nano::uint128_t>{ 1, nano::nano_ratio, minimum - 1, minimum })
	{
		ASSERT_EQ (floor, constants.quorum_delta (weight, nothing, minimum));
		ASSERT_EQ (floor, constants.quorum_delta (nothing, weight, minimum));
		ASSERT_EQ (floor, constants.quorum_delta (weight, weight, minimum));
	}

	// More than the minimum raises it
	ASSERT_GT (constants.quorum_delta (minimum + nano::nano_ratio, nothing, minimum), floor);
	ASSERT_GT (constants.quorum_delta (nothing, minimum + nano::nano_ratio, minimum), floor);
}

/*
 * Without any weight online, trended or configured there is no quorum to speak of, the delta is zero.
 */
TEST (election_constants, quorum_delta_no_weight)
{
	nano::election_constants const constants;
	nano::uint128_t const nothing{ 0 };
	ASSERT_EQ (0, constants.quorum_delta (nothing, nothing, nothing));
}

/*
 * A share that is not a whole number of raw is rounded down.
 */
TEST (election_constants, quorum_delta_rounds_down)
{
	nano::election_constants const constants;

	// 0.67, 1.34, 2.01 and 46.9
	ASSERT_EQ (0, share (constants, 1));
	ASSERT_EQ (1, share (constants, 2));
	ASSERT_EQ (2, share (constants, 3));
	ASSERT_EQ (46, share (constants, 70));

	// 99.83 and 100.5, either side of a whole number
	ASSERT_EQ (99, share (constants, 149));
	ASSERT_EQ (100, share (constants, 150));
}

/*
 * The share is exact up to the largest weight there is: multiplying a weight by the percent takes more room than a weight has, and dividing it first would lose up to 99 raw times the percent.
 * A weight of 100 q + r has a share of 67 q plus the share of r, which is worked out here without leaving the room of a weight.
 */
TEST (election_constants, quorum_delta_exact_at_largest_weights)
{
	nano::election_constants const constants;
	auto const largest = std::numeric_limits<nano::uint128_t>::max ();

	for (auto const & weight : std::vector<nano::uint128_t>{ largest, largest - 1, largest - 99, largest / 2, largest / 3 })
	{
		auto const whole = weight / 100;
		auto const rest = weight % 100;
		ASSERT_EQ (whole * 67 + (rest * 67) / 100, share (constants, weight));
	}

	// All three at the largest weight are still one weight
	ASSERT_EQ (share (constants, largest), constants.quorum_delta (largest, largest, largest));
}

/*
 * More weight never needs less for a quorum, and a quorum never asks for more than the weight it is measured against.
 */
TEST (election_constants, quorum_delta_grows_with_weight)
{
	nano::election_constants const constants;
	std::vector<nano::uint128_t> const weights{ 0, 1, 2, 99, 100, 101, nano::nano_ratio, 60000 * nano::Knano_ratio, nano::dev::constants.genesis_amount };

	nano::uint128_t previous{ 0 };
	for (auto const & weight : weights)
	{
		auto const delta = share (constants, weight);
		ASSERT_GE (delta, previous);
		ASSERT_LE (delta, weight);
		previous = delta;
	}
}

/*
 * What the percent is for: two parts of a weight that share no representative cannot both reach the quorum of that weight, so two blocks of one root cannot both be confirmed by it.
 * That takes a quorum above half of the weight, which the rounding only fails to give below 5 raw.
 */
TEST (election_constants, quorum_delta_exceeds_half)
{
	nano::election_constants const constants;

	for (auto const & weight : std::vector<nano::uint128_t>{ 5, 100, nano::nano_ratio, 60000 * nano::Knano_ratio, nano::dev::constants.genesis_amount })
	{
		auto const delta = share (constants, weight);
		ASSERT_GT (delta, weight - delta);
	}
}

/*
 * The share follows the percent of the constants it is asked of.
 */
TEST (election_constants, quorum_delta_follows_percent)
{
	ASSERT_EQ (0, share (nano::election_constants{ .quorum_percent = 0 }, 1000));
	ASSERT_EQ (500, share (nano::election_constants{ .quorum_percent = 50 }, 1000));
	ASSERT_EQ (1000, share (nano::election_constants{ .quorum_percent = 100 }, 1000));

	// All of the largest weight still fits a weight
	auto const largest = std::numeric_limits<nano::uint128_t>::max ();
	ASSERT_EQ (largest, share (nano::election_constants{ .quorum_percent = 100 }, largest));
}

/*
 * A quorum of more than all the weight could never be met, and its share of a large weight would not fit a weight.
 */
TEST (election_constants_DeathTest, quorum_delta_percent_above_100)
{
	nano::election_constants const constants{ .quorum_percent = 101 };
	ASSERT_DEATH_IF_SUPPORTED ((void)share (constants, 1000), "quorum percent above 100");
}
