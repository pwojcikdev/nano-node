#pragma once

#include <nano/lib/numbers.hpp>
#include <nano/lib/numbers_templ.hpp>

#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <vector>

namespace nano::test
{
/** What a network of elections over one contested root is made of */
struct election_scenario final
{
	// A vote a voter outside the network may hand to any node at any time, once per node
	struct outside_vote final
	{
		size_t voter; // Position among the weights
		size_t block; // Position among the forks
		bool final; // Whether it is a final vote
	};

	// Weight of every voter; the first ones are honest and run a node each, the last `outside` ones cast only the votes of `menu`
	std::vector<nano::uint128_t> weights;
	// Voters at the end of `weights` that are not nodes
	size_t outside{ 0 };
	// Votes the outside voters hand out, conflicting ones make a voter byzantine; a voter's non-final votes rank in the order listed
	std::vector<outside_vote> menu;

	// Nodes without a voter, each runs an election and casts no vote
	size_t observers{ 0 };

	// Blocks at the contested root, numbered by ascending hash
	size_t forks{ 2 };

	// Vote weight a winner needs
	nano::uint128_t quorum_delta{ 67 };

	// Blocks each node holds before anything else happens, in the order it got them; the others arrive at any time
	std::vector<std::vector<size_t>> arrivals;

	// Non-final votes a node may cast, the bound that keeps an exploration finite
	unsigned normal_votes{ 2 };

	// Elections that may end undecided and start again at any moment
	unsigned expiries{ 0 };

	// Times each node restarts its election once no other step changes the network: an election that got nowhere expires and starts again
	unsigned restarts{ 0 };

	// Whether an election that starts gets the cached votes of the forks before those of its own block; the node replays a batch of them in no set order
	bool forks_first{ false };

	// Ledger views a node moves through as it processes blocks that move weight
	size_t views{ 1 };

	// Weight of a voter in a view, at a node whose ledger holds the given block; the plain weights if empty
	std::function<nano::uint128_t (size_t view, size_t voter, size_t ledger)> weight;

	// Nodes where what happens on separate threads takes separate steps: putting a new winner into the ledger, casting a vote the election asked for, counting the node's own vote
	std::vector<size_t> gaps;

	// Whether votes reach a node at one instant unless a tick passes in between, so that the ballot's cooldown drops some
	bool throttle{ false };
};

/**
 * A network of nodes that decide one contested root, built around the real nano::election_core.
 * Around each election sits what a node does with the election's effects, reduced to the rules that matter for consensus:
 * - a vote reaches the election only for a block it is routed for, the others wait in the vote cache until their block joins
 * - an election only records the votes and blocks that reach it, its next tick tallies them against the weights the node's ledger has at that moment
 * - the vote generator votes only for the block the ledger holds, keeps the node's final vote for good and answers every later request with it
 * - a winner change is forced into the ledger, a cemented block stays
 * - an election starts on the ledger block, hears of the cached forks, asks for the node's vote and then gets the cached votes one by one
 * - a voter that an election asks for its vote answers with the final vote it gave, or with one for the block it cemented
 * Time moves in steps of one vote broadcast interval, so every tick finds the node's vote due.
 * The network enumerates the steps a state allows and applies them to copies, which lets it visit every interleaving of a scenario or walk random ones.
 */
class election_network final
{
public:
	enum class step_kind
	{
		block, // A node receives a block
		vote, // A vote in flight reaches a node
		normal_vote, // A node's vote generator handles the non-final vote its election asked for
		final_vote, // A node's vote generator handles the final vote its election asked for
		force, // A node's block processor puts the winner its election moved to into the ledger
		tick, // Time passes at a node: its election is ticked, which tallies what it recorded since the last tick
		expire, // A node's election ends undecided and starts again
		outside, // A voter outside the network hands a node one of its votes
		shift, // A node processes a block that moves weight
	};

	// One step of the network, the unit an interleaving is made of
	struct step final
	{
		step_kind kind;
		size_t node; // Node it happens at
		size_t block{ 0 }; // Block of the vote or the arriving block
		size_t voter{ 0 }; // Voter of the vote
		uint64_t timestamp{ 0 }; // Timestamp of the vote

		bool operator== (step const &) const = default;
	};

	using trace = std::vector<step>;

	// What an exploration or a set of random walks came across, each trace shortened to the steps it needs
	struct findings final
	{
		size_t states{ 0 }; // States visited, or walks taken
		bool complete{ true }; // Whether every state was visited, or every walk came to an end

		size_t settled{ 0 }; // Ends where every node confirmed
		size_t stuck{ 0 }; // Ends where some node never confirms
		size_t truncated{ 0 }; // Ends where a node was held back by the bound on its non-final votes

		std::optional<trace> disagreement; // Two nodes confirmed different blocks
		std::optional<trace> split; // Honest voters have final votes on record for different blocks
		std::optional<trace> dead_end; // An end where some node never confirms
		std::optional<trace> two_finals; // The elections of one node asked for final votes for different blocks
	};

public:
	explicit election_network (nano::test::election_scenario const &);
	~election_network ();

	// Visits every state the scenario can reach, up to a limit of states
	findings explore (size_t limit = 100'000);

	// Takes random steps from the start until no step changes anything, once per seed
	findings walk (uint64_t seeds, size_t max_steps = 100'000);

	// The trace told step by step, each with the node it happened at as it looks afterwards
	std::string narrate (trace const &);

private:
	class impl;
	std::unique_ptr<impl> const network;
};
}
