#include <nano/lib/blockbuilders.hpp>
#include <nano/lib/blocks.hpp>
#include <nano/secure/election_core.hpp>
#include <nano/secure/network_params.hpp>
#include <nano/secure/vote.hpp>
#include <nano/test_common/testutil.hpp>

#include <gtest/gtest.h>

#include <algorithm>
#include <chrono>
#include <map>
#include <numeric>
#include <random>
#include <set>
#include <span>
#include <vector>

using namespace std::chrono_literals;

namespace
{
std::chrono::steady_clock::time_point constexpr epoch{};

// Timestamps of non-final votes, each ranks above the one before; a final vote carries nano::vote::timestamp_final
uint64_t constexpr first_timestamp{ nano::vote::timestamp_min };
uint64_t constexpr second_timestamp{ nano::vote::timestamp_min * 2 };
uint64_t constexpr third_timestamp{ nano::vote::timestamp_min * 3 };

/*
 * Everything an election under test reads from outside itself, all of it set by the test: representative weights, the quorum delta and whether the node votes.
 * Also makes the blocks of one root, the initial block and forks of it.
 * Representatives and blocks are numbered instead of random, so a test meets the same accounts and hashes on every run.
 */
class election_fixture final
{
public:
	election_fixture () :
		queries{
			.weight_query = [this] (std::span<nano::account const> reps, std::span<nano::uint128_t> result) {
				for (size_t index = 0; index < reps.size (); ++index)
				{
					if (auto existing = weights.find (reps[index]); existing != weights.end ())
					{
						result[index] = existing->second;
					}
				} },
			.quorum_delta_query = [this] () { return quorum_delta; },
			.voting_query = [this] () { return voting; },
		}
	{
	}

	// The queries capture the fixture, so it stays where it is
	election_fixture (election_fixture const &) = delete;

	// A representative with the given weight
	nano::account rep (nano::uint128_t weight)
	{
		nano::account const account{ ++rep_count };
		weights[account] = weight;
		return account;
	}

	// A block at the root of the fixture, each call makes another fork
	std::shared_ptr<nano::block> block ()
	{
		nano::block_builder builder;
		return builder.send ()
		.previous (previous)
		.destination (nano::account{ ++block_count })
		.balance (0)
		.sign_zero ()
		.work (0)
		.build ();
	}

	// An election for the initial block
	nano::election_core election (nano::election_behavior behavior = nano::election_behavior::priority, std::chrono::steady_clock::time_point now = epoch) const
	{
		return nano::election_core{ initial, behavior, constants, queries, now };
	}

	// A live vote of a representative without a tier
	nano::election_vote_result vote (nano::election_core & election, nano::account const & representative, uint64_t timestamp, nano::block_hash const & hash, std::chrono::steady_clock::time_point now = epoch) const
	{
		return election.vote (representative, timestamp, hash, nano::vote_source::live, nano::rep_tier::none, now);
	}

public:
	nano::rep_weight_map weights;
	nano::uint128_t quorum_delta{ 67 };
	bool voting{ true };
	nano::election_constants constants;
	nano::election_queries queries;
	nano::block_hash const previous{ 1 };
	uint64_t rep_count{ 0 };
	uint64_t block_count{ 0 };
	std::shared_ptr<nano::block> const initial{ block () };
};

// The hashes an election should have routes for: its held blocks and every unheld hash a current vote names
std::set<nano::block_hash> expected_routes (nano::election_core const & election)
{
	std::set<nano::block_hash> result;
	for (auto const & hash : election.ballot ().block_hashes ())
	{
		result.insert (hash);
	}
	for (auto const & [representative, vote] : election.ballot ().votes ())
	{
		result.insert (vote.hash);
	}
	return result;
}

// The recorded votes of an election by representative, as their timestamp and hash
std::map<nano::account, nano::vote_key> recorded_votes (nano::election_core const & election)
{
	std::map<nano::account, nano::vote_key> result;
	for (auto const & [representative, vote] : election.ballot ().votes ())
	{
		result.emplace (representative, vote.key ());
	}
	return result;
}

// Applies the route changes an event asked for to the set of routed hashes
void apply_routes (std::set<nano::block_hash> & routes, nano::election_effects const & effects)
{
	if (effects.connect)
	{
		routes.insert (effects.connect.value ());
	}
	if (effects.disconnect)
	{
		routes.erase (effects.disconnect.value ());
	}
}

// Calls `run` with every order of `count` events, stopping at the first order that fails
template <typename Run>
void for_each_order (size_t count, Run && run)
{
	std::vector<size_t> order (count);
	std::iota (order.begin (), order.end (), size_t{ 0 });
	do
	{
		run (order);
	} while (!testing::Test::HasFailure () && std::next_permutation (order.begin (), order.end ()));
}
}

/*
 * A new election is passive, holds its initial block as the winner and has no votes.
 * It asks for a normal vote for that block while the node votes and for none while it does not.
 */
TEST (election_core, starts_passive)
{
	election_fixture fixture;
	auto election = fixture.election (nano::election_behavior::hinted);

	// Nothing happened yet
	ASSERT_EQ (nano::election_state::passive, election.state ());
	ASSERT_EQ (nano::election_behavior::hinted, election.behavior ());
	ASSERT_FALSE (election.sealed ());
	ASSERT_FALSE (election.confirmed ());
	ASSERT_FALSE (election.failed ());
	ASSERT_TRUE (election.first_flood ());
	ASSERT_EQ (epoch, election.state_start ());

	// The initial block is the only block and the winner
	auto const status = election.status ();
	ASSERT_EQ (fixture.initial->hash (), status.winner->hash ());
	ASSERT_EQ (1, status.block_count);
	ASSERT_EQ (0, status.voter_count);
	ASSERT_EQ (nano::uint128_t{ 0 }, status.tally.number ());
	ASSERT_EQ (nano::uint128_t{ 0 }, status.final_tally.number ());

	// A voting node votes for the winner, not yet with a final vote
	nano::vote_intent const expected{ fixture.initial->qualified_root (), fixture.initial->hash (), nano::vote_type::normal };
	ASSERT_EQ (expected, election.voting_for ().value ());

	// A node without a voting representative casts no vote
	fixture.voting = false;
	ASSERT_FALSE (election.voting_for ().has_value ());
}

/*
 * A passive election becomes active once its passive time is exceeded, and the tick that makes it active only reports the change.
 * The tick after that acts: it votes, floods the winner and requests votes, while the directed broadcast waits for the flood.
 */
TEST (election_core, tick_leaves_passive)
{
	election_fixture fixture;
	auto election = fixture.election ();

	// Reaching the passive time is not enough, it has to be exceeded
	auto const reached = election.tick (epoch + fixture.constants.passive_duration);
	ASSERT_EQ (nano::election_state::passive, election.state ());
	ASSERT_TRUE (reached.effects.empty ());
	ASSERT_FALSE (reached.actions.flood_block);
	ASSERT_FALSE (reached.actions.directed_broadcast);
	ASSERT_FALSE (reached.actions.request_votes);
	ASSERT_FALSE (reached.actions.cleanup);
	ASSERT_FALSE (reached.actions.snapshot.has_value ());

	// The tick that leaves the passive state reports the change and nothing else
	auto const now = epoch + fixture.constants.passive_duration + 1ms;
	auto const leaving = election.tick (now);
	ASSERT_EQ (nano::election_state::active, election.state ());
	ASSERT_EQ (now, election.state_start ());
	ASSERT_TRUE (leaving.effects.changed);
	ASSERT_FALSE (leaving.effects.vote.has_value ());
	ASSERT_FALSE (leaving.actions.flood_block);
	ASSERT_FALSE (leaving.actions.request_votes);

	// An active election votes, floods its winner and requests votes
	auto const acting = election.tick (now);
	nano::vote_intent const expected{ fixture.initial->qualified_root (), fixture.initial->hash (), nano::vote_type::normal };
	ASSERT_EQ (expected, acting.effects.vote.value ());
	ASSERT_FALSE (acting.effects.changed);
	ASSERT_TRUE (acting.actions.flood_block);
	ASSERT_TRUE (acting.actions.request_votes);
	ASSERT_FALSE (acting.actions.directed_broadcast);
	ASSERT_FALSE (acting.actions.cleanup);

	// Whatever is due comes with a snapshot of the election
	ASSERT_EQ (fixture.initial->hash (), acting.actions.snapshot.value ().winner->hash ());
	ASSERT_EQ (fixture.initial->qualified_root (), acting.actions.snapshot.value ().qualified_root);
	ASSERT_FALSE (acting.actions.snapshot.value ().quorum);
}

/*
 * An election can be made active ahead of its passive time, once.
 */
TEST (election_core, transition_active)
{
	election_fixture fixture;
	auto election = fixture.election ();

	// The first request moves the election
	auto const first = election.transition_active (epoch + 1ms);
	ASSERT_TRUE (first.changed);
	ASSERT_EQ (nano::election_state::active, election.state ());
	ASSERT_EQ (epoch + 1ms, election.state_start ());

	// An active election has nowhere to move to
	auto const second = election.transition_active (epoch + 2ms);
	ASSERT_TRUE (second.empty ());
	ASSERT_EQ (epoch + 1ms, election.state_start ());
}

/*
 * An election that exceeds its time to live without confirming expires and asks to be cleaned up.
 * A hinted election lives for the shorter hinted time, which a priority election outlives.
 */
TEST (election_core, expires_after_time_to_live)
{
	election_fixture fixture;
	auto priority = fixture.election (nano::election_behavior::priority);
	auto hinted = fixture.election (nano::election_behavior::hinted);

	// Past the hinted time to live only the hinted election expires
	auto const hinted_end = epoch + fixture.constants.time_to_live_hinted + 1ms;
	auto const hinted_result = hinted.tick (hinted_end);
	ASSERT_EQ (nano::election_state::expired_unconfirmed, hinted.state ());
	ASSERT_TRUE (hinted.failed ());
	ASSERT_TRUE (hinted.sealed ());
	ASSERT_FALSE (hinted.confirmed ());
	ASSERT_TRUE (hinted_result.actions.cleanup);
	ASSERT_TRUE (hinted_result.effects.changed);
	priority.tick (hinted_end);
	ASSERT_EQ (nano::election_state::active, priority.state ());

	// Reaching the time to live is not enough, it has to be exceeded
	auto const reached = priority.tick (epoch + fixture.constants.time_to_live);
	ASSERT_EQ (nano::election_state::active, priority.state ());
	ASSERT_FALSE (reached.actions.cleanup);

	// Past its own time to live the priority election expires too
	auto const expired = priority.tick (epoch + fixture.constants.time_to_live + 1ms);
	ASSERT_EQ (nano::election_state::expired_unconfirmed, priority.state ());
	ASSERT_TRUE (expired.actions.cleanup);
	ASSERT_TRUE (expired.effects.changed);

	// An expired election casts no vote
	ASSERT_FALSE (priority.voting_for ().has_value ());

	// Ticked again it only asks for the cleanup once more
	auto const again = priority.tick (epoch + fixture.constants.time_to_live + 2ms);
	ASSERT_TRUE (again.actions.cleanup);
	ASSERT_FALSE (again.actions.snapshot.has_value ());
	ASSERT_TRUE (again.effects.empty ());
	ASSERT_EQ (nano::election_state::expired_unconfirmed, priority.state ());
}

/*
 * A hinted or optimistic election can take the priority behavior, which gives it the longer time to live and lets it vote again at once.
 * A priority or manual election stays as it is.
 */
TEST (election_core, transition_priority)
{
	election_fixture fixture;
	auto hinted = fixture.election (nano::election_behavior::hinted);
	auto manual = fixture.election (nano::election_behavior::manual);

	// The hinted election votes, after which no vote is due for a while
	hinted.transition_active (epoch);
	ASSERT_TRUE (hinted.broadcast_vote (epoch).vote.has_value ());
	ASSERT_TRUE (hinted.broadcast_vote (epoch).empty ());

	// Taking the priority behavior is reported as a change and makes a vote due again
	auto const promoted = hinted.transition_priority ();
	ASSERT_TRUE (promoted.changed);
	ASSERT_EQ (nano::election_behavior::priority, hinted.behavior ());
	ASSERT_TRUE (hinted.broadcast_vote (epoch).vote.has_value ());

	// It now outlives the hinted time to live
	hinted.tick (epoch + fixture.constants.time_to_live_hinted + 1ms);
	ASSERT_EQ (nano::election_state::active, hinted.state ());

	// An election that is priority or manual already has nothing to take
	ASSERT_TRUE (hinted.transition_priority ().empty ());
	ASSERT_TRUE (manual.transition_priority ().empty ());
	ASSERT_EQ (nano::election_behavior::manual, manual.behavior ());
}

/*
 * A cancelled election is sealed without a decision: it records no vote, admits no block, casts no vote and only asks to be cleaned up.
 */
TEST (election_core, cancel_seals)
{
	election_fixture fixture;
	auto const rep = fixture.rep (100);
	auto election = fixture.election ();

	// Cancelling is reported as a change
	auto const cancelled = election.cancel (epoch + 1ms);
	ASSERT_TRUE (cancelled.changed);
	ASSERT_EQ (nano::election_state::cancelled, election.state ());
	ASSERT_TRUE (election.sealed ());
	ASSERT_FALSE (election.confirmed ());
	ASSERT_FALSE (election.failed ());

	// A vote is answered as unknown and not recorded, even one that would confirm
	auto const vote = fixture.vote (election, rep, nano::vote::timestamp_final, fixture.initial->hash ());
	ASSERT_EQ (nano::vote_code::indeterminate, vote.code);
	ASSERT_TRUE (vote.effects.empty ());
	ASSERT_EQ (0, election.ballot ().voter_count ());

	// A block is not admitted
	auto const fork = fixture.block ();
	auto const published = election.publish (fork, /* cached tally */ 0, epoch + 1ms);
	ASSERT_FALSE (published.outcome.has_value ());
	ASSERT_TRUE (published.effects.empty ());
	ASSERT_FALSE (election.ballot ().contains_block (fork->hash ()));

	// No vote is cast and a tick only asks for the cleanup
	ASSERT_FALSE (election.voting_for ().has_value ());
	ASSERT_TRUE (election.broadcast_vote (epoch + 1ms).empty ());
	auto const tick = election.tick (epoch + 1ms);
	ASSERT_TRUE (tick.actions.cleanup);
	ASSERT_FALSE (tick.actions.snapshot.has_value ());
	ASSERT_TRUE (tick.effects.empty ());

	// Neither another cancellation nor a confirmation moves it
	ASSERT_TRUE (election.cancel (epoch + 2ms).empty ());
	ASSERT_TRUE (election.confirm (epoch + 2ms).empty ());
	ASSERT_EQ (nano::election_state::cancelled, election.state ());
}

/*
 * Confirming an election seals it with its current winner and reports the confirmation once.
 * A confirmed election answers votes as late, keeps voting final and asks to be cleaned up on its next tick.
 */
TEST (election_core, confirm_seals)
{
	election_fixture fixture;
	auto const rep = fixture.rep (100);
	auto election = fixture.election ();

	// The confirmation reports the status the election ended with, a forced one does not ask for the winner to be processed again
	auto const confirmed = election.confirm (epoch + 3s);
	ASSERT_EQ (nano::election_state::confirmed, election.state ());
	ASSERT_TRUE (election.sealed ());
	ASSERT_TRUE (election.confirmed ());
	ASSERT_TRUE (confirmed.changed);
	ASSERT_EQ (nullptr, confirmed.process);
	ASSERT_EQ (fixture.initial->hash (), confirmed.confirmed.value ().winner->hash ());
	ASSERT_EQ (3s, confirmed.confirmed.value ().election_duration);

	// A second confirmation reports nothing
	ASSERT_TRUE (election.confirm (epoch + 4s).empty ());

	// Votes are late and no longer recorded
	auto const vote = fixture.vote (election, rep, nano::vote::timestamp_final, fixture.initial->hash ());
	ASSERT_EQ (nano::vote_code::late, vote.code);
	ASSERT_TRUE (vote.effects.empty ());
	ASSERT_EQ (0, election.ballot ().voter_count ());

	// The vote of this node is final from now on
	nano::vote_intent const expected{ fixture.initial->qualified_root (), fixture.initial->hash (), nano::vote_type::final };
	ASSERT_EQ (expected, election.voting_for ().value ());

	// The next tick floods the winner once more, asks for the cleanup and moves the election to its end state
	auto const tick = election.tick (epoch + 4s);
	ASSERT_TRUE (tick.actions.cleanup);
	ASSERT_TRUE (tick.actions.flood_block);
	ASSERT_FALSE (tick.actions.request_votes);
	ASSERT_TRUE (tick.actions.snapshot.has_value ());
	ASSERT_TRUE (tick.effects.changed);
	ASSERT_EQ (nano::election_state::expired_confirmed, election.state ());
	ASSERT_TRUE (election.confirmed ());
}

/*
 * A vote short of quorum is counted and shows in the tally, and the election asks for nothing.
 */
TEST (election_core, vote_without_quorum)
{
	election_fixture fixture;
	auto const rep = fixture.rep (30);
	auto election = fixture.election ();

	// The vote is counted
	auto const vote = fixture.vote (election, rep, first_timestamp, fixture.initial->hash ());
	ASSERT_EQ (nano::vote_code::vote, vote.code);

	// It names a held block and decides nothing, so there is nothing to do
	ASSERT_TRUE (vote.effects.empty ());
	ASSERT_EQ (nano::election_state::passive, election.state ());

	// The status carries it
	auto const status = election.status ();
	ASSERT_EQ (1, status.voter_count);
	ASSERT_EQ (nano::uint128_t{ 30 }, status.tally.number ());
	ASSERT_EQ (nano::uint128_t{ 0 }, status.final_tally.number ());
}

/*
 * The vote that brings the winner to quorum makes the election ask for this node's final vote at once, and only that vote does.
 * Normal votes alone do not confirm.
 */
TEST (election_core, quorum_casts_final_vote_once)
{
	election_fixture fixture;
	auto const rep1 = fixture.rep (40);
	auto const rep2 = fixture.rep (30);
	auto const rep3 = fixture.rep (20);
	auto election = fixture.election ();
	auto const hash = fixture.initial->hash ();

	// Below the quorum delta no vote is asked for
	auto const first = fixture.vote (election, rep1, first_timestamp, hash);
	ASSERT_TRUE (first.effects.empty ());
	ASSERT_EQ (nano::vote_type::normal, election.voting_for ().value ().type);

	// The vote that reaches it asks for the final vote of this node and for nothing else
	auto const second = fixture.vote (election, rep2, first_timestamp, hash);
	nano::vote_intent const expected{ fixture.initial->qualified_root (), hash, nano::vote_type::final };
	ASSERT_EQ (expected, second.effects.vote.value ());
	ASSERT_FALSE (second.effects.confirmed.has_value ());
	ASSERT_EQ (nullptr, second.effects.process);
	ASSERT_FALSE (second.effects.changed);

	// Further votes do not ask for it again
	auto const third = fixture.vote (election, rep3, first_timestamp, hash);
	ASSERT_EQ (nano::vote_code::vote, third.code);
	ASSERT_TRUE (third.effects.empty ());

	// The election is still open and counted one vote of this node
	ASSERT_FALSE (election.sealed ());
	ASSERT_EQ (expected, election.voting_for ().value ());
	ASSERT_EQ (1, election.status ().vote_broadcast_count);
}

/*
 * A node without a voting representative is asked for no vote, neither on quorum nor on a tick.
 */
TEST (election_core, not_voting_casts_nothing)
{
	election_fixture fixture;
	fixture.voting = false;
	auto const rep = fixture.rep (100);
	auto election = fixture.election ();

	// Quorum is reached without a vote being asked for
	auto const vote = fixture.vote (election, rep, first_timestamp, fixture.initial->hash ());
	ASSERT_EQ (nano::vote_code::vote, vote.code);
	ASSERT_TRUE (vote.effects.empty ());

	// An active election ticks without asking for one either
	election.transition_active (epoch);
	auto const tick = election.tick (epoch);
	ASSERT_FALSE (tick.effects.vote.has_value ());
	ASSERT_TRUE (election.broadcast_vote (epoch).empty ());
	ASSERT_EQ (0, election.status ().vote_broadcast_count);
}

/*
 * Final votes worth the quorum delta confirm the election in the event that brings them together.
 * The confirmation comes with the final vote of this node, the winner to process again and the status the election ended with.
 */
TEST (election_core, final_quorum_confirms)
{
	election_fixture fixture;
	auto const rep1 = fixture.rep (40);
	auto const rep2 = fixture.rep (30);
	auto const rep3 = fixture.rep (20);
	auto election = fixture.election ();
	auto const hash = fixture.initial->hash ();

	// One final vote below the delta decides nothing
	auto const first = fixture.vote (election, rep1, nano::vote::timestamp_final, hash, epoch + 1s);
	ASSERT_TRUE (first.effects.empty ());

	// The second one confirms
	auto const second = fixture.vote (election, rep2, nano::vote::timestamp_final, hash, epoch + 2s);
	ASSERT_EQ (nano::vote_code::vote, second.code);
	ASSERT_EQ (nano::election_state::confirmed, election.state ());
	ASSERT_EQ (epoch + 2s, election.state_start ());

	// It asks for the final vote, for the winner to be processed again and for the election to be ticked
	nano::vote_intent const expected{ fixture.initial->qualified_root (), hash, nano::vote_type::final };
	ASSERT_EQ (expected, second.effects.vote.value ());
	ASSERT_NE (nullptr, second.effects.process);
	ASSERT_EQ (hash, second.effects.process->hash ());
	ASSERT_TRUE (second.effects.changed);

	// The reported status is the one the election ended with
	auto const & status = second.effects.confirmed.value ();
	ASSERT_EQ (hash, status.winner->hash ());
	ASSERT_EQ (nano::uint128_t{ 70 }, status.tally.number ());
	ASSERT_EQ (nano::uint128_t{ 70 }, status.final_tally.number ());
	ASSERT_EQ (2s, status.election_duration);
	ASSERT_EQ (2, status.voter_count);
	ASSERT_EQ (1, status.block_count);
	ASSERT_EQ (1, status.vote_broadcast_count);

	// A vote that comes after is late and leaves the record alone
	auto const third = fixture.vote (election, rep3, nano::vote::timestamp_final, hash, epoch + 3s);
	ASSERT_EQ (nano::vote_code::late, third.code);
	ASSERT_TRUE (third.effects.empty ());
	ASSERT_EQ (2, election.status ().voter_count);
	ASSERT_EQ (nano::uint128_t{ 70 }, election.status ().final_tally.number ());
}

/*
 * A vote that does not rank above the representative's recorded one is a replay, and a live vote inside the cooldown is ignored.
 * A cached vote, a vote past the cooldown and a representative's first final vote are counted, and the cooldown follows the tier.
 */
TEST (election_core, vote_replay_and_cooldown)
{
	election_fixture fixture;
	fixture.quorum_delta = 1000;
	auto const rep = fixture.rep (10);
	auto const fast_rep = fixture.rep (10);
	auto election = fixture.election ();
	auto const hash = fixture.initial->hash ();
	auto const cooldown = fixture.constants.vote_cooldown;

	// The first vote of a representative is counted
	ASSERT_EQ (nano::vote_code::vote, fixture.vote (election, rep, second_timestamp, hash, epoch).code);

	// The same vote again and an older one are replays
	ASSERT_EQ (nano::vote_code::replay, fixture.vote (election, rep, second_timestamp, hash, epoch).code);
	ASSERT_EQ (nano::vote_code::replay, fixture.vote (election, rep, first_timestamp, hash, epoch).code);

	// A newer live vote inside the cooldown is ignored
	ASSERT_EQ (nano::vote_code::ignored, fixture.vote (election, rep, third_timestamp, hash, epoch + cooldown - 1ms).code);

	// The same vote from the vote cache has waited already and is counted
	ASSERT_EQ (nano::vote_code::vote, election.vote (rep, third_timestamp, hash, nano::vote_source::cache, nano::rep_tier::none, epoch + cooldown - 1ms).code);

	// A newer live vote is counted once the cooldown since the recorded one has passed
	auto const recorded = epoch + cooldown - 1ms;
	ASSERT_EQ (nano::vote_code::vote, fixture.vote (election, rep, third_timestamp + first_timestamp, hash, recorded + cooldown).code);

	// The first final vote of a representative does not wait, a repeated one is a replay
	ASSERT_EQ (nano::vote_code::vote, fixture.vote (election, rep, nano::vote::timestamp_final, hash, recorded + cooldown).code);
	ASSERT_EQ (nano::vote_code::replay, fixture.vote (election, rep, nano::vote::timestamp_final, hash, recorded + cooldown).code);

	// A representative of the highest tier waits for the shortest cooldown
	auto const fast_cooldown = fixture.constants.vote_cooldown_tier_3;
	ASSERT_EQ (nano::vote_code::vote, election.vote (fast_rep, first_timestamp, hash, nano::vote_source::live, nano::rep_tier::tier_3, epoch).code);
	ASSERT_EQ (nano::vote_code::ignored, election.vote (fast_rep, second_timestamp, hash, nano::vote_source::live, nano::rep_tier::tier_3, epoch + fast_cooldown - 1ms).code);
	ASSERT_EQ (nano::vote_code::vote, election.vote (fast_rep, second_timestamp, hash, nano::vote_source::live, nano::rep_tier::tier_3, epoch + fast_cooldown).code);
}

/*
 * A vote for a block the election does not hold asks for that hash to be routed, every time such a vote is counted.
 * The route is released once the last vote naming the hash moves away.
 */
TEST (election_core, unheld_vote_routes)
{
	election_fixture fixture;
	fixture.quorum_delta = 1000;
	auto const rep1 = fixture.rep (10);
	auto const rep2 = fixture.rep (10);
	auto election = fixture.election ();
	nano::block_hash const unheld{ 1 };

	// A vote for an unheld hash asks for a route to it
	auto const first = fixture.vote (election, rep1, first_timestamp, unheld);
	ASSERT_EQ (nano::vote_code::vote, first.code);
	ASSERT_EQ (unheld, first.effects.connect.value ());
	ASSERT_FALSE (first.effects.disconnect.has_value ());

	// So does every further one, the route may have been released meanwhile
	auto const second = fixture.vote (election, rep2, first_timestamp, unheld);
	ASSERT_EQ (unheld, second.effects.connect.value ());

	// While another vote still names the hash its route stays
	auto const moved = fixture.vote (election, rep1, nano::vote::timestamp_final, fixture.initial->hash ());
	ASSERT_EQ (nano::vote_code::vote, moved.code);
	ASSERT_TRUE (moved.effects.empty ());

	// When the last vote moves away the route is released
	auto const last = fixture.vote (election, rep2, nano::vote::timestamp_final, fixture.initial->hash ());
	ASSERT_EQ (unheld, last.effects.disconnect.value ());
	ASSERT_FALSE (last.effects.connect.has_value ());
}

/*
 * A fork is admitted while the ballot has room and asks to be routed, publishing it again only refreshes it.
 */
TEST (election_core, publish_admits_fork)
{
	election_fixture fixture;
	fixture.quorum_delta = 1000;
	auto election = fixture.election ();
	auto const fork = fixture.block ();

	// The fork is admitted and asks for its route
	auto const admitted = election.publish (fork, /* cached tally */ 0, epoch);
	ASSERT_EQ (nano::election_ballot::insert_outcome::inserted, admitted.outcome.value ());
	ASSERT_EQ (fork->hash (), admitted.effects.connect.value ());
	ASSERT_FALSE (admitted.effects.disconnect.has_value ());
	ASSERT_EQ (nullptr, admitted.effects.unfilter);
	ASSERT_TRUE (election.ballot ().contains_block (fork->hash ()));
	ASSERT_EQ (2, election.status ().block_count);

	// Publishing it again changes nothing
	auto const repeated = election.publish (fork, /* cached tally */ 0, epoch);
	ASSERT_EQ (nano::election_ballot::insert_outcome::updated, repeated.outcome.value ());
	ASSERT_TRUE (repeated.effects.empty ());
	ASSERT_EQ (2, election.status ().block_count);
}

/*
 * A full ballot rejects a fork that no weight backs and leaves the election as it was, so the fork can be submitted again.
 * Submitted with cached weight above the weakest held fork it replaces that fork, whose route and filter entry are released.
 */
TEST (election_core, publish_full_ballot)
{
	election_fixture fixture;
	fixture.quorum_delta = 1000;
	auto election = fixture.election ();

	// Fill the ballot, the fork with the lowest hash is the weakest while no fork has votes
	std::vector<std::shared_ptr<nano::block>> forks;
	while (election.ballot ().block_count () < nano::election_ballot::default_max_blocks)
	{
		forks.push_back (fixture.block ());
		ASSERT_EQ (nano::election_ballot::insert_outcome::inserted, election.publish (forks.back (), /* cached tally */ 0, epoch).outcome.value ());
	}
	auto const weakest = *std::min_element (forks.begin (), forks.end (), [] (auto const & lhs, auto const & rhs) {
		return lhs->hash () < rhs->hash ();
	});

	// Without weight behind it another fork is rejected and only asks to be let through the filter again
	auto const extra = fixture.block ();
	auto const rejected = election.publish (extra, /* cached tally */ 0, epoch);
	ASSERT_EQ (nano::election_ballot::insert_outcome::rejected, rejected.outcome.value ());
	ASSERT_NE (nullptr, rejected.effects.unfilter);
	ASSERT_EQ (extra->hash (), rejected.effects.unfilter->hash ());
	ASSERT_FALSE (rejected.effects.connect.has_value ());
	ASSERT_FALSE (rejected.effects.disconnect.has_value ());
	ASSERT_FALSE (election.ballot ().contains_block (extra->hash ()));
	ASSERT_EQ (nano::election_ballot::default_max_blocks, election.ballot ().block_count ());

	// With cached weight behind it the fork takes the place of the weakest one
	auto const replaced = election.publish (extra, /* cached tally */ 1, epoch);
	ASSERT_EQ (nano::election_ballot::insert_outcome::replaced, replaced.outcome.value ());
	ASSERT_TRUE (election.ballot ().contains_block (extra->hash ()));
	ASSERT_FALSE (election.ballot ().contains_block (weakest->hash ()));
	ASSERT_EQ (nano::election_ballot::default_max_blocks, election.ballot ().block_count ());

	// The new fork is routed, the evicted one loses its route and its filter entry
	ASSERT_EQ (extra->hash (), replaced.effects.connect.value ());
	ASSERT_EQ (weakest->hash (), replaced.effects.disconnect.value ());
	ASSERT_NE (nullptr, replaced.effects.unfilter);
	ASSERT_EQ (weakest->hash (), replaced.effects.unfilter->hash ());
}

/*
 * An evicted fork that a vote still names keeps its route, only its filter entry is released.
 */
TEST (election_core, publish_evicts_voted_fork)
{
	election_fixture fixture;
	fixture.quorum_delta = 1000;
	auto election = fixture.election ();

	// Fill the ballot with forks that each have a vote behind them, the first fork with the least weight
	std::vector<std::shared_ptr<nano::block>> forks;
	while (election.ballot ().block_count () < nano::election_ballot::default_max_blocks)
	{
		forks.push_back (fixture.block ());
		ASSERT_EQ (nano::election_ballot::insert_outcome::inserted, election.publish (forks.back (), /* cached tally */ 0, epoch).outcome.value ());
		auto const rep = fixture.rep (forks.size ());
		ASSERT_EQ (nano::vote_code::vote, fixture.vote (election, rep, first_timestamp, forks.back ()->hash ()).code);
	}
	auto const weakest = forks.front ();

	// A fork with more cached weight than the weakest one evicts it
	auto const extra = fixture.block ();
	auto const replaced = election.publish (extra, /* cached tally */ 2, epoch);
	ASSERT_EQ (nano::election_ballot::insert_outcome::replaced, replaced.outcome.value ());
	ASSERT_FALSE (election.ballot ().contains_block (weakest->hash ()));

	// Its vote still names it, so the route stays while the filter entry goes
	ASSERT_EQ (extra->hash (), replaced.effects.connect.value ());
	ASSERT_FALSE (replaced.effects.disconnect.has_value ());
	ASSERT_NE (nullptr, replaced.effects.unfilter);
	ASSERT_EQ (weakest->hash (), replaced.effects.unfilter->hash ());
}

/*
 * Votes can arrive before the block they name. Once that block is published the weight already behind it counts:
 * the winner moves to it, and with enough final votes the election confirms in the publish itself.
 */
TEST (election_core, publish_decides)
{
	election_fixture fixture;
	auto const rep1 = fixture.rep (40);
	auto const rep2 = fixture.rep (30);
	auto election = fixture.election ();
	auto const fork = fixture.block ();

	// Final votes for the unheld fork are counted and routed, but an unheld block cannot win
	ASSERT_EQ (fork->hash (), fixture.vote (election, rep1, nano::vote::timestamp_final, fork->hash ()).effects.connect.value ());
	auto const second = fixture.vote (election, rep2, nano::vote::timestamp_final, fork->hash ());
	ASSERT_FALSE (second.effects.switched.has_value ());
	ASSERT_FALSE (second.effects.confirmed.has_value ());
	ASSERT_EQ (fixture.initial->hash (), election.ballot ().winner ()->hash ());

	// Publishing the fork admits it with that weight
	auto const published = election.publish (fork, /* cached tally */ 0, epoch + 1s);
	ASSERT_EQ (nano::election_ballot::insert_outcome::inserted, published.outcome.value ());
	ASSERT_EQ (fork->hash (), published.effects.connect.value ());

	// The winner moves to it
	ASSERT_EQ (fixture.initial->hash (), published.effects.switched.value ().previous);
	ASSERT_EQ (fork->hash (), published.effects.switched.value ().winner->hash ());

	// And the election confirms it at once
	nano::vote_intent const expected{ fixture.initial->qualified_root (), fork->hash (), nano::vote_type::final };
	ASSERT_EQ (expected, published.effects.vote.value ());
	ASSERT_NE (nullptr, published.effects.process);
	ASSERT_EQ (fork->hash (), published.effects.process->hash ());
	ASSERT_EQ (fork->hash (), published.effects.confirmed.value ().winner->hash ());
	ASSERT_EQ (nano::uint128_t{ 70 }, published.effects.confirmed.value ().final_tally.number ());
	ASSERT_TRUE (published.effects.changed);
	ASSERT_EQ (nano::election_state::confirmed, election.state ());
}

/*
 * When a fork outweighs the winner the election reports the change with both blocks, and its own vote follows the new winner.
 */
TEST (election_core, winner_change)
{
	election_fixture fixture;
	auto const rep1 = fixture.rep (40);
	auto const rep2 = fixture.rep (30);
	auto const rep3 = fixture.rep (20);
	auto election = fixture.election ();
	auto const fork = fixture.block ();
	ASSERT_EQ (nano::election_ballot::insert_outcome::inserted, election.publish (fork, /* cached tally */ 0, epoch).outcome.value ());

	// The initial block leads once enough weight has voted
	ASSERT_TRUE (fixture.vote (election, rep1, first_timestamp, fixture.initial->hash ()).effects.empty ());
	ASSERT_TRUE (fixture.vote (election, rep2, first_timestamp, fork->hash ()).effects.empty ());
	ASSERT_EQ (fixture.initial->hash (), election.ballot ().winner ()->hash ());

	// The vote that puts the fork ahead reports the change, short of quorum it asks for nothing else
	auto const deciding = fixture.vote (election, rep3, first_timestamp, fork->hash ());
	ASSERT_EQ (fixture.initial->hash (), deciding.effects.switched.value ().previous);
	ASSERT_EQ (fork->hash (), deciding.effects.switched.value ().winner->hash ());
	ASSERT_FALSE (deciding.effects.vote.has_value ());
	ASSERT_FALSE (deciding.effects.confirmed.has_value ());

	// The vote of this node names the new winner
	nano::vote_intent const expected{ fixture.initial->qualified_root (), fork->hash (), nano::vote_type::normal };
	ASSERT_EQ (expected, election.voting_for ().value ());
	ASSERT_EQ (fork->hash (), election.status ().winner->hash ());
}

/*
 * An active election asks for its vote once per vote broadcast interval, on a tick or when asked directly.
 */
TEST (election_core, tick_paces_vote)
{
	election_fixture fixture;
	auto election = fixture.election ();
	election.transition_active (epoch);
	auto const interval = fixture.constants.vote_broadcast_interval;

	// The first tick asks for a vote
	ASSERT_TRUE (election.tick (epoch).effects.vote.has_value ());

	// Until the interval has passed neither a tick nor a direct request asks again
	ASSERT_FALSE (election.tick (epoch + interval - 1ms).effects.vote.has_value ());
	ASSERT_TRUE (election.broadcast_vote (epoch + interval - 1ms).empty ());

	// After it a direct request does, which again holds back the next tick
	ASSERT_TRUE (election.broadcast_vote (epoch + interval).vote.has_value ());
	ASSERT_FALSE (election.tick (epoch + interval).effects.vote.has_value ());

	// Every vote asked for is counted
	ASSERT_EQ (2, election.status ().vote_broadcast_count);
}

/*
 * The paced vote re-tallies first, so a weight that moved since the last vote changes the winner there and the vote names the new one.
 * A node that does not vote has no paced vote and therefore does not re-tally on a tick.
 */
TEST (election_core, tick_retallies_for_its_vote)
{
	election_fixture fixture;
	auto const rep1 = fixture.rep (40);
	auto const rep2 = fixture.rep (30);
	auto election = fixture.election ();
	auto const fork = fixture.block ();
	election.transition_active (epoch);
	ASSERT_EQ (nano::election_ballot::insert_outcome::inserted, election.publish (fork, /* cached tally */ 0, epoch).outcome.value ());

	// The initial block leads with the weights as they are
	fixture.vote (election, rep1, first_timestamp, fixture.initial->hash ());
	fixture.vote (election, rep2, first_timestamp, fork->hash ());
	ASSERT_EQ (fixture.initial->hash (), election.ballot ().winner ()->hash ());

	// The weight behind the fork grows without any new vote
	fixture.weights[rep2] = 60;

	// A copy of the election on a node that does not vote ticks without noticing
	auto silent = election;
	fixture.voting = false;
	auto const unnoticed = silent.tick (epoch);
	ASSERT_FALSE (unnoticed.effects.switched.has_value ());
	ASSERT_FALSE (unnoticed.effects.vote.has_value ());
	ASSERT_EQ (fixture.initial->hash (), silent.ballot ().winner ()->hash ());

	// On a voting node the tick re-tallies, reports the new winner and votes for it
	fixture.voting = true;
	auto const noticed = election.tick (epoch);
	ASSERT_EQ (fixture.initial->hash (), noticed.effects.switched.value ().previous);
	ASSERT_EQ (fork->hash (), noticed.effects.switched.value ().winner->hash ());
	nano::vote_intent const expected{ fixture.initial->qualified_root (), fork->hash (), nano::vote_type::normal };
	ASSERT_EQ (expected, noticed.effects.vote.value ());
}

/*
 * A tick never confirms. When the quorum delta drops below the final votes already recorded, the tick only turns this node's vote final;
 * the election confirms with the next vote that is counted.
 */
TEST (election_core, tick_leaves_confirming_to_votes)
{
	election_fixture fixture;
	auto const rep1 = fixture.rep (40);
	auto const rep2 = fixture.rep (10);
	auto election = fixture.election ();
	auto const hash = fixture.initial->hash ();
	election.transition_active (epoch);

	// One final vote below the quorum delta
	ASSERT_TRUE (fixture.vote (election, rep1, nano::vote::timestamp_final, hash).effects.empty ());

	// The delta drops to the weight of that vote
	fixture.quorum_delta = 40;

	// The tick sees quorum and asks for a final vote, but does not confirm
	auto const tick = election.tick (epoch);
	nano::vote_intent const expected{ fixture.initial->qualified_root (), hash, nano::vote_type::final };
	ASSERT_EQ (expected, tick.effects.vote.value ());
	ASSERT_FALSE (tick.effects.confirmed.has_value ());
	ASSERT_EQ (nano::election_state::active, election.state ());

	// A repeat of the recorded vote is a replay and does not confirm either
	auto const replay = fixture.vote (election, rep1, nano::vote::timestamp_final, hash);
	ASSERT_EQ (nano::vote_code::replay, replay.code);
	ASSERT_EQ (nano::election_state::active, election.state ());

	// The next counted vote does, whatever its own weight
	auto const next = fixture.vote (election, rep2, first_timestamp, hash);
	ASSERT_EQ (nano::vote_code::vote, next.code);
	ASSERT_EQ (hash, next.effects.confirmed.value ().winner->hash ());
	ASSERT_EQ (nano::uint128_t{ 40 }, next.effects.confirmed.value ().final_tally.number ());
	ASSERT_EQ (nano::election_state::confirmed, election.state ());
}

/*
 * Recording what went out feeds the status and the pacing: a recorded vote request is counted and holds back the next one,
 * and a recorded flood ends the first flood and lets the directed broadcast follow after its delay.
 */
TEST (election_core, records_what_went_out)
{
	election_fixture fixture;
	fixture.voting = false;
	auto election = fixture.election ();
	auto const hash = fixture.initial->hash ();
	election.transition_active (epoch);

	// A vote request and a flood are due, the directed broadcast is not
	auto const before = election.tick (epoch);
	ASSERT_TRUE (before.actions.request_votes);
	ASSERT_TRUE (before.actions.flood_block);
	ASSERT_FALSE (before.actions.directed_broadcast);
	ASSERT_EQ (0, election.status ().confirmation_request_count);

	// Once recorded as sent neither is due any more
	election.request_sent (epoch);
	election.flood_sent (hash, epoch);
	ASSERT_FALSE (election.first_flood ());
	ASSERT_EQ (1, election.status ().confirmation_request_count);
	auto const after = election.tick (epoch);
	ASSERT_FALSE (after.actions.request_votes);
	ASSERT_FALSE (after.actions.flood_block);
	ASSERT_FALSE (after.actions.snapshot.has_value ());

	// The directed broadcast follows the flood after its delay, until it is recorded too
	auto const delayed = epoch + fixture.constants.block_broadcast_delay;
	ASSERT_TRUE (election.tick (delayed).actions.directed_broadcast);
	election.broadcast_sent (hash, delayed);
	ASSERT_FALSE (election.tick (delayed).actions.directed_broadcast);
}

/*
 * Three final votes and a cancellation in every order: the election confirms exactly when the votes that reach the quorum delta come before the cancellation.
 * Whichever seals it first, it confirms at most once and asks for nothing afterwards.
 */
TEST (election_core, any_order_confirms_once)
{
	election_fixture fixture;
	std::vector<nano::account> const reps{ fixture.rep (40), fixture.rep (30), fixture.rep (20) };
	std::vector<nano::uint128_t> const weights{ 40, 30, 20 };
	auto const hash = fixture.initial->hash ();
	size_t constexpr cancel{ 3 };

	for_each_order (4, [&] (std::vector<size_t> const & order) {
		SCOPED_TRACE (testing::PrintToString (order));
		auto election = fixture.election ();

		// Apply the events in this order, noting which of them confirmed and what had voted by then
		nano::uint128_t voted{ 0 };
		size_t confirmations{ 0 };
		for (auto const event : order)
		{
			bool const was_sealed = election.sealed ();
			nano::election_effects effects;
			if (event == cancel)
			{
				effects = election.cancel (epoch);
			}
			else
			{
				effects = fixture.vote (election, reps[event], nano::vote::timestamp_final, hash).effects;
				if (!was_sealed)
				{
					voted += weights[event];
				}
			}

			// A sealed election asks for nothing
			if (was_sealed)
			{
				ASSERT_TRUE (effects.empty ());
			}

			// A confirmation reports the final weight that had voted by then and asks for the winner to be processed
			if (effects.confirmed)
			{
				++confirmations;
				ASSERT_EQ (voted, effects.confirmed.value ().final_tally.number ());
				ASSERT_NE (nullptr, effects.process);
				ASSERT_EQ (hash, effects.process->hash ());
				ASSERT_TRUE (effects.vote.has_value ());
			}
		}

		// The two heaviest votes reach the delta, so the election confirms when both come before the cancellation
		auto const position = [&order] (size_t event) {
			return std::find (order.begin (), order.end (), event) - order.begin ();
		};
		bool const expected = position (0) < position (cancel) && position (1) < position (cancel);
		ASSERT_EQ (expected ? size_t{ 1 } : size_t{ 0 }, confirmations);
		ASSERT_EQ (expected ? nano::election_state::confirmed : nano::election_state::cancelled, election.state ());
	});
}

/*
 * Two forks published and four votes among held and unheld hashes in every order: after every event the routes the election asked for
 * are its held blocks plus the unheld hashes its current votes name, never more and never less.
 */
TEST (election_core, any_order_routes_follow_ballot)
{
	election_fixture fixture;
	fixture.quorum_delta = 1000;
	auto const rep1 = fixture.rep (10);
	auto const rep2 = fixture.rep (10);
	auto const rep3 = fixture.rep (10);
	auto const fork1 = fixture.block ();
	auto const fork2 = fixture.block ();
	nano::block_hash const unpublished{ 1 };

	for_each_order (6, [&] (std::vector<size_t> const & order) {
		SCOPED_TRACE (testing::PrintToString (order));
		auto election = fixture.election ();

		// The owner routes the initial block when it starts the election
		std::set<nano::block_hash> routes{ fixture.initial->hash () };

		for (auto const event : order)
		{
			nano::election_effects effects;
			switch (event)
			{
				case 0:
					effects = election.publish (fork1, /* cached tally */ 0, epoch).effects;
					break;
				case 1:
					effects = election.publish (fork2, /* cached tally */ 0, epoch).effects;
					break;
				case 2:
					effects = fixture.vote (election, rep1, first_timestamp, fork1->hash ()).effects;
					break;
				case 3:
					// Moves the first representative from the first fork to the second, or comes first and makes its other vote a replay
					effects = fixture.vote (election, rep1, nano::vote::timestamp_final, fork2->hash ()).effects;
					break;
				case 4:
					effects = fixture.vote (election, rep2, first_timestamp, fork2->hash ()).effects;
					break;
				case 5:
					effects = fixture.vote (election, rep3, first_timestamp, unpublished).effects;
					break;
			}
			apply_routes (routes, effects);
			ASSERT_EQ (expected_routes (election), routes);
		}

		// Whatever the order, both forks end up held and the unpublished hash stays routed for its vote
		ASSERT_EQ ((std::set<nano::block_hash>{ fixture.initial->hash (), fork1->hash (), fork2->hash (), unpublished }), routes);
	});
}

/*
 * A full ballot makes publishing a two step affair: the fork is rejected, its cached weight is looked up, and it is submitted again.
 * Two final votes that confirm the election are merged into those two steps in every way that keeps each pair in order.
 * The fork is admitted exactly when the election is still open at the second step, and a sealed election asks for nothing.
 */
TEST (election_core, publish_steps_interleaved_with_votes)
{
	election_fixture fixture;
	auto const rep1 = fixture.rep (40);
	auto const rep2 = fixture.rep (30);
	auto const hash = fixture.initial->hash ();
	auto const extra = fixture.block ();

	// Positions of the two publish steps among the four events, the votes take the other two in order
	struct placement
	{
		size_t first_step;
		size_t second_step;
	};
	std::vector<placement> const placements{ { 0, 1 }, { 0, 2 }, { 0, 3 }, { 1, 2 }, { 1, 3 }, { 2, 3 } };

	for (auto const & placement : placements)
	{
		SCOPED_TRACE (testing::PrintToString (std::vector<size_t>{ placement.first_step, placement.second_step }));
		auto election = fixture.election ();
		while (election.ballot ().block_count () < nano::election_ballot::default_max_blocks)
		{
			ASSERT_EQ (nano::election_ballot::insert_outcome::inserted, election.publish (fixture.block (), /* cached tally */ 0, epoch).outcome.value ());
		}

		bool retry{ false };
		bool open_at_second_step{ false };
		size_t votes{ 0 };
		nano::election_publish_result second;
		for (size_t position = 0; position < 4; ++position)
		{
			if (position == placement.first_step)
			{
				// Without cached weight the fork is rejected while the election is open, which is what makes the owner look the weight up
				auto const first = election.publish (extra, /* cached tally */ 0, epoch);
				retry = first.outcome == nano::election_ballot::insert_outcome::rejected;
				ASSERT_EQ (!election.sealed (), retry);
			}
			else if (position == placement.second_step)
			{
				open_at_second_step = !election.sealed ();
				if (retry)
				{
					second = election.publish (extra, /* cached tally */ 1, epoch);
				}
			}
			else
			{
				fixture.vote (election, votes == 0 ? rep1 : rep2, nano::vote::timestamp_final, hash);
				++votes;
			}
		}

		// The votes confirm the election whatever happens around them
		ASSERT_EQ (nano::election_state::confirmed, election.state ());

		// The fork is held exactly when the election was open at the second step
		ASSERT_EQ (open_at_second_step, election.ballot ().contains_block (extra->hash ()));
		if (open_at_second_step)
		{
			ASSERT_EQ (nano::election_ballot::insert_outcome::replaced, second.outcome.value ());
			ASSERT_EQ (extra->hash (), second.effects.connect.value ());
			ASSERT_NE (nullptr, second.effects.unfilter);
		}
		else
		{
			// A step that found the election sealed asked for nothing, the fork is neither routed nor let through the filter
			ASSERT_FALSE (second.outcome.has_value ());
			ASSERT_TRUE (second.effects.empty ());
		}
	}
}

/*
 * Random walks: long sequences of votes, blocks, ticks, transitions and changes to the weights, the quorum delta and the voting flag, at advancing times.
 * After every event the walk checks what must hold in any order:
 * - the effects match what changed: a winner change, a confirmation and a state or behavior change are each reported exactly when they happen
 * - a vote the election asks for is the vote it reports as its own, and it never asks for one on a node that does not vote
 * - votes and blocks ask for this node's vote once, when quorum is first reached
 * - the routes asked for are the held blocks plus the unheld hashes that current votes name
 * - a sealed election keeps its votes, its blocks and its winner, confirms at most once and asks for nothing but a vote or a tick
 * - an election past its time to live expires in the first event that would tally, with its record as it was
 */
TEST (election_core, random_walks)
{
	size_t constexpr walks{ 200 };
	size_t constexpr events{ 300 };

	// What the walks got to see, they would prove little without reaching these
	size_t winner_changes{ 0 };
	size_t quorum_confirmations{ 0 };
	size_t expiries{ 0 };
	size_t rejections{ 0 };
	size_t evictions{ 0 };
	size_t released_routes{ 0 };

	for (size_t walk = 0; walk < walks && !testing::Test::HasFailure (); ++walk)
	{
		SCOPED_TRACE ("walk " + std::to_string (walk));
		std::mt19937_64 rng{ walk };
		auto const roll = [&rng] (size_t bound) {
			return static_cast<size_t> (rng () % bound);
		};

		// Five representatives and more forks than the ballot holds, so that it fills up and has to evict
		election_fixture fixture;
		std::vector<nano::account> reps;
		for (size_t index = 0; index < 5; ++index)
		{
			reps.push_back (fixture.rep (10 + roll (40)));
		}
		std::vector<std::shared_ptr<nano::block>> blocks{ fixture.initial };
		for (size_t index = 0; index < nano::election_ballot::default_max_blocks + 4; ++index)
		{
			blocks.push_back (fixture.block ());
		}
		fixture.quorum_delta = 60 + roll (60);

		std::vector<nano::election_behavior> const behaviors{ nano::election_behavior::manual, nano::election_behavior::priority, nano::election_behavior::hinted, nano::election_behavior::optimistic };
		std::vector<uint64_t> const timestamps{ first_timestamp, second_timestamp, third_timestamp, nano::vote::timestamp_final };
		std::vector<std::chrono::milliseconds> const steps{ 0ms, 1ms, 50ms, 1s, 3s };

		auto now = epoch;
		auto election = fixture.election (behaviors[roll (behaviors.size ())], now);
		std::set<nano::block_hash> routes{ fixture.initial->hash () };
		size_t confirmations{ 0 };
		size_t quorum_votes{ 0 };

		for (size_t step = 0; step < events && !testing::Test::HasFailure (); ++step)
		{
			SCOPED_TRACE ("step " + std::to_string (step));

			// Time mostly advances in small steps, so that an election lives through many events, with a rare leap towards its time to live
			now += roll (100) == 0 ? 2min : steps[roll (steps.size ())];

			// What the election looks like before the event
			auto const state_before = election.state ();
			auto const behavior_before = election.behavior ();
			auto const winner_before = election.ballot ().winner ()->hash ();
			auto const votes_before = recorded_votes (election);
			auto const blocks_before = election.ballot ().block_hashes ();
			bool const sealed_before = election.sealed ();

			// Whether the election, started at the epoch, has outlived the time to live of its behavior
			bool const long_lived = behavior_before == nano::election_behavior::manual || behavior_before == nano::election_behavior::priority;
			bool const overdue = now - epoch > (long_lived ? fixture.constants.time_to_live : fixture.constants.time_to_live_hinted);

			// One random event
			nano::election_effects effects;
			std::optional<nano::election_actions> actions;
			auto const kind = roll (1000);
			if (kind < 500)
			{
				// Most votes go to the initial block and two forks, so that weight gathers and quorum is within reach
				auto const & hash = blocks[roll (10) < 6 ? roll (3) : roll (blocks.size ())]->hash ();
				auto const source = roll (4) == 0 ? nano::vote_source::cache : nano::vote_source::live;
				effects = election.vote (reps[roll (reps.size ())], timestamps[roll (timestamps.size ())], hash, source, nano::rep_tier::tier_3, now).effects;
			}
			else if (kind < 700)
			{
				auto const published = election.publish (blocks[roll (blocks.size ())], /* cached tally */ roll (3) == 0 ? 100 : 0, now);
				effects = published.effects;

				// An admitted block asks for its route, a rejected or evicted one to be let through the filter again
				bool const admitted = published.outcome == nano::election_ballot::insert_outcome::inserted || published.outcome == nano::election_ballot::insert_outcome::replaced;
				bool const dropped = published.outcome == nano::election_ballot::insert_outcome::rejected || published.outcome == nano::election_ballot::insert_outcome::replaced;
				ASSERT_EQ (admitted, effects.connect.has_value ());
				ASSERT_EQ (dropped, effects.unfilter != nullptr);
				if (effects.unfilter)
				{
					ASSERT_FALSE (election.ballot ().contains_block (effects.unfilter->hash ()));
				}
				rejections += published.outcome == nano::election_ballot::insert_outcome::rejected ? 1 : 0;
				evictions += published.outcome == nano::election_ballot::insert_outcome::replaced ? 1 : 0;
			}
			else if (kind < 840)
			{
				auto const ticked = election.tick (now);
				effects = ticked.effects;
				actions = ticked.actions;
			}
			else if (kind < 870)
			{
				effects = election.broadcast_vote (now);
			}
			else if (kind < 890)
			{
				effects = election.transition_active (now);
			}
			else if (kind < 910)
			{
				effects = election.transition_priority ();
			}
			else if (kind < 911)
			{
				effects = election.cancel (now);
			}
			else if (kind < 912)
			{
				effects = election.confirm (now);
			}
			else if (kind < 930)
			{
				election.request_sent (now);
				election.flood_sent (election.ballot ().winner ()->hash (), now);
				election.broadcast_sent (election.ballot ().winner ()->hash (), now);
			}
			else if (kind < 970)
			{
				fixture.weights[reps[roll (reps.size ())]] = roll (60);
			}
			else if (kind < 990)
			{
				fixture.quorum_delta = 40 + roll (80);
			}
			else
			{
				fixture.voting = !fixture.voting;
			}

			auto const winner_after = election.ballot ().winner ()->hash ();

			// A winner change is reported exactly when the winner moved, with the block it moved from
			ASSERT_EQ (winner_before != winner_after, effects.switched.has_value ());
			winner_changes += effects.switched ? 1 : 0;
			if (effects.switched)
			{
				ASSERT_EQ (winner_before, effects.switched.value ().previous);
				ASSERT_EQ (winner_after, effects.switched.value ().winner->hash ());
			}

			// A confirmation is reported exactly when the election became confirmed, and only that asks for the winner to be processed
			bool const became_confirmed = state_before != nano::election_state::confirmed && election.state () == nano::election_state::confirmed;
			ASSERT_EQ (became_confirmed, effects.confirmed.has_value ());
			if (effects.confirmed)
			{
				++confirmations;
				ASSERT_EQ (winner_after, effects.confirmed.value ().winner->hash ());
			}
			// A vote or a block that confirms asks for the winner to be processed again, a forced confirmation does not
			bool const vote_or_block = kind < 700;
			ASSERT_EQ (vote_or_block && effects.confirmed.has_value (), effects.process != nullptr);
			if (effects.process)
			{
				ASSERT_EQ (winner_after, effects.process->hash ());
				++quorum_confirmations;
			}
			ASSERT_LE (confirmations, size_t{ 1 });

			// A vote or a block asks for this node's vote only when quorum is first reached, once per election
			if (vote_or_block && effects.vote)
			{
				++quorum_votes;
			}
			ASSERT_LE (quorum_votes, size_t{ 1 });

			// A change is reported exactly when the state or the behavior moved
			ASSERT_EQ (state_before != election.state () || behavior_before != election.behavior (), effects.changed);

			// A vote the election asks for is the vote it reports as its own
			if (effects.vote)
			{
				ASSERT_TRUE (fixture.voting);
				ASSERT_EQ (election.voting_for ().value (), effects.vote.value ());
			}

			// An expiry is reported exactly when the election expired
			bool const expired_now = state_before != nano::election_state::expired_unconfirmed && election.state () == nano::election_state::expired_unconfirmed;
			ASSERT_EQ (expired_now, effects.expired);

			// A vote, a block, a tick and a vote broadcast find an overdue election first: it expires with its record as it was
			bool const tallies = kind < 870;
			if (overdue && !sealed_before && tallies)
			{
				ASSERT_TRUE (effects.expired);
				ASSERT_EQ (votes_before, recorded_votes (election));
				ASSERT_EQ (blocks_before, election.ballot ().block_hashes ());
				ASSERT_EQ (winner_before, winner_after);
			}

			// The routes asked for follow the ballot
			apply_routes (routes, effects);
			ASSERT_EQ (expected_routes (election), routes);
			released_routes += effects.disconnect ? 1 : 0;
			expiries += expired_now ? 1 : 0;

			// A tick hands out a snapshot of the current winner exactly when something is due, and asks for the cleanup exactly when the election is sealed
			if (actions)
			{
				bool const due = actions.value ().flood_block || actions.value ().directed_broadcast || actions.value ().request_votes;
				ASSERT_EQ (due, actions.value ().snapshot.has_value ());
				if (actions.value ().snapshot)
				{
					ASSERT_EQ (winner_after, actions.value ().snapshot.value ().winner->hash ());
				}
				ASSERT_EQ (election.sealed (), actions.value ().cleanup);
			}

			// The status agrees with the ballot
			ASSERT_EQ (election.ballot ().block_count (), election.status ().block_count);
			ASSERT_EQ (election.ballot ().voter_count (), election.status ().voter_count);
			ASSERT_EQ (winner_after, election.status ().winner->hash ());

			// A sealed election stays sealed, keeps its record and asks for nothing but a vote or a tick
			if (sealed_before)
			{
				ASSERT_TRUE (election.sealed ());
				ASSERT_EQ (votes_before, recorded_votes (election));
				ASSERT_EQ (blocks_before, election.ballot ().block_hashes ());
				ASSERT_EQ (winner_before, winner_after);
				ASSERT_FALSE (effects.connect.has_value ());
				ASSERT_FALSE (effects.disconnect.has_value ());
				ASSERT_EQ (nullptr, effects.unfilter);
				ASSERT_EQ (nullptr, effects.process);
				ASSERT_FALSE (effects.confirmed.has_value ());
				ASSERT_FALSE (effects.expired);
			}

			// An election sealed without a decision reports no vote of its own, and the event that left it so asked for none
			if (election.sealed () && !election.confirmed ())
			{
				ASSERT_FALSE (election.voting_for ().has_value ());
				ASSERT_FALSE (effects.vote.has_value ());
			}
		}
	}

	// Every kind of outcome came up many times
	ASSERT_GT (winner_changes, size_t{ 0 });
	ASSERT_GT (quorum_confirmations, size_t{ 0 });
	ASSERT_GT (expiries, size_t{ 0 });
	ASSERT_GT (rejections, size_t{ 0 });
	ASSERT_GT (evictions, size_t{ 0 });
	ASSERT_GT (released_routes, size_t{ 0 });
}

/*
 * A node that stops voting while its paced vote re-tallies asks for no vote. The wallets refresh their representatives on their own thread, so the answer can change between the check and the vote.
 * The vote that never went out leaves the pacing alone, so once the node votes again its vote is due at once.
 */
TEST (election_core, voting_stops_during_retally)
{
	election_fixture fixture;

	// Every tally reads the quorum delta, so with the switch on the next tally turns voting off
	bool stop_voting_in_tally{ false };
	fixture.queries.quorum_delta_query = [&fixture, &stop_voting_in_tally] () {
		if (stop_voting_in_tally)
		{
			fixture.voting = false;
		}
		return fixture.quorum_delta;
	};
	auto election = fixture.election ();
	election.transition_active (epoch);

	// The node votes when the broadcast checks, and no longer once the re-tally has run
	stop_voting_in_tally = true;
	ASSERT_TRUE (election.broadcast_vote (epoch).empty ());
	ASSERT_EQ (0, election.status ().vote_broadcast_count);

	// Voting again at the same moment, the vote is due: pacing did not count the one that never went out
	stop_voting_in_tally = false;
	fixture.voting = true;
	auto const effects = election.broadcast_vote (epoch);
	ASSERT_TRUE (effects.vote.has_value ());
	ASSERT_EQ (fixture.initial->hash (), effects.vote.value ().hash);
	ASSERT_EQ (nano::vote_type::normal, effects.vote.value ().type);
	ASSERT_EQ (1, election.status ().vote_broadcast_count);
}

/*
 * An election past its time to live expires in the first event that finds it so, before that event counts anything.
 * A vote that would confirm it is answered as unknown, a block is not admitted, no vote is cast and nothing is sent.
 * Reaching the time to live is not enough, and a confirmed election is past expiring.
 */
TEST (election_core, overdue_expires_before_tally)
{
	election_fixture fixture;
	auto const rep = fixture.rep (100);
	auto const hash = fixture.initial->hash ();
	auto const fork = fixture.block ();
	auto const overdue = epoch + fixture.constants.time_to_live + 1ms;

	// A final vote that would confirm finds the election overdue: it expires without counting the vote
	auto by_vote = fixture.election ();
	auto const vote = fixture.vote (by_vote, rep, nano::vote::timestamp_final, hash, overdue);
	ASSERT_EQ (nano::vote_code::indeterminate, vote.code);
	ASSERT_TRUE (vote.effects.expired);
	ASSERT_TRUE (vote.effects.changed);
	ASSERT_FALSE (vote.effects.confirmed.has_value ());
	ASSERT_FALSE (vote.effects.vote.has_value ());
	ASSERT_EQ (nano::election_state::expired_unconfirmed, by_vote.state ());
	ASSERT_EQ (overdue, by_vote.state_start ());
	ASSERT_EQ (0, by_vote.ballot ().voter_count ());

	// The tick that follows reports no second expiry and only asks for the cleanup
	auto const later = by_vote.tick (overdue);
	ASSERT_TRUE (later.actions.cleanup);
	ASSERT_TRUE (later.effects.empty ());

	// A block finds the election overdue: it expires without admitting the block
	auto by_block = fixture.election ();
	auto const published = by_block.publish (fork, /* cached tally */ 0, overdue);
	ASSERT_FALSE (published.outcome.has_value ());
	ASSERT_TRUE (published.effects.expired);
	ASSERT_TRUE (published.effects.changed);
	ASSERT_FALSE (published.effects.connect.has_value ());
	ASSERT_EQ (nullptr, published.effects.unfilter);
	ASSERT_EQ (nano::election_state::expired_unconfirmed, by_block.state ());
	ASSERT_FALSE (by_block.ballot ().contains_block (fork->hash ()));

	// A vote broadcast finds the election overdue: it expires without asking for a vote
	auto by_broadcast = fixture.election ();
	by_broadcast.transition_active (epoch);
	auto const broadcast = by_broadcast.broadcast_vote (overdue);
	ASSERT_TRUE (broadcast.expired);
	ASSERT_FALSE (broadcast.vote.has_value ());
	ASSERT_EQ (nano::election_state::expired_unconfirmed, by_broadcast.state ());

	// A tick finds the election overdue: it expires without voting or sending anything and asks for the cleanup
	auto by_tick = fixture.election ();
	by_tick.transition_active (epoch);
	auto const tick = by_tick.tick (overdue);
	ASSERT_TRUE (tick.effects.expired);
	ASSERT_FALSE (tick.effects.vote.has_value ());
	ASSERT_FALSE (tick.actions.flood_block);
	ASSERT_FALSE (tick.actions.request_votes);
	ASSERT_FALSE (tick.actions.snapshot.has_value ());
	ASSERT_TRUE (tick.actions.cleanup);
	ASSERT_EQ (nano::election_state::expired_unconfirmed, by_tick.state ());

	// At its time to live exactly an election still counts the vote and confirms
	auto current = fixture.election ();
	auto const counted = fixture.vote (current, rep, nano::vote::timestamp_final, hash, epoch + fixture.constants.time_to_live);
	ASSERT_EQ (nano::vote_code::vote, counted.code);
	ASSERT_FALSE (counted.effects.expired);
	ASSERT_EQ (nano::election_state::confirmed, current.state ());

	// A confirmed election does not expire, however late an event reaches it
	auto const late = fixture.vote (current, rep, nano::vote::timestamp_final, hash, overdue);
	ASSERT_EQ (nano::vote_code::late, late.code);
	ASSERT_TRUE (late.effects.empty ());
	ASSERT_EQ (nano::election_state::confirmed, current.state ());
}
