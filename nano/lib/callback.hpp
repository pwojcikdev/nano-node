#pragma once

#include <nano/lib/assert.hpp>

#include <atomic>
#include <concepts>
#include <cstddef>
#include <functional>
#include <memory>
#include <type_traits>
#include <utility>

namespace nano
{
template <typename Signature>
class callback;

template <typename Signature>
class repeating_callback;

// Logs the exception being handled, which the function or the fallback of a callback threw; called from a catch block
void log_callback_exception () noexcept;

// What a callback of `Signature` can wrap: anything callable with `Args` that is not such a callback itself
template <typename Function, typename Signature, typename... Args>
concept callback_target = !std::same_as<std::remove_cvref_t<Function>, callback<Signature>> && std::invocable<std::decay_t<Function> &, Args...>;

// What a repeating callback of `Signature` can wrap: anything callable with `Args` that is not such a repeating callback itself
template <typename Function, typename Signature, typename... Args>
concept repeating_callback_target = !std::same_as<std::remove_cvref_t<Function>, repeating_callback<Signature>> && std::invocable<std::decay_t<Function> &, Args...>;

/**
 * A function to call once with the outcome of an operation; one that is called any number of times is a repeating_callback.
 * It may be empty, and then a call does nothing, so its holder needs no null check.
 * A call runs the function and lets go of it and of what it captured. A second call is a bug and does nothing.
 * A function that throws is logged and the exception goes no further.
 * Move-only, since one holder at a time owes the function its call.
 * With a fallback set, a callback that is destroyed or assigned over before any call is handed to the fallback, which decides how and where the function still hears an outcome.
 * The fallback runs on whatever thread that happens and under whatever locks are held there, so it should pass the callback on rather than call it in place.
 * A callback with a fallback must not be left where it can be destroyed after what the fallback uses, such as a handler still pending when its io_context is destroyed.
 */
template <typename... Args>
class callback<void (Args...)> final
{
public:
	// The plain function a callback stands in for
	using function_type = std::function<void (Args...)>;

	// What a callback that was never called is handed to
	using fallback_type = std::function<void (callback)>;

	callback () = default;
	callback (std::nullptr_t);

	// Holds the target in a std::function, with `bound` passed ahead of the call's arguments
	template <typename Function, typename... Bound>
		requires callback_target<Function, void (Args...), std::decay_t<Bound> &..., Args...>
	callback (Function && target, Bound &&... bound);

	~callback ();

	callback (callback && other) noexcept;
	callback & operator= (callback && other) noexcept;

	// Sets what this callback is handed to if it goes away before any call, where it would otherwise be dropped
	void fallback (fallback_type fallback);

	// Runs the function with the outcome and lets go of it
	void invoke (Args... args);
	// Same as `invoke`
	void operator() (Args... args);

	// Whether a function is still waiting for its call
	explicit operator bool () const;

private:
	// Runs the function with the outcome, for both ways of calling
	template <typename... Values>
	void deliver (Values &&... values);

	// Hands a callback that was never called to its fallback, if it has one
	void drop () noexcept;

private:
	function_type function;
	fallback_type fallback_function;

	// Called or moved away, so nothing more may go through this one
	bool spent{ false };
};

/**
 * A function that may be called any number of times; one that is called once is a callback.
 * It may be empty, and then a call does nothing, so its holder needs no null check.
 * A function that throws is logged and the exception goes no further.
 * Copies share the function, which therefore has to be safe to call from wherever its copies are called.
 * With a fallback set, a function that no copy ever called is handed to the fallback as a callback when the last copy goes away, on whatever thread that happens.
 */
template <typename... Args>
class repeating_callback<void (Args...)> final
{
public:
	// The plain function a repeating callback stands in for
	using function_type = std::function<void (Args...)>;

	// What a function that was never called is handed to, as a callback
	using fallback_type = std::function<void (callback<void (Args...)>)>;

	repeating_callback () = default;
	repeating_callback (std::nullptr_t);

	// Holds the target in a std::function; an empty std::function or function pointer makes an empty one
	template <typename Function>
		requires repeating_callback_target<Function, void (Args...), Args...>
	repeating_callback (Function && target);

	// Sets what the function is handed to if the last copy goes away and none was ever called
	void fallback (fallback_type fallback);

	// Runs the function
	void invoke (Args... args) const;
	// Same as `invoke`
	void operator() (Args... args) const;

	// Whether there is a function to call
	explicit operator bool () const;

private:
	// Runs the function, for both ways of calling
	template <typename... Values>
	void deliver (Values &&... values) const;

	// What the copies share
	struct shared_state
	{
		~shared_state ();

		function_type function;
		fallback_type fallback;
		std::atomic<bool> called{ false };
	};

	std::shared_ptr<shared_state> state;
};

/*
 * callback
 */

template <typename... Args>
callback<void (Args...)>::callback (std::nullptr_t)
{
}

template <typename... Args>
template <typename Function, typename... Bound>
	requires callback_target<Function, void (Args...), std::decay_t<Bound> &..., Args...>
callback<void (Args...)>::callback (Function && target, Bound &&... bound)
{
	if constexpr (sizeof...(Bound) == 0)
	{
		function = std::forward<Function> (target);
	}
	else
	{
		function = std::bind_front (std::forward<Function> (target), std::forward<Bound> (bound)...);
	}
}

template <typename... Args>
callback<void (Args...)>::~callback ()
{
	drop ();
}

template <typename... Args>
callback<void (Args...)>::callback (callback && other) noexcept :
	function{ std::exchange (other.function, nullptr) },
	fallback_function{ std::exchange (other.fallback_function, nullptr) },
	spent{ std::exchange (other.spent, true) }
{
}

template <typename... Args>
auto callback<void (Args...)>::operator= (callback && other) noexcept -> callback &
{
	if (this == &other)
	{
		return *this;
	}

	// What this one held goes the way a destroyed one does, once the new function is in place and this call is over, since a fallback may reach back into this callback
	callback replaced{ std::move (*this) };

	function = std::exchange (other.function, nullptr);
	fallback_function = std::exchange (other.fallback_function, nullptr);
	spent = std::exchange (other.spent, true);

	return *this;
}

template <typename... Args>
void callback<void (Args...)>::fallback (fallback_type fallback)
{
	fallback_function = std::move (fallback);
}

template <typename... Args>
void callback<void (Args...)>::invoke (Args... args)
{
	deliver (std::forward<Args> (args)...);
}

template <typename... Args>
void callback<void (Args...)>::operator() (Args... args)
{
	deliver (std::forward<Args> (args)...);
}

template <typename... Args>
callback<void (Args...)>::operator bool () const
{
	return static_cast<bool> (function);
}

template <typename... Args>
template <typename... Values>
void callback<void (Args...)>::deliver (Values &&... values)
{
	debug_assert (!spent, "callback invoked twice, or after it was moved away");
	spent = true;

	// Taken out before it runs, so what the function captured goes when this returns
	auto const taken = std::exchange (function, nullptr);
	fallback_function = nullptr;

	if (!taken)
	{
		return;
	}

	// The arguments are handed over inside, so a failure to pass one is contained like a failure of the function
	try
	{
		taken (std::forward<Values> (values)...);
	}
	catch (...)
	{
		log_callback_exception ();
	}
}

template <typename... Args>
void callback<void (Args...)>::drop () noexcept
{
	auto const handler = std::exchange (fallback_function, nullptr);
	if (!function || !handler)
	{
		return;
	}

	try
	{
		// It goes on without the fallback, so it cannot come back here
		handler (callback{ std::move (*this) });
	}
	catch (...)
	{
		log_callback_exception ();
	}
}

/*
 * repeating_callback
 */

template <typename... Args>
repeating_callback<void (Args...)>::repeating_callback (std::nullptr_t)
{
}

template <typename... Args>
template <typename Function>
	requires repeating_callback_target<Function, void (Args...), Args...>
repeating_callback<void (Args...)>::repeating_callback (Function && target)
{
	function_type function{ std::forward<Function> (target) };
	if (!function)
	{
		return;
	}

	state = std::make_shared<shared_state> ();
	state->function = std::move (function);
}

template <typename... Args>
void repeating_callback<void (Args...)>::fallback (fallback_type fallback)
{
	if (state)
	{
		state->fallback = std::move (fallback);
	}
}

template <typename... Args>
void repeating_callback<void (Args...)>::invoke (Args... args) const
{
	deliver (std::forward<Args> (args)...);
}

template <typename... Args>
void repeating_callback<void (Args...)>::operator() (Args... args) const
{
	deliver (std::forward<Args> (args)...);
}

template <typename... Args>
template <typename... Values>
void repeating_callback<void (Args...)>::deliver (Values &&... values) const
{
	// Held for the length of the call, so the function may let go of the last copy of its own callback while it runs
	auto const held = state;
	if (!held)
	{
		return;
	}

	// Counts as called even if the function throws, it has heard an outcome
	held->called = true;

	// The arguments are handed over inside, so a failure to pass one is contained like a failure of the function
	try
	{
		held->function (std::forward<Values> (values)...);
	}
	catch (...)
	{
		log_callback_exception ();
	}
}

template <typename... Args>
repeating_callback<void (Args...)>::operator bool () const
{
	return state != nullptr;
}

template <typename... Args>
repeating_callback<void (Args...)>::shared_state::~shared_state ()
{
	// The last copy is gone, and only a function that none of them called goes to the fallback
	if (called || !fallback)
	{
		return;
	}

	try
	{
		fallback (callback<void (Args...)>{ std::move (function) });
	}
	catch (...)
	{
		log_callback_exception ();
	}
}
}
