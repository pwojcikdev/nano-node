#pragma once

#include <nano/lib/id_dispenser.hpp>
#include <nano/lib/locks.hpp>
#include <nano/lib/numbers.hpp>
#include <nano/lib/numbers_templ.hpp>
#include <nano/node/fwd.hpp>
#include <nano/secure/common.hpp>
#include <nano/secure/election_ballot.hpp>
#include <nano/secure/election_core.hpp>
#include <nano/secure/election_status.hpp>
#include <nano/secure/voting_policy.hpp>

#include <chrono>
#include <functional>
#include <memory>
#include <optional>
#include <unordered_map>

namespace nano
{
/**
 * How elections reach the rest of the node: what they read to decide and where their decisions go.
 * One host serves every election of a node, and a test can hand an election a host of its own to script or watch it.
 */
struct election_host final
{
	nano::network_params const & network_params;
	nano::stats & stats;
	nano::logger & logger;

	// What an election reads while it decides
	nano::election_queries queries;

	// Vote weight cached for a block that no election holds, read without the election's mutex
	std::function<nano::uint128_t (nano::block_hash const &)> cached_tally_query;

	// Carries out what the election asked for, called with the election's mutex held and never with empty effects
	std::function<void (std::shared_ptr<nano::election> const &, nano::election_effects const &)> perform;
};

/**
 * An election as the rest of the node sees it: a nano::election_core behind a mutex.
 * Every call reads the clock, applies the event to the core, logs and counts it, and hands what the core asked for to the host before the mutex is released.
 */
class election final : public std::enable_shared_from_this<election>
{
	nano::id_t const id{ nano::next_id () }; // Track individual objects when tracing

public: // State transitions
	// Advance the election state machine and return the outbound actions that are due
	nano::election_actions tick (std::chrono::steady_clock::time_point now);

	// Broadcast a vote for the current winner via the vote generator, if one is due
	void broadcast_vote ();

	// Record a successful confirmation request round
	void request_sent ();
	// Record a flood of the given winner block the block rebroadcaster took
	void flood_sent (nano::block_hash const & winner);
	// Record a directed broadcast of the given winner block that reached at least one rep
	void broadcast_sent (nano::block_hash const & winner);

	bool transition_active ();
	bool transition_priority ();

	// Outcome of a requested state change
	struct transition_result final
	{
		nano::election_state previous; // State observed before the request
		nano::election_state current; // State after the request, equal to previous when nothing changed
	};

	// Cancel the election unless it is already sealed
	transition_result cancel ();

public: // Status
	bool confirmed () const;
	bool failed () const;
	std::shared_ptr<nano::block> winner () const;
	std::chrono::milliseconds duration () const;

	// The vote this node casts in the election now, nothing while the node does not vote or once the election ended without a decision
	std::optional<nano::vote_intent> voting_for () const;

	// Copy of the current status, composed under the mutex
	nano::election_status get_status () const;
	// The status joined with copies of the ballot's votes, blocks and tally
	nano::election_extended_status get_extended_status () const;

	nano::tally_map tally () const;

public: // Interface
	election (nano::election_host const &, std::shared_ptr<nano::block> const & block, nano::election_behavior behavior, nano::bucket_index bucket = 0);

	std::shared_ptr<nano::block> find (nano::block_hash const &) const;

	/*
	 * Process vote. Internally uses cooldown to throttle non-final votes, set by the representative's tier
	 * If the election reaches consensus, it will be confirmed
	 */
	nano::vote_code vote (nano::account const & representative, uint64_t timestamp, nano::block_hash const & block_hash, nano::vote_source, nano::rep_tier = nano::rep_tier::none);

	// Submit a competing fork block; returns whether it was newly admitted to the ballot
	bool publish (std::shared_ptr<nano::block> const & block);

	std::chrono::steady_clock::time_point get_election_start () const
	{
		return election_start;
	}
	std::chrono::steady_clock::time_point get_state_start () const
	{
		nano::lock_guard<nano::mutex> guard{ mutex };
		return core.state_start ();
	}

private: // Dependencies
	nano::election_host const & host;

public: // Information
	uint64_t const height;
	nano::root const root;
	nano::qualified_root const qualified_root;
	nano::account const account;
	nano::bucket_index const bucket;

	std::vector<nano::vote_with_weight_info> votes_with_weight () const;
	nano::election_behavior behavior () const;
	nano::election_state state () const;

	// All recorded votes by representative
	std::unordered_map<nano::account, nano::vote_info> votes () const;
	// All held blocks by hash
	nano::election_ballot::block_map blocks () const;
	// Hashes of the held blocks
	nano::election_ballot::hash_list blocks_hashes () const;
	// Whether a block with the given hash is held
	bool contains_block (nano::block_hash const &) const;

	size_t voter_count () const;
	size_t block_count () const;

private:
	// The core's status with the wall-clock end of the election, the single place where the public status copy is derived
	nano::election_status status_locked () const;
	// Extend the composed status with copies of the ballot's votes, blocks and tally
	nano::election_extended_status extended_status_locked () const;
	// Time the election has run for as of the given time
	std::chrono::milliseconds duration (std::chrono::steady_clock::time_point now) const;

	// Whether a block published now would be weighed against the held ones, which is when its cached tally is worth looking up
	bool needs_cached_tally (nano::block_hash const &) const;

	// Log what an event asked for and hand it to the host, with the mutex held
	void perform (nano::election_effects const &, std::chrono::steady_clock::time_point now);
	// Count and trace the vote a paced broadcast asked for
	void log_vote_broadcast (nano::vote_intent const &) const;

private:
	std::chrono::steady_clock::time_point const election_start;

	// The election itself, every access holds the mutex
	nano::election_core core;

	// Wall-clock time the election reached confirmation, unset while unconfirmed
	std::chrono::system_clock::time_point election_end{};

	mutable nano::mutex mutex;

public: // Logging
	void operator() (nano::object_stream &) const;

public: // Only used in tests
	void force_confirm ();
};
}
