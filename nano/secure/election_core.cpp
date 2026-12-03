#include <nano/lib/assert.hpp>
#include <nano/lib/blocks.hpp>
#include <nano/lib/enum_util.hpp>
#include <nano/lib/utility.hpp>
#include <nano/secure/election_core.hpp>
#include <nano/secure/network_params.hpp>

using namespace std::chrono_literals;

/*
 * election_core
 */

nano::election_core::election_core (std::shared_ptr<nano::block> const & block_a, nano::election_behavior behavior_a, nano::election_constants const & constants_a, nano::election_queries const & queries_a, std::chrono::steady_clock::time_point now) :
	constants{ constants_a },
	queries{ queries_a },
	qualified_root{ block_a->qualified_root () },
	start{ now },
	state_start_m{ now },
	behavior_m{ behavior_a },
	pacing{ constants_a },
	ballot_m{ block_a, queries_a.weight_query },
	last_round{ .winner = block_a }
{
}

nano::election_vote_result nano::election_core::vote (nano::account const & representative, uint64_t timestamp, nano::block_hash const & block_hash, nano::vote_source source, nano::rep_tier tier, std::chrono::steady_clock::time_point now)
{
	// A sealed election no longer records votes; answer as the vote router does once the election is erased
	if (sealed ())
	{
		return { .code = confirmed () ? nano::vote_code::late : nano::vote_code::indeterminate };
	}

	auto const previous_vote = ballot_m.find_vote (representative);

	// Only live votes from reps with a prior recorded vote can be throttled, cached votes have already waited in the vote cache
	std::chrono::seconds cooldown{ 0s };
	if (source != nano::vote_source::cache && previous_vote)
	{
		cooldown = nano::calculate_vote_cooldown (tier, constants);
	}

	switch (ballot_m.vote (representative, timestamp, block_hash, cooldown, now))
	{
		case nano::election_ballot::vote_result::replay:
			return { .code = nano::vote_code::replay };
		case nano::election_ballot::vote_result::ignored:
			return { .code = nano::vote_code::ignored };
		case nano::election_ballot::vote_result::accepted:
			break;
	}

	nano::election_vote_result result{ .code = nano::vote_code::vote };

	// The vote may have been dispatched before an earlier update released the route of its unheld target, so route the target again
	if (!ballot_m.contains_block (block_hash))
	{
		result.effects.connect = block_hash;
	}

	// Stop routing an unheld hash once no current vote references it
	if (previous_vote && previous_vote->hash != block_hash && !ballot_m.contains_block (previous_vote->hash) && !ballot_m.has_vote_for (previous_vote->hash))
	{
		result.effects.disconnect = previous_vote->hash;
	}

	// Re-evaluate quorum with the newly recorded vote
	confirm_if_quorum (result.effects, now);

	return result;
}

nano::election_publish_result nano::election_core::publish (std::shared_ptr<nano::block> const & block, nano::uint128_t cached_tally, std::chrono::steady_clock::time_point now)
{
	// A sealed election no longer admits blocks
	if (sealed ())
	{
		return {};
	}

	auto const inserted = ballot_m.insert (block, cached_tally);

	nano::election_publish_result result{ .outcome = inserted.outcome };

	switch (inserted.outcome)
	{
		case nano::election_ballot::insert_outcome::inserted:
		{
			result.effects.connect = block->hash ();
		}
		break;
		case nano::election_ballot::insert_outcome::updated:
		{
			return result; // Block was already present, only its contents were refreshed
		}
		case nano::election_ballot::insert_outcome::replaced:
		{
			// Keep routing an evicted hash only while a current vote still references it
			if (!ballot_m.has_vote_for (inserted.evicted->hash ()))
			{
				result.effects.disconnect = inserted.evicted->hash ();
			}

			// Route votes for the admitted replacement
			result.effects.connect = block->hash ();

			// Erase it from the network filter so the evicted block can be received again
			result.effects.unfilter = inserted.evicted;
		}
		break;
		case nano::election_ballot::insert_outcome::rejected:
		{
			// Not backed by enough weight to take part, allow receiving it again
			result.effects.unfilter = block;
			return result;
		}
	}

	// The block may be admitted with retained weight already behind it, enough to decide the election, so re-evaluate immediately
	confirm_if_quorum (result.effects, now);

	return result;
}

nano::election_tick_result nano::election_core::tick (std::chrono::steady_clock::time_point now)
{
	nano::election_tick_result result;
	auto & actions = result.actions;
	auto & effects = result.effects;

	switch (state_m)
	{
		case nano::election_state::passive:
		{
			if (constants.passive_duration < now - state_start_m)
			{
				state_change (nano::election_state::passive, nano::election_state::active, effects, now);
			}
		}
		break;
		case nano::election_state::active:
		{
			vote_if_due (effects, now);
			actions.flood_block = pacing.due_flood (ballot_m.winner ()->hash (), now);
			actions.directed_broadcast = pacing.due_directed (ballot_m.winner ()->hash (), now);
			actions.request_votes = pacing.due_request (now);
		}
		break;
		case nano::election_state::confirmed:
		{
			actions.cleanup = true; // Election is done and should be cleaned up
			// Ensure the election winner is broadcast
			actions.flood_block = pacing.due_flood (ballot_m.winner ()->hash (), now);
			actions.directed_broadcast = pacing.due_directed (ballot_m.winner ()->hash (), now);
			state_change (nano::election_state::confirmed, nano::election_state::expired_confirmed, effects, now);
		}
		break;
		case nano::election_state::expired_unconfirmed:
		case nano::election_state::expired_confirmed:
		{
			debug_assert (false);
		}
		break;
		case nano::election_state::cancelled:
		{
			actions.cleanup = true; // Clean up cancelled elections immediately
			return result;
		}
	}
	if (actions.flood_block || actions.directed_broadcast || actions.request_votes)
	{
		actions.snapshot = snapshot ();
	}

	if (!confirmed () && time_to_live () < now - start)
	{
		// An election that already expired stays as it is, state_change returning true indicates it
		if (!state_change (state_m, nano::election_state::expired_unconfirmed, effects, now))
		{
			actions.cleanup = true; // Election expired and should be cleaned up
		}
	}

	return result;
}

nano::election_effects nano::election_core::broadcast_vote (std::chrono::steady_clock::time_point now)
{
	nano::election_effects effects;
	vote_if_due (effects, now);
	return effects;
}

nano::election_effects nano::election_core::transition_active (std::chrono::steady_clock::time_point now)
{
	nano::election_effects effects;
	state_change (nano::election_state::passive, nano::election_state::active, effects, now);
	return effects;
}

nano::election_effects nano::election_core::transition_priority ()
{
	if (behavior_m == nano::election_behavior::priority || behavior_m == nano::election_behavior::manual)
	{
		return {};
	}

	behavior_m = nano::election_behavior::priority;
	pacing.reset_vote (); // Allow new outgoing votes immediately

	return { .changed = true };
}

nano::election_effects nano::election_core::cancel (std::chrono::steady_clock::time_point now)
{
	nano::election_effects effects;
	state_change (state_m, nano::election_state::cancelled, effects, now);
	return effects;
}

nano::election_effects nano::election_core::confirm (std::chrono::steady_clock::time_point now)
{
	nano::election_effects effects;
	confirm_once (effects, now);
	return effects;
}

void nano::election_core::request_sent (std::chrono::steady_clock::time_point now)
{
	pacing.request_sent (now);
	++confirmation_request_count;
}

void nano::election_core::flood_sent (nano::block_hash const & winner, std::chrono::steady_clock::time_point now)
{
	pacing.flood_sent (winner, now);
}

void nano::election_core::broadcast_sent (nano::block_hash const & winner, std::chrono::steady_clock::time_point now)
{
	pacing.directed_sent (winner, now);
}

nano::election_state nano::election_core::state () const
{
	return state_m;
}

nano::election_behavior nano::election_core::behavior () const
{
	return behavior_m;
}

bool nano::election_core::confirmed () const
{
	return state_m == nano::election_state::confirmed || state_m == nano::election_state::expired_confirmed;
}

bool nano::election_core::failed () const
{
	return state_m == nano::election_state::expired_unconfirmed;
}

bool nano::election_core::sealed () const
{
	return state_m != nano::election_state::passive && state_m != nano::election_state::active;
}

std::optional<nano::vote_intent> nano::election_core::voting_for () const
{
	// Without a voting representative the node casts no vote
	if (!queries.voting_query ())
	{
		return std::nullopt;
	}
	// A cancelled or expired election is sealed without a decision and must not vote
	if (sealed () && !confirmed ())
	{
		return std::nullopt;
	}

	// Final once the winner reached quorum at the last tally or the election confirmed, normal before
	bool const is_final = confirmed () || last_round.quorum;
	return nano::vote_intent{ qualified_root, ballot_m.winner ()->hash (), is_final ? nano::vote_type::final : nano::vote_type::normal };
}

nano::election_status nano::election_core::status () const
{
	return {
		.winner = ballot_m.winner (),
		.tally = last_round.winner_weight,
		.final_tally = last_round.final_winner_weight,
		.election_duration = election_duration,
		.confirmation_request_count = confirmation_request_count,
		.vote_broadcast_count = vote_broadcast_count,
		.block_count = nano::narrow_cast<unsigned> (ballot_m.block_count ()),
		.voter_count = nano::narrow_cast<unsigned> (ballot_m.voter_count ()),
	};
}

nano::election_extended_status nano::election_core::extended_status () const
{
	// Vote and block weights come from one weight query, so a voter breakdown always adds up to its block's weight
	auto votes = ballot_m.votes_with_weight ();
	auto weights = ballot_m.weights (votes);

	return {
		.behavior = behavior_m,
		.status = status (),
		.votes = std::move (votes),
		.blocks = ballot_m.blocks (),
		.weights = std::move (weights),
	};
}

nano::election_ballot const & nano::election_core::ballot () const
{
	return ballot_m;
}

std::chrono::steady_clock::time_point nano::election_core::state_start () const
{
	return state_start_m;
}

std::chrono::milliseconds nano::election_core::duration (std::chrono::steady_clock::time_point now) const
{
	return std::chrono::duration_cast<std::chrono::milliseconds> (now - start);
}

bool nano::election_core::first_flood () const
{
	return pacing.is_first_flood ();
}

bool nano::election_core::valid_change (nano::election_state expected_a, nano::election_state desired_a) const
{
	switch (expected_a)
	{
		case nano::election_state::passive:
			switch (desired_a)
			{
				case nano::election_state::active:
				case nano::election_state::confirmed:
				case nano::election_state::expired_unconfirmed:
				case nano::election_state::cancelled:
					return true; // Valid
				default:
					break;
			}
			break;
		case nano::election_state::active:
			switch (desired_a)
			{
				case nano::election_state::confirmed:
				case nano::election_state::expired_unconfirmed:
				case nano::election_state::cancelled:
					return true; // Valid
				default:
					break;
			}
			break;
		case nano::election_state::confirmed:
			switch (desired_a)
			{
				case nano::election_state::expired_confirmed:
					return true; // Valid
				default:
					break;
			}
			break;
		case nano::election_state::expired_unconfirmed:
		case nano::election_state::expired_confirmed:
		case nano::election_state::cancelled:
			// No transitions are valid from these states
			break;
	}
	return false;
}

bool nano::election_core::state_change (nano::election_state expected_a, nano::election_state desired_a, nano::election_effects & effects, std::chrono::steady_clock::time_point now)
{
	bool result = true;
	if (valid_change (expected_a, desired_a))
	{
		if (state_m == expected_a)
		{
			state_m = desired_a;
			state_start_m = now;
			result = false;
			effects.changed = true;
		}
	}
	return result;
}

nano::election_ballot::round nano::election_core::evaluate (nano::election_effects & effects)
{
	// The record of a sealed election is final: report the last evaluated round without re-tallying, the winner never moves once sealed
	if (sealed ())
	{
		return last_round;
	}

	// The switch detection below relies on last_round.winner mirroring the ballot winner between evaluations
	release_assert (last_round.winner != nullptr);
	release_assert (last_round.winner->hash () == ballot_m.winner ()->hash ());

	auto const round = ballot_m.evaluate (queries.quorum_delta_query ());

	if (round.winner->hash () != last_round.winner->hash ())
	{
		effects.switched = { .previous = last_round.winner->hash (), .winner = round.winner };
	}

	last_round = round;

	return round;
}

void nano::election_core::confirm_if_quorum (nano::election_effects & effects, std::chrono::steady_clock::time_point now)
{
	auto const round = evaluate (effects);
	if (round.quorum)
	{
		// The first quorum casts this node's final vote at once instead of at the next paced broadcast
		if (!is_quorum)
		{
			is_quorum = true;
			if (auto const intent = voting_for ())
			{
				++vote_broadcast_count;
				effects.vote = intent;
			}
		}
		if (round.final_quorum)
		{
			effects.process = round.winner;
			confirm_once (effects, now);
		}
	}
}

void nano::election_core::confirm_once (nano::election_effects & effects, std::chrono::steady_clock::time_point now)
{
	// The record of a sealed election is final, a repeated or late confirmation attempt is a no-op
	if (sealed ())
	{
		return;
	}

	state_m = nano::election_state::confirmed;
	state_start_m = now;

	election_duration = duration (now);

	effects.confirmed = status ();
	effects.changed = true;
}

void nano::election_core::vote_if_due (nano::election_effects & effects, std::chrono::steady_clock::time_point now)
{
	// Nothing to broadcast while the node does not vote or once the election ended without a decision
	if (!voting_for ())
	{
		return;
	}
	if (!pacing.due_vote (now))
	{
		return;
	}

	// Re-tally a live election so the outgoing vote references the current winner
	evaluate (effects);

	// The wallets refresh their representatives on their own thread, so the node may have stopped voting since the check above
	auto const intent = voting_for ();
	if (!intent)
	{
		return;
	}

	// Pacing counts only the votes that go out
	pacing.vote_sent (now);

	++vote_broadcast_count;
	effects.vote = intent;
}

nano::election_snapshot nano::election_core::snapshot () const
{
	return {
		.qualified_root = qualified_root,
		.winner = ballot_m.winner (),
		.quorum = is_quorum,
		.votes = ballot_m.votes (),
	};
}

std::chrono::milliseconds nano::election_core::time_to_live () const
{
	switch (behavior_m)
	{
		case nano::election_behavior::manual:
		case nano::election_behavior::priority:
			return constants.time_to_live;
		case nano::election_behavior::hinted:
		case nano::election_behavior::optimistic:
			return constants.time_to_live_hinted;
	}
	debug_assert (false);
	return {};
}

/*
 *
 */

std::string_view nano::to_string (nano::election_state state)
{
	return nano::enum_to_string (state);
}

nano::stat::detail nano::to_stat_detail (nano::election_state state)
{
	return nano::enum_convert<nano::stat::detail> (state);
}
