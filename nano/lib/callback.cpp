#include <nano/lib/callback.hpp>
#include <nano/lib/logging.hpp>

#include <exception>

void nano::log_callback_exception () noexcept
{
	try
	{
		// Rethrown to tell what kind of exception it is
		try
		{
			throw;
		}
		catch (std::exception const & ex)
		{
			nano::default_logger ().error (nano::log::type::generic, "Callback threw an exception: {}", ex.what ());
		}
		catch (...)
		{
			nano::default_logger ().error (nano::log::type::generic, "Callback threw an unknown exception");
		}
	}
	catch (...)
	{
		// Logging can fail too, before it is set up for one, and the exception stays contained all the same
	}
}
