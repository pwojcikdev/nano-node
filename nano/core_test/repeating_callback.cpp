#include <nano/lib/callback.hpp>

#include <gtest/gtest.h>

#include <atomic>
#include <deque>
#include <functional>
#include <memory>
#include <optional>
#include <stdexcept>
#include <thread>
#include <type_traits>

namespace
{
// A repeating callback is shared by copying it
static_assert (std::is_copy_constructible_v<nano::repeating_callback<void (int)>>);

// It stands in for an optional std::function parameter, and converts to a callback
static_assert (std::is_convertible_v<std::nullptr_t, nano::repeating_callback<void (int)>>);
static_assert (std::is_convertible_v<std::function<void (int)> const &, nano::repeating_callback<void (int)>>);
static_assert (std::is_convertible_v<nano::repeating_callback<void (int)> const &, nano::callback<void (int)>>);
}

/*
 * Every call runs the function, any number of times, through invoke and through the call operator alike, whatever kind of function was wrapped
 */
TEST (repeating_callback, invoke)
{
	int sum = 0;
	nano::repeating_callback<void (int)> callback{ [&sum] (int value) {
		sum += value;
	} };
	ASSERT_TRUE (callback);

	callback.invoke (1);
	callback (2);
	callback (3);
	ASSERT_EQ (6, sum);

	// It still holds the function after its calls
	ASSERT_TRUE (callback);

	// A std::function is wrapped like any other function, and stays usable by itself
	std::function<void (int)> const function = [&sum] (int value) {
		sum += value;
	};
	nano::repeating_callback<void (int)> from_function{ function };
	from_function (10);
	function (100);
	ASSERT_EQ (116, sum);
}

/*
 * A repeating callback without a function is empty however it was made, and calling it, or a callback made from it, does nothing
 */
TEST (repeating_callback, empty)
{
	// Made from nothing, from nullptr and from an empty std::function
	nano::repeating_callback<void (int)> defaulted;
	nano::repeating_callback<void (int)> null{ nullptr };
	std::function<void (int)> const none;
	nano::repeating_callback<void (int)> from_empty{ none };
	ASSERT_FALSE (defaulted);
	ASSERT_FALSE (null);
	ASSERT_FALSE (from_empty);

	// Calls are harmless, any number of them
	defaulted (1);
	defaulted (2);

	// A callback made from it has nothing to reach either
	nano::callback<void (int)> once{ defaulted };
	once (3);
}

/*
 * Copies share one function instead of each getting its own, so what the function keeps between calls is seen through all of them
 */
TEST (repeating_callback, copies_share_function)
{
	// The function counts its own calls in what it captured by value
	int heard = 0;
	nano::repeating_callback<void ()> callback{ [count = 0, &heard] () mutable {
		heard = ++count;
	} };
	auto const copy = callback;

	callback ();
	copy ();
	callback ();
	ASSERT_EQ (3, heard);
}

/*
 * A repeating callback converts to callbacks, each good for one call of the shared function. This is how one function hears the outcome of several operations
 */
TEST (repeating_callback, to_callback)
{
	int sum = 0;
	nano::repeating_callback<void (int)> callback{ [&sum] (int value) {
		sum += value;
	} };

	// Three operations each get a callback of their own
	nano::callback<void (int)> first{ callback };
	nano::callback<void (int)> second{ callback };
	nano::callback<void (int)> third{ callback };
	first (1);
	second (10);
	third (100);
	ASSERT_EQ (111, sum);

	// Each of them was used up by its call, the repeating callback was not
	ASSERT_FALSE (first);
	ASSERT_TRUE (callback);
}

/*
 * With a fallback, a function that no copy ever called is handed to it as a callback when the last copy goes away, so it still hears one outcome
 */
TEST (repeating_callback, fallback)
{
	int calls = 0;
	int heard = 0;

	{
		nano::repeating_callback<void (int)> callback{ [&calls, &heard] (int value) {
			++calls;
			heard = value;
		} };
		callback.fallback ([] (nano::callback<void (int)> uncalled) {
			uncalled (-1);
		});

		// A copy that goes away while another remains changes nothing
		{
			auto const copy = callback;
		}
		ASSERT_EQ (0, calls);
	}

	// The last copy is gone and the function was told, once
	ASSERT_EQ (1, calls);
	ASSERT_EQ (-1, heard);
}

/*
 * One call through any copy is enough: the fallback does not run for a function that has heard an outcome, nor for an empty repeating callback.
 * Without a fallback a function that was never called is simply let go of
 */
TEST (repeating_callback, fallback_unused)
{
	int calls = 0;
	int fallbacks = 0;
	auto const count_fallback = [&fallbacks] (nano::callback<void (int)>) {
		++fallbacks;
	};

	{
		nano::repeating_callback<void (int)> callback{ [&calls] (int) {
			++calls;
		} };
		callback.fallback (count_fallback);

		// The copy is called, the original never is
		auto const copy = callback;
		copy (1);
	}
	ASSERT_EQ (1, calls);
	ASSERT_EQ (0, fallbacks);

	// Without a function there is nothing to hand to a fallback
	{
		nano::repeating_callback<void (int)> empty;
		empty.fallback (count_fallback);
	}
	ASSERT_EQ (0, fallbacks);

	// Never called and without a fallback, the function is let go of without a call
	auto const capture = std::make_shared<int> (7);
	{
		nano::repeating_callback<void (int)> uncalled{ [capture, &calls] (int) {
			++calls;
		} };
		ASSERT_EQ (2, capture.use_count ());
	}
	ASSERT_EQ (1, capture.use_count ());
	ASSERT_EQ (1, calls);
}

/*
 * Callbacks made from a repeating callback hold copies of it: if all of them go away uncalled the fallback runs once, and if one of them is called it does not run at all.
 * They keep the function alive on their own, as the attempts of a reachout do once its resolve handler is gone
 */
TEST (repeating_callback, fallback_dropped_callbacks)
{
	int calls = 0;
	int fallbacks = 0;
	auto const make = [&calls, &fallbacks] () {
		nano::repeating_callback<void (int)> callback{ [&calls] (int) {
			++calls;
		} };
		callback.fallback ([&fallbacks] (nano::callback<void (int)> uncalled) {
			++fallbacks;
			uncalled (-1);
		});
		return callback;
	};

	// Two operations take a callback each and both drop it
	{
		auto const callback = make ();
		nano::callback<void (int)> first{ callback };
		nano::callback<void (int)> second{ callback };
	}
	ASSERT_EQ (1, fallbacks);
	ASSERT_EQ (1, calls);

	// One of two reports, the other drops its callback
	{
		auto const callback = make ();
		nano::callback<void (int)> first{ callback };
		nano::callback<void (int)> second{ callback };
		first (1);
	}
	ASSERT_EQ (1, fallbacks);
	ASSERT_EQ (2, calls);

	// The repeating callback goes first and its callbacks are dropped after it: the fallback waits for the last of them
	{
		std::optional<nano::callback<void (int)>> first;
		std::optional<nano::callback<void (int)>> second;
		{
			auto const callback = make ();
			first.emplace (callback);
			second.emplace (callback);
		}
		ASSERT_EQ (1, fallbacks);
		first.reset ();
		ASSERT_EQ (1, fallbacks);
		second.reset ();
		ASSERT_EQ (2, fallbacks);
		ASSERT_EQ (3, calls);
	}

	// The repeating callback goes first and one of its callbacks is called after it, which reaches the function
	{
		std::optional<nano::callback<void (int)>> survivor;
		{
			auto const callback = make ();
			survivor.emplace (callback);
		}
		survivor.value () (1);
		ASSERT_EQ (2, fallbacks);
		ASSERT_EQ (4, calls);
	}
}

/*
 * A function that throws is contained on every call and still counts as called, and a fallback that throws is contained too
 */
TEST (repeating_callback, exception_contained)
{
	// The function throws each time, which leaves the fallback unused
	int fallbacks = 0;
	{
		nano::repeating_callback<void ()> callback{ [] () {
			throw std::runtime_error{ "callback failure" };
		} };
		callback.fallback ([&fallbacks] (nano::callback<void ()>) {
			++fallbacks;
		});

		ASSERT_NO_THROW (callback ());
		ASSERT_NO_THROW (callback ());
	}
	ASSERT_EQ (0, fallbacks);

	// The fallback of one that was never called throws as the last copy goes away
	auto const destroy = [] () {
		nano::repeating_callback<void ()> callback{ [] () {} };
		callback.fallback ([] (nano::callback<void ()>) {
			throw std::runtime_error{ "fallback failure" };
		});
	};
	ASSERT_NO_THROW (destroy ());
}

/*
 * A function may let go of the last copy of its own callback while it runs, the way one that unregisters itself does: the function stays whole until the call is over
 */
TEST (repeating_callback, released_during_call)
{
	// Flips when the function, with what it captured, is destroyed
	bool destroyed = false;
	auto const note_destroyed = [&destroyed] (void *) {
		destroyed = true;
	};
	std::shared_ptr<void> sentinel{ nullptr, note_destroyed };

	// The function lets go of the only copy of its callback, then notes whether it was destroyed by that
	bool destroyed_during_call = true;
	nano::repeating_callback<void ()> callback;
	callback = nano::repeating_callback<void ()>{ [&callback, &destroyed, &destroyed_during_call, sentinel = std::move (sentinel)] () {
		callback = nullptr;
		destroyed_during_call = destroyed;
	} };

	callback ();
	ASSERT_FALSE (destroyed_during_call);

	// With the call over, nothing holds the function any more
	ASSERT_TRUE (destroyed);
	ASSERT_FALSE (callback);
}

/*
 * Copies may be called from several threads at once, as the callbacks of concurrent operations are: every call reaches the function
 */
TEST (repeating_callback, concurrent_calls)
{
	auto const thread_count = 4;
	auto const calls_per_thread = 25;

	std::atomic<int> calls{ 0 };
	nano::repeating_callback<void ()> callback{ [&calls] () {
		++calls;
	} };

	// Each thread calls a copy of its own
	std::deque<std::thread> threads;
	for (int index = 0; index < thread_count; ++index)
	{
		threads.emplace_back ([copy = callback, calls_per_thread] () {
			for (int call = 0; call < calls_per_thread; ++call)
			{
				copy ();
			}
		});
	}

	for (auto & thread : threads)
	{
		thread.join ();
	}

	ASSERT_EQ (thread_count * calls_per_thread, calls);
}
