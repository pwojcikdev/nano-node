#pragma once

#include <nano/lib/numbers.hpp>
#include <nano/secure/fwd.hpp>
#include <nano/secure/rep_weights.hpp>

#include <boost/unordered/unordered_flat_set.hpp>

#include <span>

namespace nano
{
/**
 * The representatives a tally counts and the quorum it measures them against, all derived from one copy of the weight of every representative.
 * The copy comes first: the online weight is what the online representatives weigh in it, the quorum is a share of that weight or of the trended weight if that is larger, and a vote weighs what its representative weighs in it.
 * One electorate serves every election tallied in a round.
 */
struct electorate_snapshot final
{
	nano::rep_weight_map weights; // Weight of every representative, one copy of the ledger's table
	boost::unordered_flat_set<nano::account> online; // Representatives that count as online, the ones the online weight is made of
	nano::uint128_t online_weight{ 0 }; // What the online representatives weigh together in the copy above
	nano::uint128_t trended{ 0 }; // Trended online weight, the quorum derives from it while the online weight is smaller
	nano::uint128_t delta{ 0 }; // Vote weight a block needs for quorum

	// Derives the online weight and the quorum from the given copy of all weights; `minimum` is the least weight the quorum may derive from
	static nano::electorate_snapshot make (nano::rep_weight_map weights, std::span<nano::account const> online, nano::uint128_t const & trended, nano::uint128_t const & minimum, nano::election_constants const &);

	// Whether the representative is part of the electorate, which only an online one is
	bool contains (nano::account const &) const;
	// Whether a vote of the representative can be weighed against the quorum: it is part of the electorate, or it has no weight that the quorum would have left out
	bool covers (nano::account const &) const;
	// Weight of the representative in the copy, zero if it has none
	nano::uint128_t weight (nano::account const &) const;
};
}
