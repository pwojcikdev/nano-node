#pragma once

#include <cstddef>
#include <deque>
#include <limits>
#include <optional>
#include <type_traits>
#include <utility>

namespace nano
{
// Limits of one bounded_lazy_dfs call, without any the call runs until the start node is resolved
struct bounded_lazy_dfs_limits
{
	size_t max_depth{ std::numeric_limits<size_t>::max () }; // Most nodes kept waiting on the stack, zero acts as one
	size_t max_resolved{ std::numeric_limits<size_t>::max () }; // Most nodes resolved in the call, zero acts as one
};

// How a bounded_lazy_dfs call ended
enum class bounded_lazy_dfs_status
{
	resolved, // The start node is resolved, with every node that stood in its way
	overflow, // A limit was reached before the start node was resolved (partial progress, needs more passes)
	blocked, // A node cannot be resolved, the nodes resolved before it stay resolved
	cycle, // The nodes in the way lead back to one of themselves, which could never finish
};

// What one bounded_lazy_dfs call did
struct bounded_lazy_dfs_result
{
	size_t resolved{ 0 }; // Number of nodes resolved in this call
	nano::bounded_lazy_dfs_status status{ nano::bounded_lazy_dfs_status::resolved }; // How the call ended
};

/*
 * Bounded iterative DFS that resolves a node whose dependencies are only found by trying to resolve it.
 *
 * Starting from `start`, for the node on top of the stack:
 *   1. Call try_resolve(node): true when it resolved the node, false when another node has to be resolved first and nothing changed
 *   2. On false call get_blocker(node) for that other node, push it and go deeper
 *   3. Try the node again once its blocker is resolved, it may name another blocker each time
 *
 * The stack is on the heap, so the depth of the walk costs no call stack.
 * Past max_depth the oldest waiting node is forgotten: the deepest nodes are still resolved, and the result reports overflow.
 * After max_resolved nodes the call returns, with overflow unless the start node is resolved.
 * On overflow the caller calls again with the same start node, which finds its way down again.
 *
 * A failed try and get_blocker change nothing, so a way down that passes one key twice would go round forever: it ends the call as a cycle.
 *
 * Callbacks:
 *   try_resolve(Node const &) -> bool
 *   get_blocker(Node const &) -> std::optional<Node> (nullopt when the node cannot be resolved)
 *   get_key(Node const &) -> equality comparable identity of the node
 */
template <typename Node, typename TryResolve, typename GetBlocker, typename GetKey>
bounded_lazy_dfs_result bounded_lazy_dfs (
Node start,
TryResolve && try_resolve,
GetBlocker && get_blocker,
GetKey && get_key,
nano::bounded_lazy_dfs_limits const & limits = {})
{
	using key_type = std::decay_t<decltype (get_key (start))>;

	bounded_lazy_dfs_result result{};

	std::deque<Node> stack;
	stack.push_back (std::move (start));
	bool truncated = false;

	/*
	 * Brent's cycle detection over the keys pushed since a node was last resolved.
	 * Nothing changes on the way down, so a key that comes up twice would come up forever.
	 * The anchor moves to the latest key after 1, 2, 4, 8... pushes, which catches a cycle of any length without remembering the way.
	 */
	std::optional<key_type> anchor;
	size_t steps = 0;
	size_t period = 1;

	while (!stack.empty ())
	{
		if (try_resolve (stack.back ()))
		{
			++result.resolved;
			stack.pop_back ();

			// The node below is tried again and may wait for something else now
			anchor.reset ();
			steps = 0;
			period = 1;

			if (result.resolved >= limits.max_resolved && !stack.empty ())
			{
				result.status = nano::bounded_lazy_dfs_status::overflow;
				return result;
			}
			continue;
		}

		auto blocker = get_blocker (stack.back ());
		if (!blocker)
		{
			result.status = nano::bounded_lazy_dfs_status::blocked;
			return result;
		}

		auto key = get_key (blocker.value ());
		if (anchor && key == anchor.value ())
		{
			result.status = nano::bounded_lazy_dfs_status::cycle;
			return result;
		}
		if (++steps == period)
		{
			anchor = std::move (key);
			steps = 0;
			period *= 2;
		}

		// Make room by forgetting the oldest waiting node, a later pass finds it again
		if (stack.size () >= limits.max_depth)
		{
			stack.pop_front ();
			truncated = true;
		}
		stack.push_back (std::move (blocker.value ()));
	}

	// The start node is the first one forgotten, so it was resolved exactly when nothing was
	result.status = truncated ? nano::bounded_lazy_dfs_status::overflow : nano::bounded_lazy_dfs_status::resolved;
	return result;
}
}
