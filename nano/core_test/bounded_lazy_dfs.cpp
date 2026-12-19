#include <nano/lib/bounded_lazy_dfs.hpp>

#include <gtest/gtest.h>

#include <boost/thread.hpp>

#include <deque>
#include <map>
#include <optional>
#include <set>
#include <vector>

namespace
{
/*
 * Piles of nodes where only the top of a pile can be resolved, and a node may wait for a node of another pile.
 * What stands in the way of a waiting node is the top of that other pile, so it changes as the pile comes off.
 */
struct piles
{
	std::map<int, std::deque<int>> nodes; // Pile -> its nodes, top at the back
	std::map<int, int> pile_of; // Node -> pile
	std::map<int, int> waits_for; // Node -> the node that has to be resolved before it
	std::set<int> fixed; // Nodes that can never be resolved
	std::set<int> resolved;
	std::vector<int> order; // Nodes in the order they were resolved
	size_t tries{ 0 }; // Calls of try_resolve
	size_t lookups{ 0 }; // Calls of get_blocker

	void add (int pile, int node)
	{
		nodes[pile].push_back (node);
		pile_of[node] = pile;
	}

	// Resolves the top of the pile, with whatever stands in its way
	nano::bounded_lazy_dfs_result resolve_top (int pile, nano::bounded_lazy_dfs_limits const & limits = {})
	{
		return nano::bounded_lazy_dfs (
		nodes.at (pile).back (),
		[this] (int const & node) {
			++tries;
			auto const awaited = waits_for.find (node);
			if (awaited != waits_for.end () && !resolved.contains (awaited->second))
			{
				return false;
			}
			EXPECT_EQ (node, nodes.at (pile_of.at (node)).back ());
			nodes.at (pile_of.at (node)).pop_back ();
			resolved.insert (node);
			order.push_back (node);
			return true;
		},
		[this] (int const & node) -> std::optional<int> {
			++lookups;
			auto const top = nodes.at (pile_of.at (waits_for.at (node))).back ();
			if (fixed.contains (top))
			{
				return std::nullopt;
			}
			return top;
		},
		[this] (int const & node) {
			return pile_of.at (node);
		},
		limits);
	}
};

// One node in each of `count` piles, numbered from 1, each waiting for the node of the next pile
piles make_relay (int count)
{
	piles relay;
	for (int node = 1; node <= count; ++node)
	{
		relay.add (/* pile */ node, node);
		if (node < count)
		{
			relay.waits_for[node] = node + 1;
		}
	}
	return relay;
}
}

/*
 * A node with nothing in its way is resolved by its first try, and nothing is looked up.
 */
TEST (bounded_lazy_dfs, single_node)
{
	// One node that waits for nothing
	piles world;
	world.add (/* pile */ 1, 1);

	// The walk resolves it
	auto const result = world.resolve_top (1);
	ASSERT_EQ (nano::bounded_lazy_dfs_status::resolved, result.status);
	ASSERT_EQ (1, result.resolved);

	// With one try and no lookup of a blocker
	ASSERT_EQ (std::vector<int> ({ 1 }), world.order);
	ASSERT_EQ (1, world.tries);
	ASSERT_EQ (0, world.lookups);
}

/*
 * Along a relay every node is resolved after the node it waits for.
 * A node is tried once when the walk reaches it and once more after its blocker is resolved.
 */
TEST (bounded_lazy_dfs, relay)
{
	// Node 1 waits for 2, which waits for 3
	auto world = make_relay (3);

	// The walk resolves all three, the deepest first
	auto const result = world.resolve_top (1);
	ASSERT_EQ (nano::bounded_lazy_dfs_status::resolved, result.status);
	ASSERT_EQ (3, result.resolved);
	ASSERT_EQ (std::vector<int> ({ 3, 2, 1 }), world.order);

	// Nodes 1 and 2 were tried twice, node 3 once, and each waiting node named its blocker once
	ASSERT_EQ (5, world.tries);
	ASSERT_EQ (2, world.lookups);
}

/*
 * A node is tried again after each blocker and names a new one as long as it still waits.
 * Node 1 waits for a node that sits under two others in its pile, so the pile comes off from its top before node 1 is resolved.
 */
TEST (bounded_lazy_dfs, blocker_changes)
{
	// Node 1 waits for 20, which is under 21 and 22
	piles world;
	world.add (/* pile */ 1, 1);
	world.add (/* pile */ 2, 20);
	world.add (/* pile */ 2, 21);
	world.add (/* pile */ 2, 22);
	world.waits_for[1] = 20;

	// The walk resolves the other pile from its top, then node 1
	auto const result = world.resolve_top (1);
	ASSERT_EQ (nano::bounded_lazy_dfs_status::resolved, result.status);
	ASSERT_EQ (4, result.resolved);
	ASSERT_EQ (std::vector<int> ({ 22, 21, 20, 1 }), world.order);

	// Node 1 named three blockers in turn
	ASSERT_EQ (3, world.lookups);
}

/*
 * A node that cannot be resolved ends the walk as blocked, and the nodes resolved before it stay resolved.
 */
TEST (bounded_lazy_dfs, blocked)
{
	// Node 1 waits for 20, which can never be resolved and sits under 21
	piles world;
	world.add (/* pile */ 1, 1);
	world.add (/* pile */ 2, 20);
	world.add (/* pile */ 2, 21);
	world.waits_for[1] = 20;
	world.fixed = { 20 };

	// The walk resolves 21 and stops at 20
	auto const result = world.resolve_top (1);
	ASSERT_EQ (nano::bounded_lazy_dfs_status::blocked, result.status);
	ASSERT_EQ (1, result.resolved);
	ASSERT_EQ (std::vector<int> ({ 21 }), world.order);
}

/*
 * Nodes that wait for each other are reported as a cycle and none of them is resolved.
 */
TEST (bounded_lazy_dfs, cycle)
{
	// Node 1 waits for 2 and node 2 waits for 1
	piles world;
	world.add (/* pile */ 1, 1);
	world.add (/* pile */ 2, 2);
	world.waits_for = { { 1, 2 }, { 2, 1 } };

	// The walk ends instead of going round
	auto const result = world.resolve_top (1);
	ASSERT_EQ (nano::bounded_lazy_dfs_status::cycle, result.status);
	ASSERT_EQ (0, result.resolved);
	ASSERT_TRUE (world.order.empty ());
}

/*
 * A cycle is found whatever the stack holds: with room for fewer nodes than the cycle has, and when the cycle only starts some nodes down.
 */
TEST (bounded_lazy_dfs, cycle_beyond_depth)
{
	for (size_t const max_depth : { 1, 2, 3, 100 })
	{
		// Nodes 1 and 2 lead into five nodes that wait for each other in a ring
		piles world;
		for (int node = 1; node <= 7; ++node)
		{
			world.add (/* pile */ node, node);
			world.waits_for[node] = node < 7 ? node + 1 : 3;
		}

		// The walk ends as a cycle with nothing resolved
		auto const result = world.resolve_top (1, { .max_depth = max_depth });
		ASSERT_EQ (nano::bounded_lazy_dfs_status::cycle, result.status) << max_depth;
		ASSERT_EQ (0, result.resolved);
		ASSERT_TRUE (world.order.empty ());
	}
}

/*
 * A walk deeper than max_depth forgets its oldest waiting nodes and still resolves the deepest ones, then reports overflow.
 * Calling again with the same start node finishes the relay in the order an unbounded walk resolves it.
 */
TEST (bounded_lazy_dfs, overflow_depth)
{
	// A relay of five nodes and a stack that holds two
	auto world = make_relay (5);
	nano::bounded_lazy_dfs_limits const limits{ .max_depth = 2 };

	// The first pass resolves the two deepest nodes
	auto result = world.resolve_top (1, limits);
	ASSERT_EQ (nano::bounded_lazy_dfs_status::overflow, result.status);
	ASSERT_EQ (2, result.resolved);
	ASSERT_EQ (std::vector<int> ({ 5, 4 }), world.order);

	// The second pass finds its way down again and resolves the next two
	result = world.resolve_top (1, limits);
	ASSERT_EQ (nano::bounded_lazy_dfs_status::overflow, result.status);
	ASSERT_EQ (2, result.resolved);
	ASSERT_EQ (std::vector<int> ({ 5, 4, 3, 2 }), world.order);

	// The third pass resolves the start node
	result = world.resolve_top (1, limits);
	ASSERT_EQ (nano::bounded_lazy_dfs_status::resolved, result.status);
	ASSERT_EQ (1, result.resolved);
	ASSERT_EQ (std::vector<int> ({ 5, 4, 3, 2, 1 }), world.order);
}

/*
 * A call resolves at most max_resolved nodes and reports overflow while the start node still waits.
 * The call that resolves the start node reports resolved, also when that uses up the limit.
 */
TEST (bounded_lazy_dfs, overflow_resolved)
{
	// A relay of four nodes resolved two at a time
	auto world = make_relay (4);
	nano::bounded_lazy_dfs_limits const limits{ .max_resolved = 2 };

	// The first call stops after the two deepest nodes
	auto result = world.resolve_top (1, limits);
	ASSERT_EQ (nano::bounded_lazy_dfs_status::overflow, result.status);
	ASSERT_EQ (2, result.resolved);
	ASSERT_EQ (std::vector<int> ({ 4, 3 }), world.order);

	// The second call resolves the other two, the start node last
	result = world.resolve_top (1, limits);
	ASSERT_EQ (nano::bounded_lazy_dfs_status::resolved, result.status);
	ASSERT_EQ (2, result.resolved);
	ASSERT_EQ (std::vector<int> ({ 4, 3, 2, 1 }), world.order);
}

/*
 * Limits of zero act as limits of one, so every call makes progress: it resolves one node.
 */
TEST (bounded_lazy_dfs, zero_limits)
{
	// A relay of three nodes with both limits at zero
	auto world = make_relay (3);
	nano::bounded_lazy_dfs_limits const limits{ .max_depth = 0, .max_resolved = 0 };

	// Each call resolves the deepest node left
	auto result = world.resolve_top (1, limits);
	ASSERT_EQ (nano::bounded_lazy_dfs_status::overflow, result.status);
	ASSERT_EQ (1, result.resolved);
	result = world.resolve_top (1, limits);
	ASSERT_EQ (nano::bounded_lazy_dfs_status::overflow, result.status);
	ASSERT_EQ (1, result.resolved);

	// The last call resolves the start node
	result = world.resolve_top (1, limits);
	ASSERT_EQ (nano::bounded_lazy_dfs_status::resolved, result.status);
	ASSERT_EQ (1, result.resolved);
	ASSERT_EQ (std::vector<int> ({ 3, 2, 1 }), world.order);
}

/*
 * However the limits cut a walk into calls, the nodes are resolved in the order one unbounded call resolves them.
 * Two relays meet in one pile and one node waits under others, so the walk both goes deep and comes back to a pile.
 */
TEST (bounded_lazy_dfs, limits_keep_order)
{
	// Node 1 waits for 20 under 21, node 21 waits for 30 under 31, and node 31 waits for 40
	auto const make_world = [] {
		piles world;
		world.add (/* pile */ 1, 1);
		world.add (/* pile */ 2, 20);
		world.add (/* pile */ 2, 21);
		world.add (/* pile */ 3, 30);
		world.add (/* pile */ 3, 31);
		world.add (/* pile */ 4, 40);
		world.waits_for = { { 1, 20 }, { 21, 30 }, { 31, 40 } };
		return world;
	};

	// One unbounded call gives the order to keep
	auto unbounded = make_world ();
	ASSERT_EQ (nano::bounded_lazy_dfs_status::resolved, unbounded.resolve_top (1).status);
	ASSERT_EQ (std::vector<int> ({ 40, 31, 30, 21, 20, 1 }), unbounded.order);

	for (size_t const max_depth : { 1, 2, 3, 100 })
	{
		for (size_t const max_resolved : { 1, 2, 3, 100 })
		{
			// Calls repeat until the start node is resolved, each one making progress within its limit
			auto world = make_world ();
			auto status = nano::bounded_lazy_dfs_status::overflow;
			while (status == nano::bounded_lazy_dfs_status::overflow)
			{
				auto const result = world.resolve_top (1, { .max_depth = max_depth, .max_resolved = max_resolved });
				ASSERT_GE (result.resolved, 1);
				ASSERT_LE (result.resolved, max_resolved);
				status = result.status;
			}

			// The same order as the unbounded call
			ASSERT_EQ (nano::bounded_lazy_dfs_status::resolved, status);
			ASSERT_EQ (unbounded.order, world.order) << max_depth << " " << max_resolved;
		}
	}
}

/*
 * A relay a million nodes deep is resolved on a thread with a 512 KiB stack, since the walk keeps its place on the heap.
 */
TEST (bounded_lazy_dfs, deep_relay_small_stack)
{
	// Node i waits for node i + 1, up to a million
	int const count = 1'000'000;
	std::vector<bool> resolved (count, false);
	nano::bounded_lazy_dfs_result result;

	// The walk runs on its own small stack
	boost::thread::attributes attributes;
	attributes.set_stack_size (512 * 1024);
	boost::thread thread{ attributes, [&] {
							 result = nano::bounded_lazy_dfs (
							 0,
							 [&] (int const & node) {
								 if (node + 1 < count && !resolved[node + 1])
								 {
									 return false;
								 }
								 resolved[node] = true;
								 return true;
							 },
							 [] (int const & node) -> std::optional<int> {
								 return node + 1;
							 },
							 [] (int const & node) {
								 return node;
							 });
						 } };
	thread.join ();

	// Every node of the relay is resolved
	ASSERT_EQ (nano::bounded_lazy_dfs_status::resolved, result.status);
	ASSERT_EQ (count, result.resolved);
}
