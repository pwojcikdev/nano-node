#include <nano/lib/blockbuilders.hpp>
#include <nano/lib/blocks.hpp>
#include <nano/lib/utility.hpp>
#include <nano/secure/election_core.hpp>
#include <nano/secure/network_params.hpp>
#include <nano/secure/rep_tiers.hpp>
#include <nano/secure/vote.hpp>
#include <nano/test_common/election_network.hpp>

#include <boost/container/small_vector.hpp>

#include <algorithm>
#include <chrono>
#include <limits>
#include <random>
#include <span>
#include <sstream>
#include <unordered_map>
#include <unordered_set>
#include <utility>

namespace
{
using step = nano::test::election_network::step;
using step_kind = nano::test::election_network::step_kind;
using trace = nano::test::election_network::trace;
using findings = nano::test::election_network::findings;

// Stands for no block
size_t constexpr none{ std::numeric_limits<size_t>::max () };

// A vote on its way to a node
struct vote_message final
{
	size_t to;
	size_t voter;
	uint64_t timestamp;
	size_t block;

	auto operator<=> (vote_message const &) const = default;
};

// A vote the vote cache of a node keeps for a block
struct cached_vote final
{
	size_t block;
	size_t voter;
	uint64_t timestamp;
};

// Identifies a state by everything that decides how it goes on
struct digest final
{
	uint64_t first{ 0xcbf29ce484222325ULL };
	uint64_t second{ 0x9e3779b97f4a7c15ULL };

	void add (uint64_t value)
	{
		first = (first ^ value) * 0x100000001b3ULL;
		first ^= first >> 31;
		second = (second + value) * 0xff51afd7ed558ccdULL;
		second ^= second >> 29;
	}

	bool operator== (digest const &) const = default;
};

struct digest_hash final
{
	size_t operator() (digest const & value) const
	{
		return value.first;
	}
};

// A node: the election and what the node keeps around it
struct node_state final
{
	// The election of the root, missing until the node holds a block
	std::optional<nano::election_core> election;
	// Blocks whose votes are routed to the election, one bit per block
	uint32_t routes{ 0 };
	std::chrono::steady_clock::time_point now{};

	// Block the ledger holds at the root
	size_t ledger{ none };
	// Position among the ledger views of the scenario
	size_t view{ 0 };
	bool cemented{ false };

	// Block the node's final vote is on record for, kept for good
	size_t final_record{ none };
	bool final_sent{ false };
	// Non-final votes cast and the block of the latest
	unsigned normal_votes{ 0 };
	size_t last_normal{ none };

	// Votes the election asked for that the vote generator has yet to handle
	size_t pending_normal{ none };
	size_t pending_final{ none };
	// Winners the block processor has yet to put into the ledger
	boost::container::small_vector<size_t, 4> forced;

	// Blocks that arrived, one bit per block
	uint32_t received{ 0 };
	// Fork cache: blocks processed as forks, read when an election starts
	boost::container::small_vector<size_t, 4> forks;
	// Vote cache, in order of arrival
	boost::container::small_vector<cached_vote, 8> cache;

	// Whether the election reached quorum once, mirrors a flag the election keeps to itself
	bool quorum_seen{ false };
	// Blocks the node's elections asked a final vote for, one bit per block
	uint32_t asked_final{ 0 };
	// Re-evaluations so far, each needs a timestamp of its own
	uint64_t refreshes{ 0 };
	// Times the node restarted its election because the network was stuck
	unsigned restarts{ 0 };

	// Identifies the node as it is, set whenever a step changed it
	digest id;
};

// The whole network at one moment; a step copies the one node it changes and shares the others
struct world final
{
	std::vector<std::shared_ptr<node_state const>> nodes;
	// Votes in flight, sorted
	boost::container::small_vector<vote_message, 16> network;
	// Outside votes already handed out, by position in the menu and node, sorted
	boost::container::small_vector<std::pair<size_t, size_t>, 8> handed;
	unsigned expiries{ 0 };
	// Whether a node was held back by the bound on its non-final votes
	bool truncated{ false };
};

// What a step does to the node it happens at and what that node sends out, worked out from the node alone
struct step_result final
{
	// The node afterwards
	std::shared_ptr<node_state const> node;
	// Votes the node broadcast, by timestamp and block
	boost::container::small_vector<std::pair<uint64_t, size_t>, 2> votes;
	// Voters whose votes in flight to the node below a timestamp turned into replays
	boost::container::small_vector<std::pair<size_t, uint64_t>, 2> superseded;
	// Whether the node's election confirmed
	bool confirmed{ false };
	// Whether the node was held back by the bound on its non-final votes
	bool truncated{ false };
	// Whether the node's election asked the voters for their votes
	bool requested{ false };
};

uint32_t mask (size_t block)
{
	return block == none ? 0u : (1u << block);
}
}

/*
 * election_network::impl
 */

class nano::test::election_network::impl final
{
public:
	explicit impl (nano::test::election_scenario const & config_a) :
		config{ config_a },
		honest{ config_a.weights.size () - config_a.outside },
		node_count{ honest + config_a.observers }
	{
		release_assert (config.outside <= config.weights.size ());
		release_assert (config.forks > 0 && config.forks <= 16);

		// Forks of one root, numbered by ascending hash
		nano::block_builder builder;
		for (size_t index = 0; index < config.forks; ++index)
		{
			blocks.push_back (builder.send ()
							  .previous (nano::block_hash{ 1 })
							  .destination (nano::account{ index + 1 })
							  .balance (0)
							  .sign_zero ()
							  .work (0)
							  .build ());
		}
		std::sort (blocks.begin (), blocks.end (), [] (auto const & lhs, auto const & rhs) {
			return lhs->hash () < rhs->hash ();
		});

		for (size_t voter = 0; voter < config.weights.size (); ++voter)
		{
			accounts.push_back (nano::account{ voter + 1 });
			online += config.weights[voter];
		}

		// Elections end only through the expire step
		constants.time_to_live = std::chrono::hours{ 24 * 365 };

		// Every election reads the weights of the node that is being stepped
		queries.reserve (node_count);
		for (size_t node = 0; node < node_count; ++node)
		{
			queries.push_back ({
			.weight_query = [this] (std::span<nano::account const> reps, std::span<nano::uint128_t> result) {
				for (size_t index = 0; index < reps.size (); ++index)
				{
					result[index] = weight (*current, voter_of (reps[index]));
				} },
			.quorum_delta_query = [this] () { return config.quorum_delta; },
			.voting_query = [this, node] () { return node < honest; },
			});
		}
	}

	// The elections hold on to the queries, which capture this object
	impl (impl const &) = delete;

public: // States and steps
	// The state before the first step
	world start ()
	{
		world result;
		for (size_t index = 0; index < node_count; ++index)
		{
			auto node = std::make_shared<node_state> ();
			node->id = identify (*node);
			result.nodes.push_back (std::move (node));
		}

		for (size_t index = 0; index < config.arrivals.size (); ++index)
		{
			for (auto const block : config.arrivals[index])
			{
				apply (result, { step_kind::block, index, block });
			}
		}

		return result;
	}

	// The steps a state allows, in a fixed order
	std::vector<step> enabled (world const & w) const
	{
		std::vector<step> result;
		for (size_t index = 0; index < node_count; ++index)
		{
			auto const & node = *w.nodes[index];
			bool const decided = is_decided (node);
			bool const live = node.election && !node.election.value ().sealed ();

			for (size_t block = 0; block < blocks.size () && !decided; ++block)
			{
				if ((node.received & mask (block)) == 0)
				{
					result.push_back ({ step_kind::block, index, block });
				}
			}
			if (!node.forced.empty ())
			{
				result.push_back ({ step_kind::force, index });
			}
			if (node.pending_final != none)
			{
				result.push_back ({ step_kind::final_vote, index });
			}
			if (node.pending_normal != none)
			{
				result.push_back ({ step_kind::normal_vote, index });
			}
			if (live)
			{
				result.push_back ({ step_kind::tick, index });
			}
			if (live && w.expiries < config.expiries)
			{
				result.push_back ({ step_kind::expire, index });
			}
			if (!decided && node.view + 1 < config.views)
			{
				result.push_back ({ step_kind::shift, index });
			}
		}

		for (auto const & message : w.network)
		{
			result.push_back ({ step_kind::vote, message.to, message.block, message.voter, message.timestamp });
		}

		for (size_t entry = 0; entry < config.menu.size (); ++entry)
		{
			for (size_t index = 0; index < node_count; ++index)
			{
				std::pair<size_t, size_t> const key{ entry, index };
				bool const handed = std::binary_search (w.handed.begin (), w.handed.end (), key);
				if (!handed && !is_decided (*w.nodes[index]))
				{
					auto const & vote = config.menu[entry];
					result.push_back ({ step_kind::outside, index, vote.block, vote.voter, menu_timestamp (entry) });
				}
			}
		}

		return result;
	}

	// Takes one step
	void apply (world & w, step const & taken)
	{
		auto const index = taken.node;

		// What the step itself uses up
		switch (taken.kind)
		{
			case step_kind::vote:
			{
				vote_message const message{ index, taken.voter, taken.timestamp, taken.block };
				w.network.erase (std::remove (w.network.begin (), w.network.end (), message), w.network.end ());
			}
			break;
			case step_kind::outside:
			{
				for (size_t entry = 0; entry < config.menu.size (); ++entry)
				{
					auto const & vote = config.menu[entry];
					if (vote.voter == taken.voter && vote.block == taken.block && menu_timestamp (entry) == taken.timestamp)
					{
						std::pair<size_t, size_t> const key{ entry, index };
						auto const position = std::lower_bound (w.handed.begin (), w.handed.end (), key);
						if (position == w.handed.end () || *position != key)
						{
							w.handed.insert (position, key);
						}
					}
				}
			}
			break;
			case step_kind::expire:
			{
				// A restart of a stuck network counts against the node, any other against the scenario
				if (config.restarts == 0)
				{
					++w.expiries;
				}
			}
			break;
			default:
				break;
		}

		// Only the node the step happens at changes
		auto const & result = advance (w.nodes[index], taken);
		w.nodes[index] = result.node;

		// Its votes go out to every node that is still deciding, its own included when it counts them in a step of their own
		for (auto const & vote : result.votes)
		{
			for (size_t to = 0; to < node_count; ++to)
			{
				bool const own = to == index;
				if (!is_decided (*w.nodes[to]) && (!own || gapped (index)))
				{
					vote_message const message{ to, index, vote.first, vote.second };
					auto const position = std::lower_bound (w.network.begin (), w.network.end (), message);
					if (position == w.network.end () || *position != message)
					{
						w.network.insert (position, message);
					}
				}
			}
		}

		// Votes on their way to the node that can no longer change it are dropped
		for (auto const & entry : result.superseded)
		{
			w.network.erase (std::remove_if (w.network.begin (), w.network.end (), [index, &entry] (auto const & message) { return message.to == index && message.voter == entry.first && message.timestamp < entry.second; }), w.network.end ());
		}
		if (result.confirmed)
		{
			w.network.erase (std::remove_if (w.network.begin (), w.network.end (), [index] (auto const & message) { return message.to == index; }), w.network.end ());
		}

		w.truncated = w.truncated || result.truncated;

		// A voter that is asked answers with the final vote it gave, or with one for the block it cemented
		bool const asking = result.requested && !is_decided (*w.nodes[index]);
		for (size_t voter = 0; asking && voter < honest; ++voter)
		{
			auto const & asked = *w.nodes[voter];
			auto const answer = asked.final_record != none ? asked.final_record : (asked.cemented ? asked.ledger : none);
			bool const news = voter != index && answer != none && !holds_final (*w.nodes[index], voter, answer);
			if (news)
			{
				vote_message const message{ index, voter, nano::vote::timestamp_final, answer };
				auto const position = std::lower_bound (w.network.begin (), w.network.end (), message);
				if (position == w.network.end () || *position != message)
				{
					w.network.insert (position, message);
				}
			}
		}
	}

	// What a step does to a node; a node in the same condition takes the same step the same way, so each is worked out once
	step_result const & advance (std::shared_ptr<node_state const> const & before, step const & taken)
	{
		auto key = before->id;
		key.add (taken.node);
		key.add (static_cast<uint64_t> (taken.kind));
		key.add (taken.block);
		key.add (taken.voter);
		key.add (taken.timestamp);
		if (auto const existing = memo.find (key); existing != memo.end ())
		{
			return existing->second;
		}

		step_result out;
		auto fresh = std::make_shared<node_state> (*before);
		auto & node = *fresh;
		auto const index = taken.node;
		current = &node;

		// A tick always lets time pass; anything else does too unless votes are meant to bunch up
		if (!config.throttle || taken.kind == step_kind::tick)
		{
			node.now += constants.vote_broadcast_interval;
		}

		switch (taken.kind)
		{
			case step_kind::block:
			{
				receive (out, node, index, taken.block);
			}
			break;
			case step_kind::vote:
			case step_kind::outside:
			{
				deliver (out, node, index, taken.voter, taken.timestamp, taken.block, nano::vote_source::live);
			}
			break;
			case step_kind::normal_vote:
			{
				generate_normal (out, node, index);
			}
			break;
			case step_kind::final_vote:
			{
				generate_final (out, node, index);
			}
			break;
			case step_kind::force:
			{
				force (out, node, index);
			}
			break;
			case step_kind::tick:
			{
				tick (out, node, index);
			}
			break;
			case step_kind::expire:
			{
				// The election is erased and the scheduler starts another one for the block the ledger holds
				node.election.reset ();
				node.routes = 0;
				if (config.restarts > 0)
				{
					++node.restarts;
				}
				begin (out, node, index);
			}
			break;
			case step_kind::shift:
			{
				++node.view;
			}
			break;
		}

		node.id = identify (node);
		current = nullptr;
		out.node = std::move (fresh);

		return memo.emplace (key, std::move (out)).first->second;
	}

	// Everything about a state that decides how it goes on, and nothing else
	digest fingerprint (world const & w) const
	{
		digest result;
		for (auto const & node : w.nodes)
		{
			result.add (node->id.first);
			result.add (node->id.second);
		}

		result.add (w.network.size ());
		for (auto const & message : w.network)
		{
			result.add (message.to);
			result.add (message.voter);
			result.add (message.timestamp);
			result.add (message.block);
		}

		result.add (w.handed.size ());
		for (auto const & entry : w.handed)
		{
			result.add (entry.first);
			result.add (entry.second);
		}

		result.add (w.expiries);
		result.add (w.truncated);

		return result;
	}

public: // What can be said about a state
	// The block a node confirmed, if it did
	std::optional<size_t> confirmed (node_state const & node) const
	{
		if (is_decided (node))
		{
			return index_of (node.election.value ().ballot ().winner ()->hash ());
		}
		return std::nullopt;
	}

	// Whether two nodes confirmed different blocks
	bool disagreement (world const & w) const
	{
		std::optional<size_t> decided;
		for (auto const & node : w.nodes)
		{
			auto const block = confirmed (*node);
			if (block && decided && block.value () != decided.value ())
			{
				return true;
			}
			if (block)
			{
				decided = block;
			}
		}
		return false;
	}

	// Whether the final votes honest voters have on record name more than one block
	bool split (world const & w) const
	{
		size_t recorded{ none };
		for (size_t index = 0; index < honest; ++index)
		{
			auto const block = w.nodes[index]->final_record;
			if (block != none && recorded != none && block != recorded)
			{
				return true;
			}
			if (block != none)
			{
				recorded = block;
			}
		}
		return false;
	}

	// Whether the elections of one node asked for final votes for more than one block
	bool two_finals (world const & w) const
	{
		return std::any_of (w.nodes.begin (), w.nodes.end (), [] (auto const & node) {
			return (node->asked_final & (node->asked_final - 1)) != 0;
		});
	}

	// Whether every node confirmed
	bool settled (world const & w) const
	{
		return std::all_of (w.nodes.begin (), w.nodes.end (), [this] (auto const & node) {
			return is_decided (*node);
		});
	}

	// The steps among the given ones that change the state
	std::vector<step> moving (world const & w, std::vector<step> const & steps)
	{
		std::vector<step> result;
		auto const id = fingerprint (w);
		for (auto const & candidate : steps)
		{
			world next{ w };
			apply (next, candidate);
			if (fingerprint (next) != id)
			{
				result.push_back (candidate);
			}
		}
		return result;
	}

	// The restarts left to a network that is stuck: one per node whose election still runs
	std::vector<step> rescues (world const & w) const
	{
		std::vector<step> result;
		for (size_t index = 0; index < node_count; ++index)
		{
			auto const & node = *w.nodes[index];
			bool const live = node.election && !node.election.value ().sealed ();
			if (live && node.restarts < config.restarts)
			{
				result.push_back ({ step_kind::expire, index });
			}
		}
		return result;
	}

	// Whether no step changes the state, short of a restart
	bool quiet (world const & w)
	{
		return moving (w, enabled (w)).empty ();
	}

	// Whether nothing changes the state any more, a restart of a stuck election included
	bool ended (world const & w)
	{
		return quiet (w) && moving (w, rescues (w)).empty ();
	}

	// Whether the state is an end with a node that never confirms, for no lack of votes it was allowed to cast
	bool dead_end (world const & w)
	{
		return !settled (w) && !w.truncated && ended (w);
	}

public: // Interleavings
	findings explore (size_t limit)
	{
		findings result;

		struct frame final
		{
			world state;
			digest id;
			std::vector<step> steps;
			size_t next{ 0 };
			bool moved{ false };
			bool rescued{ false };
		};

		std::unordered_set<digest, digest_hash> visited;
		std::vector<frame> stack;
		trace path;

		{
			auto first = start ();
			auto const id = fingerprint (first);
			visited.insert (id);
			note (result, first, path);
			auto steps = enabled (first);
			stack.push_back ({ std::move (first), id, std::move (steps) });
			result.states = 1;
		}

		while (!stack.empty ())
		{
			auto & top = stack.back ();

			// Every step of this state was tried
			if (top.next == top.steps.size ())
			{
				// A network that is stuck gets its restarts before it counts as an end
				if (!top.moved && !top.rescued)
				{
					top.rescued = true;
					top.steps = rescues (top.state);
					top.next = 0;
					continue;
				}

				if (!top.moved)
				{
					conclude (result, top.state, path);
				}
				stack.pop_back ();
				if (!path.empty ())
				{
					path.pop_back ();
				}
				continue;
			}

			auto const taken = top.steps[top.next++];
			world next{ top.state };
			apply (next, taken);
			auto const id = fingerprint (next);

			// A step that changes nothing leads nowhere
			if (id == top.id)
			{
				continue;
			}
			top.moved = true;

			if (!visited.insert (id).second)
			{
				continue;
			}

			++result.states;
			path.push_back (taken);
			note (result, next, path);

			if (result.states >= limit)
			{
				result.complete = false;
				break;
			}

			auto steps = enabled (next);
			stack.push_back ({ std::move (next), id, std::move (steps) });
		}

		shorten (result);
		return result;
	}

	findings walk (uint64_t seeds, size_t max_steps)
	{
		findings result;
		for (uint64_t seed = 0; seed < seeds; ++seed)
		{
			std::mt19937_64 rng{ seed };
			auto w = start ();
			trace path;
			bool over{ false };

			for (size_t count = 0; count < max_steps && !over; ++count)
			{
				// Any step that changes the state is as likely as any other, a stuck network gets its restarts
				auto steps = moving (w, enabled (w));
				if (steps.empty ())
				{
					steps = moving (w, rescues (w));
				}

				if (steps.empty ())
				{
					over = true;
				}
				else
				{
					auto const taken = steps[rng () % steps.size ()];
					apply (w, taken);
					path.push_back (taken);
				}
			}

			++result.states;
			note (result, w, path);
			if (over)
			{
				conclude (result, w, path);
			}
			else
			{
				result.complete = false;
			}
		}

		shorten (result);
		return result;
	}

	// The state a trace leads to, nothing if one of its steps is not allowed where it stands
	std::optional<world> replay (trace const & steps)
	{
		auto w = start ();
		for (auto const & taken : steps)
		{
			auto const allowed = enabled (w);
			bool const regular = std::find (allowed.begin (), allowed.end (), taken) != allowed.end ();
			if (!regular)
			{
				// A restart is only for a network that is stuck
				auto const restarts = rescues (w);
				bool const rescue = std::find (restarts.begin (), restarts.end (), taken) != restarts.end ();
				if (!rescue || !quiet (w))
				{
					return std::nullopt;
				}
			}
			apply (w, taken);
		}
		return w;
	}

	std::string narrate (trace const & steps)
	{
		std::ostringstream out;
		out << "\n";
		auto w = start ();
		size_t number{ 0 };
		for (auto const & taken : steps)
		{
			apply (w, taken);
			out << "  " << ++number << ". " << describe (taken) << "  =>  " << summary (*w.nodes[taken.node], taken.node) << "\n";
		}
		out << "  end:\n";
		for (size_t index = 0; index < node_count; ++index)
		{
			out << "    " << summary (*w.nodes[index], index) << "\n";
		}
		return out.str ();
	}

private: // What a node does
	void receive (step_result & out, node_state & node, size_t index, size_t block)
	{
		node.received |= mask (block);

		if (node.ledger == none)
		{
			// The first block at the root goes into the ledger and the scheduler starts its election
			node.ledger = block;
			begin (out, node, index);
		}
		else if (node.ledger != block)
		{
			// Any other block is a fork: cached, and published to the election
			remember_fork (node, block);
			if (node.election && !node.election.value ().sealed () && publish (out, node, index, block))
			{
				replay_cache (out, node, index, block);
			}
		}
	}

	// Starts the election of the block the ledger holds, the way the node inserts one
	void begin (step_result & out, node_state & node, size_t index)
	{
		node.election.emplace (blocks[node.ledger], nano::election_behavior::priority, constants, queries[index], node.now);
		node.routes = mask (node.ledger);
		node.quorum_seen = false;
		auto & election = node.election.value ();

		// Without cached votes for its block the election skips the passive phase
		bool const cached = std::any_of (node.cache.begin (), node.cache.end (), [&node] (auto const & vote) {
			return vote.block == node.ledger;
		});
		if (!cached)
		{
			perform (out, node, index, election.transition_active (node.now), /* counted */ false);
		}

		// Forks seen earlier are published at once
		boost::container::small_vector<size_t, 4> admitted;
		auto const forks = node.forks;
		for (auto const fork : forks)
		{
			if (fork != node.ledger && publish (out, node, index, fork))
			{
				admitted.push_back (fork);
			}
		}

		// The node's vote is asked for
		perform (out, node, index, election.broadcast_vote (node.now), /* counted */ false);

		// The cached votes follow block by block, in the order the scenario sets
		if (!config.forks_first)
		{
			replay_cache (out, node, index, node.ledger);
		}
		for (auto const fork : admitted)
		{
			replay_cache (out, node, index, fork);
		}
		if (config.forks_first)
		{
			replay_cache (out, node, index, node.ledger);
		}
	}

	// Publishes a fork to the election the way the node does: a full ballot weighs a new block, so only then does it come with its cached weight
	bool publish (step_result & out, node_state & node, size_t index, size_t block)
	{
		auto & election = node.election.value ();
		auto const & ballot = election.ballot ();

		nano::uint128_t cached{ 0 };
		bool const weighed = ballot.full () && !ballot.contains_block (blocks[block]->hash ());
		if (weighed)
		{
			for (auto const & vote : node.cache)
			{
				if (vote.block == block)
				{
					cached += weight (node, vote.voter);
				}
			}
		}

		auto const result = election.publish (blocks[block], cached, node.now);
		perform (out, node, index, result.effects, /* counted */ true);

		return result.outcome == nano::election_ballot::insert_outcome::inserted || result.outcome == nano::election_ballot::insert_outcome::replaced;
	}

	// Hands the election the votes cached for a block
	void replay_cache (step_result & out, node_state & node, size_t index, size_t block)
	{
		auto const votes = node.cache;
		for (auto const & vote : votes)
		{
			if (vote.block == block)
			{
				deliver (out, node, index, vote.voter, vote.timestamp, block, nano::vote_source::cache);
			}
		}

		// Without a restart the cached votes of a block the election holds are never read again
		if (!restartable ())
		{
			node.cache.erase (std::remove_if (node.cache.begin (), node.cache.end (), [block] (auto const & vote) { return vote.block == block; }), node.cache.end ());
		}
	}

	// Routes a vote the way the vote router does: to the election if the block is routed, into the cache for an election that starts later
	void deliver (step_result & out, node_state & node, size_t index, size_t voter, uint64_t timestamp, size_t block, nano::vote_source source)
	{
		// Only votes of principal representatives are routed
		auto const tier = nano::calculate_rep_tier (weight (node, voter), online);
		if (tier == nano::rep_tier::none)
		{
			return;
		}

		auto code = nano::vote_code::indeterminate;
		if (node.election && (node.routes & mask (block)) != 0)
		{
			auto const result = node.election.value ().vote (accounts[voter], timestamp, blocks[block]->hash (), source, tier, node.now);
			code = result.code;
			perform (out, node, index, result.effects, /* counted */ true);
		}

		// Votes of this voter that rank below a counted one would only be replays here
		if (code == nano::vote_code::vote && !restartable ())
		{
			out.superseded.push_back ({ voter, timestamp });
		}

		// A restart reads every vote that was counted or found no election, without one only the latter are read again
		bool const unmatched = code == nano::vote_code::indeterminate;
		bool const counted = code == nano::vote_code::vote;
		bool const cacheable = unmatched || (counted && restartable ());
		if (source == nano::vote_source::live && cacheable)
		{
			auto const existing = std::find_if (node.cache.begin (), node.cache.end (), [block, voter] (auto const & vote) {
				return vote.block == block && vote.voter == voter;
			});
			if (existing == node.cache.end ())
			{
				node.cache.push_back ({ block, voter, timestamp });
			}
			else
			{
				existing->timestamp = std::max (existing->timestamp, timestamp);
			}
		}
	}

	// Carries out what the election asked for, the way the node's active elections do
	void perform (step_result & out, node_state & node, size_t index, nano::election_effects const & effects, bool counted)
	{
		if (effects.connect)
		{
			node.routes |= mask (index_of (effects.connect.value ()));
		}
		if (effects.disconnect)
		{
			node.routes &= ~mask (index_of (effects.disconnect.value ()));
		}

		if (effects.switched)
		{
			node.forced.push_back (index_of (effects.switched.value ().winner->hash ()));
			if (!gapped (index))
			{
				force (out, node, index);
			}
		}

		if (effects.vote)
		{
			auto const intent = effects.vote.value ();
			auto const block = index_of (intent.hash);
			bool const final = intent.type == nano::vote_type::final;
			if (final)
			{
				node.asked_final |= mask (block);
				node.quorum_seen = node.quorum_seen || counted;
			}

			// A request the vote generator would only drop is not queued
			bool const answered = node.final_record != none;
			bool const repeat = !final && node.last_normal == block;
			bool const exhausted = !final && node.normal_votes == config.normal_votes;
			bool const queued = !answered && !repeat && !exhausted;
			out.truncated = out.truncated || (!answered && !repeat && exhausted);

			if (queued && final)
			{
				node.pending_final = block;
				if (!gapped (index))
				{
					generate_final (out, node, index);
				}
			}
			if (queued && !final)
			{
				node.pending_normal = block;
				if (!gapped (index))
				{
					generate_normal (out, node, index);
				}
			}
		}

		if (effects.confirmed)
		{
			cement (node);

			// Nothing changes a decided election any more
			out.confirmed = true;
		}
	}

	// The vote generator handles a request for a non-final vote
	void generate_normal (step_result & out, node_state & node, size_t index)
	{
		auto const block = std::exchange (node.pending_normal, none);

		// It only votes for a block the ledger holds
		if (node.ledger != block)
		{
			return;
		}

		// With a final vote on record every vote at the root is that final vote
		if (node.final_record != none)
		{
			send_final (out, node, index);
			return;
		}

		// A repeat of the node's latest vote changes no tally, the tick stands in for its arrival
		if (node.last_normal == block)
		{
			return;
		}

		if (node.normal_votes == config.normal_votes)
		{
			out.truncated = true;
			return;
		}

		++node.normal_votes;
		node.last_normal = block;
		emit (out, node, index, nano::vote::timestamp_min * node.normal_votes, block);
	}

	// The vote generator handles a request for a final vote
	void generate_final (step_result & out, node_state & node, size_t index)
	{
		auto const block = std::exchange (node.pending_final, none);

		// It only votes for a block the ledger holds
		if (node.ledger != block)
		{
			return;
		}

		// The final vote of a root is given once, to one block
		if (node.final_record != none && node.final_record != block)
		{
			return;
		}

		node.final_record = block;
		send_final (out, node, index);
	}

	void send_final (step_result & out, node_state & node, size_t index)
	{
		if (!node.final_sent)
		{
			node.final_sent = true;
			emit (out, node, index, nano::vote::timestamp_final, node.final_record);
		}
	}

	// Broadcasts a vote of an honest voter, its own node counts it like any other
	void emit (step_result & out, node_state & node, size_t index, uint64_t timestamp, size_t block)
	{
		out.votes.push_back ({ timestamp, block });

		if (!gapped (index))
		{
			deliver (out, node, index, index, timestamp, block, nano::vote_source::live);
		}
	}

	// The block processor puts the next forced winner into the ledger, rolling back the block that was there
	void force (step_result & out, node_state & node, size_t index)
	{
		auto const block = node.forced.front ();
		node.forced.erase (node.forced.begin ());

		// A cemented block is never rolled back
		if (node.cemented || node.ledger == block)
		{
			return;
		}

		auto const previous = node.ledger;
		node.ledger = block;

		// The forced block is cached like a fork, the block it replaced may arrive again
		remember_fork (node, block);
		if (restartable ())
		{
			node.received &= ~mask (previous);
		}

		cement (node);
	}

	// Time passes: the election is ticked, and a repeat of some recorded vote reaches it
	void tick (step_result & out, node_state & node, size_t index)
	{
		auto & election = node.election.value ();

		// A tick that changed the state is followed by another at once
		for (size_t round = 0; round < 3; ++round)
		{
			auto const result = election.tick (node.now);
			auto const winner = election.ballot ().winner ()->hash ();
			if (result.actions.request_votes)
			{
				election.request_sent (node.now);
				out.requested = true;
			}
			if (result.actions.flood_block)
			{
				election.flood_sent (winner, node.now);
			}
			if (result.actions.broadcast_block)
			{
				election.broadcast_sent (winner, node.now);
			}
			perform (out, node, index, result.effects, /* counted */ false);

			if (!result.effects.changed)
			{
				break;
			}
		}

		// A voter without weight stands in for the repeated votes that keep reaching a live election: counted, it re-evaluates the quorum and changes no tally
		if (!election.sealed ())
		{
			auto const timestamp = nano::vote::timestamp_min * ++node.refreshes;
			auto const result = election.vote (nano::account{ accounts.size () + 1 }, timestamp, election.ballot ().winner ()->hash (), nano::vote_source::live, nano::rep_tier::tier_3, node.now);
			perform (out, node, index, result.effects, /* counted */ true);
		}
	}

	// Cements the winner of a confirmed election once the ledger holds it
	void cement (node_state & node) const
	{
		auto const block = confirmed (node);
		if (block && block.value () == node.ledger)
		{
			node.cemented = true;
		}
	}

	// The fork cache is only read when an election starts again
	void remember_fork (node_state & node, size_t block) const
	{
		bool const known = std::find (node.forks.begin (), node.forks.end (), block) != node.forks.end ();
		if (restartable () && !known)
		{
			node.forks.push_back (block);
		}
	}

private: // Helpers
	// Whether the node already has the voter's final vote for the block, in its election or in its vote cache
	bool holds_final (node_state const & node, size_t voter, size_t block) const
	{
		if (node.election)
		{
			auto const recorded = node.election.value ().ballot ().find_vote (accounts[voter]);
			if (recorded && recorded.value ().is_final () && recorded.value ().hash == blocks[block]->hash ())
			{
				return true;
			}
		}
		return std::any_of (node.cache.begin (), node.cache.end (), [voter, block] (auto const & vote) {
			return vote.voter == voter && vote.block == block && vote.timestamp == nano::vote::timestamp_final;
		});
	}

	// Whether an election can start again, which is when the vote cache and the fork cache are read once more
	bool restartable () const
	{
		return config.expiries > 0 || config.restarts > 0;
	}

	// Whether the node takes its own steps apart
	bool gapped (size_t index) const
	{
		return std::find (config.gaps.begin (), config.gaps.end (), index) != config.gaps.end ();
	}

	bool is_decided (node_state const & node) const
	{
		return node.election && node.election.value ().confirmed ();
	}

	size_t index_of (nano::block_hash const & hash) const
	{
		for (size_t block = 0; block < blocks.size (); ++block)
		{
			if (blocks[block]->hash () == hash)
			{
				return block;
			}
		}
		return none;
	}

	size_t voter_of (nano::account const & account) const
	{
		for (size_t voter = 0; voter < accounts.size (); ++voter)
		{
			if (accounts[voter] == account)
			{
				return voter;
			}
		}
		return none;
	}

	// Timestamp of a vote on the menu: a voter's non-final votes rank in the order the menu lists them
	uint64_t menu_timestamp (size_t entry) const
	{
		auto const & vote = config.menu[entry];
		if (vote.final)
		{
			return nano::vote::timestamp_final;
		}

		uint64_t rank{ 1 };
		for (size_t earlier = 0; earlier < entry; ++earlier)
		{
			if (config.menu[earlier].voter == vote.voter && !config.menu[earlier].final)
			{
				++rank;
			}
		}
		return nano::vote::timestamp_min * rank;
	}

	nano::uint128_t weight (node_state const & node, size_t voter) const
	{
		if (voter >= config.weights.size ())
		{
			return 0;
		}
		if (config.weight)
		{
			return config.weight (node.view, voter, node.ledger == none ? config.forks : node.ledger);
		}
		return config.weights[voter];
	}

	// Everything about a node that decides how it goes on
	digest identify (node_state const & node) const
	{
		digest result;
		result.add (node.ledger);
		result.add (node.view);
		result.add (node.cemented);
		result.add (node.final_record);
		result.add (node.final_sent);
		result.add (node.normal_votes);
		result.add (node.last_normal);
		result.add (node.pending_normal);
		result.add (node.pending_final);
		result.add (node.received);
		result.add (node.quorum_seen);
		result.add (node.asked_final);
		result.add (node.routes);
		result.add (node.restarts);

		result.add (node.forced.size ());
		for (auto const block : node.forced)
		{
			result.add (block);
		}

		result.add (node.forks.size ());
		for (auto const block : node.forks)
		{
			result.add (block);
		}

		result.add (node.cache.size ());
		for (auto const & vote : node.cache)
		{
			result.add (vote.block);
			result.add (vote.voter);
			result.add (vote.timestamp);
		}

		result.add (node.election.has_value ());
		if (node.election)
		{
			auto const & election = node.election.value ();
			result.add (static_cast<uint64_t> (election.state ()));
			result.add (index_of (election.ballot ().winner ()->hash ()));
			result.add (index_of (election.ballot ().leader ()));

			for (auto const & block : blocks)
			{
				result.add (election.ballot ().contains_block (block->hash ()));
			}

			for (auto const & account : accounts)
			{
				auto const vote = election.ballot ().find_vote (account);
				result.add (vote.has_value ());
				if (vote)
				{
					result.add (vote.value ().timestamp);
					result.add (index_of (vote.value ().hash));
					// Only bunched up votes can run into the cooldown
					result.add (config.throttle && vote.value ().arrival == node.now);
				}
			}

			// The vote type tells whether the last tally had quorum
			auto const intent = election.voting_for ();
			result.add (intent.has_value () && intent.value ().type == nano::vote_type::final);
		}

		return result;
	}

	// Notes what holds in a state that was reached by the given path
	void note (findings & result, world const & w, trace const & path) const
	{
		if (!result.disagreement && disagreement (w))
		{
			result.disagreement = path;
		}
		if (!result.split && split (w))
		{
			result.split = path;
		}
		if (!result.two_finals && two_finals (w))
		{
			result.two_finals = path;
		}
	}

	// Counts an end by how it ended
	void conclude (findings & result, world const & w, trace const & path) const
	{
		if (settled (w))
		{
			++result.settled;
		}
		else if (w.truncated)
		{
			++result.truncated;
		}
		else
		{
			++result.stuck;
			if (!result.dead_end)
			{
				result.dead_end = path;
			}
		}
	}

	// Drops every step a trace does not need to show what it shows
	void shorten (findings & result)
	{
		auto const shrink = [this] (std::optional<trace> & found, auto const & holds) {
			if (!found)
			{
				return;
			}
			auto & steps = found.value ();
			bool changed{ true };
			while (changed)
			{
				changed = false;
				for (size_t index = steps.size (); index-- > 0;)
				{
					auto candidate = steps;
					candidate.erase (candidate.begin () + index);
					auto const end = replay (candidate);
					if (end && holds (end.value ()))
					{
						steps = candidate;
						changed = true;
					}
				}
			}
		};

		shrink (result.disagreement, [this] (world const & w) { return disagreement (w); });
		shrink (result.split, [this] (world const & w) { return split (w); });
		shrink (result.two_finals, [this] (world const & w) { return two_finals (w); });
		shrink (result.dead_end, [this] (world const & w) { return dead_end (w); });
	}

	std::string block_name (size_t block) const
	{
		return block == none ? "-" : std::string (1, static_cast<char> ('A' + block));
	}

	std::string node_name (size_t node) const
	{
		return (node < honest ? "n" : "o") + std::to_string (node < honest ? node + 1 : node - honest + 1);
	}

	std::string voter_name (size_t voter) const
	{
		return (voter < honest ? "n" : "x") + std::to_string (voter < honest ? voter + 1 : voter - honest + 1);
	}

	std::string describe (step const & taken) const
	{
		auto const node = node_name (taken.node);
		auto const vote = [this, &taken] () {
			bool const final = taken.timestamp == nano::vote::timestamp_final;
			auto const kind = final ? std::string{ "final vote" } : "vote " + std::to_string (taken.timestamp / nano::vote::timestamp_min);
			return kind + " of " + voter_name (taken.voter) + " for " + block_name (taken.block);
		};

		switch (taken.kind)
		{
			case step_kind::block:
				return node + " receives block " + block_name (taken.block);
			case step_kind::vote:
				return node + " counts the " + vote ();
			case step_kind::normal_vote:
				return node + " handles its vote request";
			case step_kind::final_vote:
				return node + " handles its final vote request";
			case step_kind::force:
				return node + " puts its new winner into the ledger";
			case step_kind::tick:
				return node + " ticks";
			case step_kind::expire:
				return node + " restarts its election";
			case step_kind::outside:
				return node + " is handed the " + vote ();
			case step_kind::shift:
				return node + " processes the block that moves weight";
		}
		return {};
	}

	// A node in one line: its ledger block, its election's winner and tally, and its final vote
	std::string summary (node_state const & node, size_t index)
	{
		current = &node;
		std::ostringstream out;
		out << node_name (index) << ": ledger " << block_name (node.ledger);

		if (node.election)
		{
			auto const & election = node.election.value ();
			auto const weights = election.ballot ().weights ();
			out << ", winner " << block_name (index_of (election.ballot ().winner ()->hash ())) << ", tally";
			for (size_t block = 0; block < blocks.size (); ++block)
			{
				auto const existing = weights.find (blocks[block]->hash ());
				auto const tallied = existing != weights.end () ? existing->second : nano::block_weight{};
				out << " " << block_name (block) << " " << static_cast<uint64_t> (tallied.weight) << " (" << static_cast<uint64_t> (tallied.final_weight) << " final)";
			}
			if (election.confirmed ())
			{
				out << ", confirmed";
			}
		}

		if (node.pending_final != none)
		{
			out << ", final vote for " << block_name (node.pending_final) << " asked";
		}
		if (node.final_record != none)
		{
			out << ", final vote for " << block_name (node.final_record) << " on record";
		}

		current = nullptr;
		return out.str ();
	}

private:
	nano::test::election_scenario const config;
	// Honest voters, each a node
	size_t const honest;
	// Nodes: the honest voters followed by the observers
	size_t const node_count;

	std::vector<std::shared_ptr<nano::block>> blocks;
	std::vector<nano::account> accounts;
	nano::election_constants constants;
	std::vector<nano::election_queries> queries;
	// Weight of all voters, the stake a voter's tier is measured against
	nano::uint128_t online{ 0 };
	// The node a step is being applied to, the one whose weights the elections read
	node_state const * current{ nullptr };
	// Steps already worked out, by the node they happened at and the step
	std::unordered_map<digest, step_result, digest_hash> memo;
};

/*
 * election_network
 */

nano::test::election_network::election_network (nano::test::election_scenario const & scenario) :
	network{ std::make_unique<impl> (scenario) }
{
}

nano::test::election_network::~election_network () = default;

auto nano::test::election_network::explore (size_t limit) -> findings
{
	return network->explore (limit);
}

auto nano::test::election_network::walk (uint64_t seeds, size_t max_steps) -> findings
{
	return network->walk (seeds, max_steps);
}

std::string nano::test::election_network::narrate (trace const & steps)
{
	return network->narrate (steps);
}
