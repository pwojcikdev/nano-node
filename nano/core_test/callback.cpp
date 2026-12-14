#include <nano/lib/callback.hpp>
#include <nano/lib/function.hpp>

#include <gtest/gtest.h>

#include <functional>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <type_traits>
#include <utility>

namespace
{
// A callback is handed on by moving it, since only one holder may call it
static_assert (!std::is_copy_constructible_v<nano::callback<void (int)>>);
static_assert (std::is_nothrow_move_constructible_v<nano::callback<void (int)>>);
static_assert (std::is_nothrow_move_assignable_v<nano::callback<void (int)>>);

// It stands in for an optional std::function parameter: nullptr and functions convert to it
static_assert (std::is_convertible_v<std::nullptr_t, nano::callback<void (int)>>);
static_assert (std::is_convertible_v<std::function<void (int)> const &, nano::callback<void (int)>>);

// Something that cannot be called with the arguments is refused
static_assert (!std::is_constructible_v<nano::callback<void (int)>, std::string>);
static_assert (!std::is_constructible_v<nano::callback<void (int)>, std::function<void (std::string const &)>>);
}

/*
 * A call runs the function once with the arguments it was given, and the callback lets go of the function and of what it captured
 */
TEST (callback, invoke)
{
	// The function keeps a capture alive for as long as the callback holds it
	auto const capture = std::make_shared<int> (7);
	int calls = 0;
	std::string heard;
	nano::callback<void (std::string const &, int)> callback{ [capture, &calls, &heard] (std::string const & text, int number) {
		++calls;
		heard = text + std::to_string (number);
	} };
	ASSERT_TRUE (callback);
	ASSERT_EQ (2, capture.use_count ());

	// The call reaches the function with both arguments
	callback.invoke ("block ", 3);
	ASSERT_EQ (1, calls);
	ASSERT_EQ ("block 3", heard);

	// Nothing is left of the function although the callback itself lives on
	ASSERT_FALSE (callback);
	ASSERT_EQ (1, capture.use_count ());
}

/*
 * The call operator does what invoke does, so a callback is called the way the function it replaces was
 */
TEST (callback, call_operator)
{
	int heard = 0;
	nano::callback<void (int)> callback{ [&heard] (int value) {
		heard = value;
	} };

	callback (5);
	ASSERT_EQ (5, heard);
	ASSERT_FALSE (callback);
}

/*
 * A callback without a function is empty however it was made, and calling it does nothing, which spares its holder a null check
 */
TEST (callback, empty)
{
	// Made from nothing, from nullptr and from an empty std::function
	nano::callback<void (int)> defaulted;
	nano::callback<void (int)> null{ nullptr };
	std::function<void (int)> const none;
	nano::callback<void (int)> from_empty{ none };
	ASSERT_FALSE (defaulted);
	ASSERT_FALSE (null);
	ASSERT_FALSE (from_empty);

	// A call on each is harmless
	defaulted (1);
	null (2);
	from_empty (3);
}

/*
 * Anything callable with the arguments can be wrapped: a std::function is copied and stays usable, and a member function goes with the object bound ahead of its arguments
 */
TEST (callback, wraps_callables)
{
	// A std::function is copied, so the same function serves a callback and later calls of its own
	int calls = 0;
	std::function<void (int)> const function = [&calls] (int) {
		++calls;
	};
	nano::callback<void (int)> from_function{ function };
	from_function (1);
	function (2);
	ASSERT_EQ (2, calls);

	// A member function is called on the object bound to it
	struct recorder
	{
		void record (int value)
		{
			recorded = value;
		}

		int recorded{ 0 };
	};
	recorder target;
	nano::callback<void (int)> from_member{ &recorder::record, &target };
	from_member (4);
	ASSERT_EQ (4, target.recorded);
}

/*
 * Leading arguments given at construction are bound: the function hears them ahead of what the call passes, as they were when the callback was made
 */
TEST (callback, bound_arguments)
{
	std::string heard;
	std::string prefix = "peer ";

	// The text and the first number are fixed here, the call supplies the rest
	auto const function = [&heard] (std::string const & text, int first, int second) {
		heard = text + std::to_string (first) + ":" + std::to_string (second);
	};
	nano::callback<void (int)> callback{ function, prefix, 7075 };

	// A later change to what was passed does not reach the copy that was bound
	prefix = "changed ";

	callback (3);
	ASSERT_EQ ("peer 7075:3", heard);
}

/*
 * Binding works on another callback too, once wrap_move_only makes it copyable, which is how a holder turns the callback it was given into one that takes only what is still open
 */
TEST (callback, bound_callback)
{
	// A callback that wants a name and a result
	std::string heard;
	nano::callback<void (std::string const &, int)> original{ [&heard] (std::string const & name, int result) {
		heard = name + "=" + std::to_string (result);
	} };

	// With the name bound, only the result is left to report
	nano::callback<void (int)> bound{ nano::wrap_move_only (std::move (original)), std::string{ "attempt" } };
	ASSERT_TRUE (bound);
	bound (9);
	ASSERT_EQ ("attempt=9", heard);
}

/*
 * Moving a callback hands the function over: the one moved from is empty, and the function is called through the new one
 */
TEST (callback, move)
{
	int calls = 0;
	nano::callback<void ()> original{ [&calls] () {
		++calls;
	} };

	nano::callback<void ()> moved{ std::move (original) };
	ASSERT_FALSE (original);
	ASSERT_TRUE (moved);

	moved ();
	ASSERT_EQ (1, calls);
}

/*
 * A function that throws does not take its caller down: the exception stays inside the call, whatever its type, and the function is let go of like after any call.
 * The same holds for an argument that throws while it is handed to the function
 */
TEST (callback, exception_contained)
{
	// An exception of the standard kind
	auto const capture = std::make_shared<int> (7);
	nano::callback<void ()> callback{ [capture] () {
		throw std::runtime_error{ "callback failure" };
	} };
	ASSERT_NO_THROW (callback ());
	ASSERT_FALSE (callback);
	ASSERT_EQ (1, capture.use_count ());

	// Something else that was thrown
	nano::callback<void ()> other{ [] () {
		throw 42;
	} };
	ASSERT_NO_THROW (other ());

	// An argument that cannot be moved without throwing: an empty callback never moves it, and a function it cannot reach is not called
	struct fragile
	{
		fragile () = default;
		fragile (fragile const &) = default;
		fragile (fragile &&)
		{
			throw std::runtime_error{ "move failure" };
		}
	};
	nano::callback<void (fragile)> empty;
	ASSERT_NO_THROW (empty (fragile{}));
	int calls = 0;
	nano::callback<void (fragile)> unreachable{ [&calls] (fragile) {
		++calls;
	} };
	ASSERT_NO_THROW (unreachable (fragile{}));
	ASSERT_EQ (0, calls);
	ASSERT_FALSE (unreachable);
}

/*
 * A callback with a fallback that is destroyed before any call is handed to the fallback, which gives the function the outcome it would have missed.
 * This is what lets a function hear exactly one outcome whatever happens to the code holding its callback
 */
TEST (callback, fallback)
{
	int calls = 0;
	int heard = 0;

	{
		nano::callback<void (int)> callback{ [&calls, &heard] (int value) {
			++calls;
			heard = value;
		} };
		callback.fallback ([] (nano::callback<void (int)> dropped) {
			dropped (-1);
		});

		// Nothing happens while the callback is alive
		ASSERT_EQ (0, calls);
	}

	// Leaving the scope without a call ran the fallback, once
	ASSERT_EQ (1, calls);
	ASSERT_EQ (-1, heard);
}

/*
 * The fallback is for a callback nobody called: it does not run after a call or for an empty callback, and when a callback is moved it goes along with the function
 */
TEST (callback, fallback_unused)
{
	int fallbacks = 0;
	auto const count_fallback = [&fallbacks] (nano::callback<void (int)>) {
		++fallbacks;
	};

	// Called before it goes away
	{
		nano::callback<void (int)> called{ [] (int) {} };
		called.fallback (count_fallback);
		called (1);
	}
	ASSERT_EQ (0, fallbacks);

	// Never had a function
	{
		nano::callback<void (int)> empty;
		empty.fallback (count_fallback);
	}
	ASSERT_EQ (0, fallbacks);

	// Moved away: only the end of the new holder counts, the one moved from has nothing left to hand over
	{
		nano::callback<void (int)> original{ [] (int) {} };
		original.fallback (count_fallback);
		{
			nano::callback<void (int)> moved{ std::move (original) };
			ASSERT_EQ (0, fallbacks);
		}
		ASSERT_EQ (1, fallbacks);
	}
	ASSERT_EQ (1, fallbacks);
}

/*
 * An exception that unwinds whoever holds the callback is one of the ways it goes away uncalled: the fallback runs during the unwinding
 */
TEST (callback, fallback_on_unwind)
{
	int heard = 0;
	nano::callback<void (int)> callback{ [&heard] (int value) {
		heard = value;
	} };
	callback.fallback ([] (nano::callback<void (int)> dropped) {
		dropped (-1);
	});

	// A function that takes the callback and throws before reporting through it
	auto const holder = [] (nano::callback<void (int)>) {
		throw std::runtime_error{ "holder failure" };
	};
	ASSERT_THROW (holder (std::move (callback)), std::runtime_error);
	ASSERT_EQ (-1, heard);
}

/*
 * The fallback decides where the function hears its outcome as well: it may keep the callback it is handed and call it later, from somewhere else.
 * A callback kept that way has no fallback any more, so letting go of it drops the function without a call
 */
TEST (callback, fallback_defers)
{
	int calls = 0;
	int parked = 0;
	std::optional<nano::callback<void (int)>> kept;

	// The fallback only parks what it is handed
	auto const park = [&kept, &parked] (nano::callback<void (int)> dropped) {
		++parked;
		kept.emplace (std::move (dropped));
	};

	{
		nano::callback<void (int)> callback{ [&calls] (int) {
			++calls;
		} };
		callback.fallback (park);
	}

	// The function was not called yet, it waits in what the fallback kept
	ASSERT_EQ (0, calls);
	ASSERT_EQ (1, parked);
	ASSERT_TRUE (kept.has_value ());
	ASSERT_TRUE (kept.value ());

	// Calling it later delivers the outcome
	kept.value () (-1);
	ASSERT_EQ (1, calls);

	// One that is parked and then let go of is not handed to the fallback a second time
	{
		nano::callback<void (int)> callback{ [&calls] (int) {
			++calls;
		} };
		callback.fallback (park);
	}
	ASSERT_EQ (2, parked);
	kept.reset ();
	ASSERT_EQ (2, parked);
	ASSERT_EQ (1, calls);
}

/*
 * A fallback that throws is contained like a function that throws, so destroying a callback never throws
 */
TEST (callback, fallback_exception_contained)
{
	auto const destroy = [] () {
		nano::callback<void (int)> callback{ [] (int) {} };
		callback.fallback ([] (nano::callback<void (int)>) {
			throw std::runtime_error{ "fallback failure" };
		});
	};
	ASSERT_NO_THROW (destroy ());
}

/*
 * Assigning over a callback ends what it held the way destroying it does: with a fallback the old function still hears an outcome, without one it is dropped.
 * The fallback runs once the new function is in place, so a call it makes through the callback reaches the new function. Assigning a callback to itself changes nothing
 */
TEST (callback, move_assignment)
{
	int first = 0;
	int second = 0;

	// The first function has a fallback, which calls whatever the callback holds by then before it tells the first function
	nano::callback<void (int)> callback{ [&first] (int value) {
		first = value;
	} };
	callback.fallback ([&callback] (nano::callback<void (int)> dropped) {
		callback (2);
		dropped (-1);
	});

	// Assigned to itself it keeps its function, and the fallback stays unused
	auto & same = callback;
	callback = std::move (same);
	ASSERT_TRUE (callback);
	ASSERT_EQ (0, first);

	// Replacing it uncalled runs the fallback with the second function already in place: the second hears the call made from there, the first the fallback's own
	callback = nano::callback<void (int)>{ [&second] (int value) {
		second = value;
	} };
	ASSERT_EQ (-1, first);
	ASSERT_EQ (2, second);
	ASSERT_FALSE (callback);

	// A function without a fallback is dropped without a call when it is replaced, and what it captured goes with it
	auto const capture = std::make_shared<int> (7);
	int third = 0;
	callback = nano::callback<void (int)>{ [capture, &third] (int value) {
		third = value;
	} };
	ASSERT_TRUE (callback);
	ASSERT_EQ (2, capture.use_count ());
	callback = nullptr;
	ASSERT_FALSE (callback);
	ASSERT_EQ (1, capture.use_count ());
	ASSERT_EQ (0, third);
}

/*
 * A callback keeps its own fallback when a holder binds arguments onto it: if the holder's callback goes away uncalled and has no fallback of its own, the original's still runs
 */
TEST (callback, fallback_survives_binding)
{
	std::string heard;
	nano::callback<void (std::string const &, int)> original{ [&heard] (std::string const & name, int result) {
		heard = name + "=" + std::to_string (result);
	} };
	original.fallback ([] (nano::callback<void (std::string const &, int)> dropped) {
		dropped ("nobody", -1);
	});

	// The holder binds the name and then goes away without reporting
	{
		nano::callback<void (int)> bound{ nano::wrap_move_only (std::move (original)), std::string{ "attempt" } };
		ASSERT_TRUE (heard.empty ());
	}
	ASSERT_EQ ("nobody=-1", heard);
}
