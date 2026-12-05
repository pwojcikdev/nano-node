#include <nano/secure/electorate_snapshot.hpp>
#include <nano/secure/network_params.hpp>

nano::electorate_snapshot nano::electorate_snapshot::make (nano::rep_weight_map weights, std::span<nano::account const> online, nano::uint128_t const & trended, nano::uint128_t const & minimum, nano::election_constants const & constants)
{
	nano::electorate_snapshot result{ .weights = std::move (weights), .trended = trended };

	// Every online representative is weighed in the one copy, so a weight that moved between two of them is counted once
	for (auto const & representative : online)
	{
		if (result.online.insert (representative).second)
		{
			result.online_weight += result.weight (representative);
		}
	}

	result.delta = constants.quorum_delta (result.online_weight, trended, minimum);

	return result;
}

bool nano::electorate_snapshot::contains (nano::account const & representative) const
{
	return online.contains (representative);
}

bool nano::electorate_snapshot::covers (nano::account const & representative) const
{
	return contains (representative) || weight (representative) == 0;
}

nano::uint128_t nano::electorate_snapshot::weight (nano::account const & representative) const
{
	auto const existing = weights.find (representative);
	return existing != weights.end () ? existing->second : nano::uint128_t{ 0 };
}
