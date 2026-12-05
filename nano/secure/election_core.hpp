#pragma once

#include <nano/lib/numbers.hpp>
#include <nano/lib/numbers_templ.hpp>
#include <nano/lib/stats_enums.hpp>
#include <nano/secure/election_ballot.hpp>
#include <nano/secure/election_behavior.hpp>
#include <nano/secure/election_pacing.hpp>
#include <nano/secure/election_status.hpp>
#include <nano/secure/fwd.hpp>
#include <nano/secure/vote.hpp>
#include <nano/secure/voting_policy.hpp>

#include <chrono>
#include <functional>
#include <memory>
#include <optional>
#include <string_view>

namespace nano
{
/** Point-in-time view of election state needed to solicit votes and broadcast the winner */
struct election_snapshot final
{
	nano::qualified_root qualified_root;
	std::shared_ptr<nano::block> winner;
	bool quorum; // Vote quorum was reached, only final votes are of interest
	nano::election_ballot::vote_map votes;
};

/** Outbound actions requested by an election when ticked, performed by the active elections loop */
struct election_actions final
{
	// Snapshot of the election state, present whenever a flood, directed broadcast or vote request is due
	std::optional<nano::election_snapshot> snapshot;
	// Flood the current winner block to random peers
	bool flood_block{ false };
	// Send the current winner block to the reps that still lack a vote, once its flood had time to spread
	bool broadcast_block{ false };
	// Solicit votes from representatives
	bool request_votes{ false };
	// Election is finished and should be erased from the active set
	bool cleanup{ false };
};

/** What an election asks of its owner once an event was applied to it; the election has only changed its own state */
struct election_effects final
{
	// The winner moved to another fork
	struct winner_change final
	{
		nano::block_hash previous; // Winner before the change
		std::shared_ptr<nano::block> winner; // Winner now

		bool operator== (winner_change const &) const = default;
	};

	// Route votes for this hash to the election
	std::optional<nano::block_hash> connect;

	// Stop routing votes for this hash to the election
	std::optional<nano::block_hash> disconnect;

	// Erase this block from the network filter so that it can be received again
	std::shared_ptr<nano::block> unfilter;

	// The winner changed, the new one has to be forced into the ledger
	std::optional<winner_change> switched;

	// Cast this vote
	std::optional<nano::vote_intent> vote;

	// The winner reached final vote quorum, process it again in case it was rolled back meanwhile
	std::shared_ptr<nano::block> process;

	// The election confirmed with this status, which like every status of the core has no wall-clock end; record it and cement the winner
	std::optional<nano::election_status> confirmed;

	// The election outlived its time to live without a decision
	bool expired{ false };

	// The state or the behavior changed, tick the election again without waiting for its turn
	bool changed{ false };

	// Whether the election asks for nothing
	bool empty () const;

	bool operator== (nano::election_effects const &) const = default;
};

enum class election_state
{
	passive, // only listening for incoming votes
	active, // actively request confirmations
	confirmed, // decided; the record is sealed, the winner block may still be re-broadcast
	expired_unconfirmed,
	cancelled,
};

std::string_view to_string (election_state);
nano::stat::detail to_stat_detail (election_state);

/** What an election reads from its surroundings while it decides; weights and the quorum threshold come with the electorate of each tick */
struct election_queries final
{
	// Whether this node casts votes
	std::function<bool ()> voting_query;
};

/** What a vote led to */
struct election_vote_result final
{
	nano::vote_code code; // What became of the vote
	nano::election_effects effects; // What the election asks for, the vote is not tallied before the next tick
};

/** What a published block led to */
struct election_publish_result final
{
	std::optional<nano::election_ballot::insert_outcome> outcome; // What became of the block, nothing if the election is sealed
	nano::election_effects effects; // What the election asks for
};

/** What a tick led to */
struct election_tick_result final
{
	nano::election_actions actions; // Outbound actions that are due
	nano::election_effects effects; // What the election asks for
	bool deferred{ false }; // The election holds the vote of a rep with weight that the electorate lacks, so it tallied and sent nothing and waits for its next tick
};

/**
 * The state machine of a single election: its lifecycle, its ballot, the pacing of what it sends and the vote this node casts in it.
 * Holds no lock, reads no clock and reaches no other component: time is passed in, weights and the quorum threshold come with the electorate of each tick, and every event returns what the election asks for instead of acting on it.
 * Votes and blocks are only recorded as they arrive; the tick tallies them, so however many votes a round brings the election weighs them once, all against one electorate.
 * A tick whose electorate lacks a representative with weight that the election holds a vote of tallies nothing and leaves everything to the next tick, which comes with a newer electorate.
 * A sequence of events is therefore fully determined by its inputs, so votes, blocks, ticks and transitions can be played against it in any order and at any time.
 * Locking and carrying out the effects are the responsibility of the owning election.
 *
 * Invariants:
 * - A sealed election, one that confirmed, expired or was cancelled, never changes its ballot, its winner or its last round again.
 * - An election confirms at most once, and reports the confirmation in the effects of the event that caused it.
 * - An election sealed without a decision asks for no vote from then on.
 * - An election past its time to live expires in the first event that finds it so, before a tick tallies, so no tally counts votes older than that.
 */
class election_core final
{
public:
	// The block becomes the first winner; the constants and the queries have to outlive the election
	election_core (std::shared_ptr<nano::block> const & block, nano::election_behavior, nano::election_constants const &, nano::election_queries const &, std::chrono::steady_clock::time_point now);

public: // Events
	// Record a representative's vote for the next tick to tally
	// A sealed election records nothing and answers late once confirmed, indeterminate otherwise
	nano::election_vote_result vote (nano::account const & representative, uint64_t timestamp, nano::block_hash const &, std::chrono::steady_clock::time_point now);

	// Submit a competing fork block for the next tick to tally
	// `cached_tally` is vote weight observed for the block outside the election, which only a full ballot weighs
	nano::election_publish_result publish (std::shared_ptr<nano::block> const &, nano::uint128_t cached_tally, std::chrono::steady_clock::time_point now);

	// Advance the state machine: expire, tally the recorded votes against the electorate and decide, leave the passive state, pace the vote and the outbound actions
	// A live election that holds the vote of a rep with weight outside the electorate only expires if overdue and defers the rest to its next tick
	nano::election_tick_result tick (nano::electorate_snapshot const &, std::chrono::steady_clock::time_point now);

	// Ask for a vote for the current winner if one is due
	nano::election_effects broadcast_vote (std::chrono::steady_clock::time_point now);

	// Leave the passive state ahead of its time, reports a change if it did
	nano::election_effects transition_active (std::chrono::steady_clock::time_point now);
	// Take the priority behavior unless the election is priority or manual already, reports a change if it did
	nano::election_effects transition_priority ();
	// Cancel the election unless it is sealed already
	nano::election_effects cancel (std::chrono::steady_clock::time_point now);
	// Confirm the current winner whatever its quorum, a sealed election stays as it is
	nano::election_effects confirm (std::chrono::steady_clock::time_point now);

	// Record a vote request that went out
	void request_sent (std::chrono::steady_clock::time_point now);
	// Record a flood of the given winner block
	void flood_sent (nano::block_hash const & winner, std::chrono::steady_clock::time_point now);
	// Record a directed broadcast of the given winner block
	void broadcast_sent (nano::block_hash const & winner, std::chrono::steady_clock::time_point now);

public: // Queries
	nano::election_state state () const;
	nano::election_behavior behavior () const;

	// Whether the election reached confirmation
	bool confirmed () const;
	// Whether the election expired without confirming
	bool failed () const;
	// Whether the election reached a terminal state: the record is sealed and the ballot no longer changes
	bool sealed () const;

	// The vote this node casts in the election now, nothing while the node does not vote or once the election ended without a decision
	std::optional<nano::vote_intent> voting_for () const;

	// Summary of the election, the wall-clock time of its end is left for the owner to stamp
	nano::election_status status () const;
	// The status joined with copies of the ballot's votes, blocks and tally
	nano::election_extended_status extended_status () const;

	// Votes and blocks of the election
	nano::election_ballot const & ballot () const;

	// When the election entered its current state
	std::chrono::steady_clock::time_point state_start () const;
	// Whether no flood of a winner was recorded yet
	bool first_flood () const;

private:
	// Whether an election in the first state may move to the second
	bool valid_change (nano::election_state, nano::election_state) const;
	// Move to the given state if the current one allows it and report the change, returns whether the election moved
	bool transition (nano::election_state, nano::election_effects &, std::chrono::steady_clock::time_point now);
	// Expire a live election that outlived its time to live, called by every event before it tallies
	void expire_if_overdue (nano::election_effects &, std::chrono::steady_clock::time_point now);

	// Tally the ballot against the electorate and report a winner switch, nothing if the ballot cannot be tallied against it
	std::optional<nano::election_ballot::round> evaluate (nano::electorate_snapshot const &, nano::election_effects &);
	// Tally a live election, cast the final vote at the first quorum and confirm the winner once final vote quorum is met
	// Returns false if the election could not be tallied against the electorate, a sealed election needs no tally
	bool confirm_if_quorum (nano::electorate_snapshot const &, bool voting, nano::election_effects &, std::chrono::steady_clock::time_point now);
	// Transition into the confirmed state and report the confirmation, a sealed election stays as it is
	void confirm_once (nano::election_effects &, std::chrono::steady_clock::time_point now);
	// Ask for a vote for the current winner if one is due, final if reached quorum or already confirmed
	void vote_if_due (bool voting, nano::election_effects &, std::chrono::steady_clock::time_point now);
	// The vote the election stands for whether or not this node votes: its winner, final once it reached quorum or confirmed
	nano::vote_intent intent () const;
	// The vote the election casts given whether the node votes, nothing once it ended without a decision
	std::optional<nano::vote_intent> vote_for (bool voting) const;

	// Snapshot for vote solicitation and winner broadcasts
	nano::election_snapshot snapshot () const;
	// Maximum lifetime by election behavior before the election expires
	std::chrono::milliseconds time_to_live () const;
	// Time the election had run for at the given time
	std::chrono::milliseconds duration (std::chrono::steady_clock::time_point) const;

private: // Dependencies
	nano::election_constants const & constants;
	nano::election_queries const & queries;

private:
	nano::qualified_root const qualified_root;
	std::chrono::steady_clock::time_point const start;

	nano::election_state state_m{ nano::election_state::passive };
	std::chrono::steady_clock::time_point state_start_m;
	nano::election_behavior behavior_m;

	// Paces outbound votes, winner block broadcasts and confirmation requests
	nano::election_pacing pacing;

	// Vote and block bookkeeping, owns the current winner
	nano::election_ballot ballot_m;

	// Result of the last ballot evaluation; the tallies keep status reads cheap, and it becomes the frozen round of a sealed election
	nano::election_ballot::round last_round;

	// Set once a tally shows quorum for the winner, never cleared
	bool is_quorum{ false };

	// Votes this node broadcast for the winner
	unsigned vote_broadcast_count{ 0 };
};
}
