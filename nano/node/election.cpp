#include <nano/lib/blocks.hpp>
#include <nano/lib/logging.hpp>
#include <nano/lib/stats.hpp>
#include <nano/node/election.hpp>
#include <nano/node/rep_tiers.hpp>
#include <nano/secure/election_behavior.hpp>
#include <nano/secure/network_params.hpp>
#include <nano/secure/vote.hpp>

/*
 * election
 */

nano::election::election (nano::election_host const & host_a, std::shared_ptr<nano::block> const & block_a, nano::election_behavior election_behavior_a, nano::bucket_index bucket_a) :
	host (host_a),
	height (block_a->sideband ().height),
	root (block_a->root ()),
	qualified_root (block_a->qualified_root ()),
	account (block_a->account ()),
	bucket (bucket_a),
	election_start{ std::chrono::steady_clock::now () },
	core{ block_a, election_behavior_a, host_a.network_params.election, host_a.queries, election_start }
{
}

void nano::election::perform (nano::election_effects effects, std::chrono::steady_clock::time_point now)
{
	debug_assert (!mutex.try_lock ());

	// Most events ask for nothing
	if (effects.empty ())
	{
		return;
	}

	if (effects.switched)
	{
		auto const & change = effects.switched.value ();

		host.logger.debug (nano::log::type::election, "Winning fork changed from {} to {} for root: {} (behavior: {}, state: {}, voters: {}, blocks: {}, duration: {}ms)",
		change.previous,
		change.winner->hash (),
		qualified_root,
		to_string (core.behavior ()),
		to_string (core.state ()),
		core.ballot ().voter_count (),
		core.ballot ().block_count (),
		duration (now).count ());
	}

	if (effects.confirmed)
	{
		// The core keeps to the steady clock, the wall-clock time of the confirmation is stamped here
		election_end = std::chrono::system_clock::now ();
		effects.confirmed.value ().election_end = election_end;

		auto const & status_l = effects.confirmed.value ();

		host.stats.inc (nano::stat::type::election, nano::stat::detail::confirm_once);

		// The extended status copies the votes and blocks and tallies them, so it is only built when tracing can emit it
		if constexpr (nano::is_tracing_enabled ())
		{
			host.logger.trace (nano::log::type::election, nano::log::detail::election_confirmed,
			nano::log::arg{ "id", id },
			nano::log::arg{ "qualified_root", qualified_root },
			nano::log::arg{ "status", extended_status_locked () });
		}

		host.logger.debug (nano::log::type::election, "Election confirmed with winner: {} (behavior: {}, state: {}, voters: {}, blocks: {}, duration: {}ms, confirmation requests: {})",
		status_l.winner->hash (),
		to_string (core.behavior ()),
		to_string (core.state ()),
		status_l.voter_count,
		status_l.block_count,
		status_l.election_duration.count (),
		status_l.confirmation_request_count);
	}

	if (effects.expired)
	{
		// The extended status copies the votes and blocks and tallies them, so it is only built when tracing can emit it
		if constexpr (nano::is_tracing_enabled ())
		{
			host.logger.trace (nano::log::type::election, nano::log::detail::election_expired,
			nano::log::arg{ "id", id },
			nano::log::arg{ "qualified_root", qualified_root },
			nano::log::arg{ "status", extended_status_locked () });
		}
	}

	host.perform (shared_from_this (), effects);
}

void nano::election::log_vote_broadcast (nano::vote_intent const & intent) const
{
	debug_assert (!mutex.try_lock ());

	bool const is_final = intent.type == nano::vote_type::final;

	host.stats.inc (nano::stat::type::election, nano::stat::detail::broadcast_vote);
	host.stats.inc (nano::stat::type::election, is_final ? nano::stat::detail::broadcast_vote_final : nano::stat::detail::broadcast_vote_normal);

	host.logger.trace (nano::log::type::election, nano::log::detail::broadcast_vote,
	nano::log::arg{ "id", id },
	nano::log::arg{ "qualified_root", qualified_root },
	nano::log::arg{ "winner", core.ballot ().winner () },
	nano::log::arg{ "type", is_final ? "final" : "normal" });
}

void nano::election::request_sent ()
{
	nano::lock_guard<nano::mutex> guard{ mutex };
	auto const now = std::chrono::steady_clock::now ();

	core.request_sent (now);

	host.stats.inc (nano::stat::type::election, nano::stat::detail::confirmation_request);
	host.logger.debug (nano::log::type::election, "Sent confirmation request for root: {} (behavior: {}, state: {}, voters: {}, blocks: {}, duration: {}ms, confirmation requests: {})",
	qualified_root,
	to_string (core.behavior ()),
	to_string (core.state ()),
	core.ballot ().voter_count (),
	core.ballot ().block_count (),
	duration (now).count (),
	core.status ().confirmation_request_count);
}

bool nano::election::transition_priority ()
{
	nano::lock_guard<nano::mutex> guard{ mutex };
	auto const now = std::chrono::steady_clock::now ();

	auto const previous_behavior = core.behavior ();
	auto const effects = core.transition_priority ();
	if (!effects.changed)
	{
		return false;
	}

	host.logger.debug (nano::log::type::election, "Transitioned election behavior to priority from {} for root: {} (duration: {}ms)",
	to_string (previous_behavior),
	qualified_root,
	duration (now).count ());

	perform (effects, now);

	return true;
}

bool nano::election::transition_active ()
{
	nano::lock_guard<nano::mutex> guard{ mutex };
	auto const now = std::chrono::steady_clock::now ();

	auto const effects = core.transition_active (now);
	perform (effects, now);

	return effects.changed;
}

nano::election::transition_result nano::election::cancel ()
{
	nano::lock_guard<nano::mutex> guard{ mutex };
	auto const now = std::chrono::steady_clock::now ();

	auto const previous = core.state ();
	auto const effects = core.cancel (now);
	perform (effects, now);

	return { .previous = previous, .current = core.state () };
}

bool nano::election::confirmed () const
{
	nano::lock_guard<nano::mutex> guard{ mutex };
	return core.confirmed ();
}

bool nano::election::failed () const
{
	nano::lock_guard<nano::mutex> guard{ mutex };
	return core.failed ();
}

void nano::election::flood_sent (nano::block_hash const & winner)
{
	nano::lock_guard<nano::mutex> guard{ mutex };
	auto const now = std::chrono::steady_clock::now ();

	bool const initial = core.first_flood ();
	core.flood_sent (winner, now);

	host.stats.inc (nano::stat::type::election, initial ? nano::stat::detail::broadcast_block_initial : nano::stat::detail::broadcast_block_repeat);

	host.logger.debug (nano::log::type::election, "Flooded current winner: {} for root: {} (behavior: {}, state: {}, voters: {}, blocks: {}, duration: {}ms)",
	winner,
	qualified_root,
	to_string (core.behavior ()),
	to_string (core.state ()),
	core.ballot ().voter_count (),
	core.ballot ().block_count (),
	duration (now).count ());
}

void nano::election::broadcast_sent (nano::block_hash const & winner)
{
	nano::lock_guard<nano::mutex> guard{ mutex };
	auto const now = std::chrono::steady_clock::now ();

	core.broadcast_sent (winner, now);

	host.logger.debug (nano::log::type::election, "Sent current winner to reps: {} for root: {} (behavior: {}, state: {}, voters: {}, blocks: {}, duration: {}ms)",
	winner,
	qualified_root,
	to_string (core.behavior ()),
	to_string (core.state ()),
	core.ballot ().voter_count (),
	core.ballot ().block_count (),
	duration (now).count ());
}

nano::election_status nano::election::status_locked () const
{
	debug_assert (!mutex.try_lock ());

	auto status = core.status ();
	status.election_end = election_end;
	return status;
}

nano::election_status nano::election::get_status () const
{
	nano::lock_guard<nano::mutex> guard{ mutex };
	return status_locked ();
}

nano::election_actions nano::election::tick (std::chrono::steady_clock::time_point now)
{
	nano::lock_guard<nano::mutex> guard{ mutex };

	auto const result = core.tick (now);

	// The paced broadcast is the only vote a tick asks for
	if (result.effects.vote)
	{
		log_vote_broadcast (result.effects.vote.value ());
	}

	perform (result.effects, now);

	return result.actions;
}

nano::tally_map nano::election::tally () const
{
	nano::lock_guard<nano::mutex> guard{ mutex };
	return core.ballot ().tally ();
}

std::shared_ptr<nano::block> nano::election::find (nano::block_hash const & hash_a) const
{
	nano::lock_guard<nano::mutex> guard{ mutex };
	return core.ballot ().find_block (hash_a);
}

nano::vote_code nano::election::vote (nano::account const & representative, uint64_t timestamp, nano::block_hash const & block_hash, nano::vote_source source, nano::rep_tier tier)
{
	nano::lock_guard<nano::mutex> guard{ mutex };
	auto const now = std::chrono::steady_clock::now ();

	auto const result = core.vote (representative, timestamp, block_hash, source, tier, now);

	if (result.code == nano::vote_code::vote)
	{
		host.stats.inc (nano::stat::type::election, nano::stat::detail::vote);
		host.stats.inc (nano::stat::type::election_vote, to_stat_detail (source));

		host.logger.trace (nano::log::type::election, nano::log::detail::vote_processed,
		nano::log::arg{ "id", id },
		nano::log::arg{ "qualified_root", qualified_root },
		nano::log::arg{ "representative", representative },
		nano::log::arg{ "hash", block_hash },
		nano::log::arg{ "final", nano::vote::is_final_timestamp (timestamp) },
		nano::log::arg{ "timestamp", timestamp },
		nano::log::arg{ "vote_source", source },
		nano::log::arg{ "tier", tier });

		host.logger.debug (nano::log::type::election, "Vote received for hash: {} from: {} for root: {} (final: {}, tier: {}, source: {})",
		block_hash,
		representative,
		qualified_root,
		nano::vote::is_final_timestamp (timestamp),
		to_string (tier),
		to_string (source));
	}

	// A vote that was not counted still asks for something when it found the election overdue
	perform (result.effects, now);

	return result.code;
}

bool nano::election::publish (std::shared_ptr<nano::block> const & block)
{
	nano::unique_lock<nano::mutex> lock{ mutex };

	// Only a full ballot weighs a new block, so the vote cache scan and the weight lookups are paid only then, without holding the election mutex
	nano::uint128_t cached_tally{ 0 };
	if (needs_cached_tally (block->hash ()))
	{
		lock.unlock ();

		cached_tally = host.cached_tally_query (block->hash ());

		lock.lock ();
	}

	auto const now = std::chrono::steady_clock::now ();

	// The election may have moved on during the lookup, the core decides by what it holds now
	auto const result = core.publish (block, cached_tally, now);

	perform (result.effects, now);

	bool const admitted = result.outcome == nano::election_ballot::insert_outcome::inserted || result.outcome == nano::election_ballot::insert_outcome::replaced;
	return admitted;
}

bool nano::election::needs_cached_tally (nano::block_hash const & hash) const
{
	debug_assert (!mutex.try_lock ());

	// A sealed election admits nothing
	if (core.sealed ())
	{
		return false;
	}

	// A block the ballot holds is only refreshed
	if (core.ballot ().contains_block (hash))
	{
		return false;
	}

	// A ballot with room admits a new block without weighing it
	return core.ballot ().full ();
}

nano::election_extended_status nano::election::get_extended_status () const
{
	nano::lock_guard<nano::mutex> guard{ mutex };
	return extended_status_locked ();
}

nano::election_extended_status nano::election::extended_status_locked () const
{
	debug_assert (!mutex.try_lock ());

	auto result = core.extended_status ();
	result.status.election_end = election_end;
	return result;
}

std::shared_ptr<nano::block> nano::election::winner () const
{
	nano::lock_guard<nano::mutex> guard{ mutex };
	return core.ballot ().winner ();
}

std::chrono::milliseconds nano::election::duration () const
{
	return duration (std::chrono::steady_clock::now ());
}

std::chrono::milliseconds nano::election::duration (std::chrono::steady_clock::time_point now) const
{
	return std::chrono::duration_cast<std::chrono::milliseconds> (now - election_start);
}

std::optional<nano::vote_intent> nano::election::voting_for () const
{
	nano::lock_guard<nano::mutex> guard{ mutex };
	return core.voting_for ();
}

void nano::election::broadcast_vote ()
{
	nano::lock_guard<nano::mutex> guard{ mutex };
	auto const now = std::chrono::steady_clock::now ();

	auto const effects = core.broadcast_vote (now);

	if (effects.vote)
	{
		log_vote_broadcast (effects.vote.value ());
	}

	perform (effects, now);
}

void nano::election::force_confirm ()
{
	release_assert (host.network_params.network.is_dev_network ());
	nano::lock_guard<nano::mutex> guard{ mutex };
	auto const now = std::chrono::steady_clock::now ();

	auto const effects = core.confirm (now);

	if (!effects.confirmed)
	{
		host.stats.inc (nano::stat::type::election, nano::stat::detail::confirm_once_failed);
	}

	perform (effects, now);
}

nano::election_ballot::hash_list nano::election::blocks_hashes () const
{
	nano::lock_guard<nano::mutex> guard{ mutex };
	return core.ballot ().block_hashes ();
}

nano::election_ballot::block_map nano::election::blocks () const
{
	nano::lock_guard<nano::mutex> guard{ mutex };
	return core.ballot ().blocks ();
}

std::unordered_map<nano::account, nano::vote_info> nano::election::votes () const
{
	nano::lock_guard<nano::mutex> guard{ mutex };
	auto const votes = core.ballot ().votes ();
	return { votes.begin (), votes.end () };
}

std::vector<nano::vote_with_weight_info> nano::election::votes_with_weight () const
{
	nano::lock_guard<nano::mutex> guard{ mutex };
	return core.ballot ().votes_with_weight ();
}

nano::election_behavior nano::election::behavior () const
{
	nano::lock_guard<nano::mutex> guard{ mutex };
	return core.behavior ();
}

nano::election_state nano::election::state () const
{
	nano::lock_guard<nano::mutex> guard{ mutex };
	return core.state ();
}

bool nano::election::contains_block (nano::block_hash const & hash) const
{
	nano::lock_guard<nano::mutex> guard{ mutex };
	return core.ballot ().contains_block (hash);
}

size_t nano::election::voter_count () const
{
	nano::lock_guard<nano::mutex> guard{ mutex };
	return core.ballot ().voter_count ();
}

size_t nano::election::block_count () const
{
	nano::lock_guard<nano::mutex> guard{ mutex };
	return core.ballot ().block_count ();
}

void nano::election::operator() (nano::object_stream & obs) const
{
	obs.write ("id", id);
	obs.write ("qualified_root", qualified_root);
	obs.write ("height", height);
	obs.write ("status", get_extended_status ());
}
