#include <nano/lib/assert.hpp>
#include <nano/secure/electorate_snapshot.hpp>

#include <algorithm>

nano::electorate_snapshot nano::electorate_snapshot::make (nano::rep_weight_map weights, std::span<nano::account const> online, nano::uint128_t const & trended, nano::uint128_t const & minimum, unsigned quorum_percent)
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

	// Using a larger container to ensure maximum precision
	auto const weight = static_cast<nano::uint256_t> (std::max ({ result.online_weight, trended, minimum }));
	result.delta = ((weight * quorum_percent) / 100).convert_to<nano::uint128_t> ();
	release_assert (result.delta >= minimum / 100 * quorum_percent);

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
