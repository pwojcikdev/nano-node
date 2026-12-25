#include <nano/lib/external_sorter.hpp>
#include <nano/lib/files.hpp>

#include <gtest/gtest.h>

#include <algorithm>
#include <cstring>
#include <random>
#include <string>
#include <thread>
#include <vector>

namespace
{
using entry = std::pair<std::vector<uint8_t>, std::vector<uint8_t>>;

std::vector<uint8_t> to_bytes (std::string const & text)
{
	return { text.begin (), text.end () };
}

// Everything the sorter gives back, in the order it gives it
std::vector<entry> merged (nano::external_sorter & sorter)
{
	std::vector<entry> result;
	sorter.merge ([&result] (std::span<uint8_t const> key, std::span<uint8_t const> value) {
		result.emplace_back (std::vector<uint8_t>{ key.begin (), key.end () }, std::vector<uint8_t>{ value.begin (), value.end () });
	});
	return result;
}
}

/*
 * Entries added by several threads through small buffers come back complete and in key order,
 * however many runs they were spread over
 */
TEST (external_sorter, sorts_across_runs)
{
	nano::external_sorter sorter{ nano::unique_path () / "sort" };

	// Four threads add keys in random order through buffers that hold only a few entries each
	constexpr size_t threads = 4;
	constexpr size_t per_thread = 2000;
	std::vector<std::thread> workers;
	for (size_t thread = 0; thread < threads; ++thread)
	{
		workers.emplace_back ([&sorter, thread] {
			std::vector<uint32_t> numbers (per_thread);
			for (size_t i = 0; i < per_thread; ++i)
			{
				numbers[i] = static_cast<uint32_t> (thread * per_thread + i);
			}
			std::shuffle (numbers.begin (), numbers.end (), std::mt19937{ static_cast<uint32_t> (thread) });

			nano::external_sorter::writer writer{ sorter, /* buffer_size */ 4096 };
			for (auto const number : numbers)
			{
				auto const key = to_bytes ("key-" + std::string (10 - std::to_string (number).size (), '0') + std::to_string (number));
				auto const value = to_bytes ("value-" + std::to_string (number));
				writer.add (key, value);
			}
		});
	}
	for (auto & worker : workers)
	{
		worker.join ();
	}

	// The small buffers forced many runs
	ASSERT_EQ (threads * per_thread, sorter.entries ());
	ASSERT_GT (sorter.runs (), threads);

	// Every entry comes back once, in ascending key order, with its own value
	auto const entries = merged (sorter);
	ASSERT_EQ (threads * per_thread, entries.size ());
	for (size_t i = 0; i < entries.size (); ++i)
	{
		auto const expected_key = to_bytes ("key-" + std::string (10 - std::to_string (i).size (), '0') + std::to_string (i));
		ASSERT_EQ (expected_key, entries[i].first);
		ASSERT_EQ (to_bytes ("value-" + std::to_string (i)), entries[i].second);
	}
}

/*
 * Keys order bytewise with a shorter key ahead of the longer keys it starts,
 * and entries sharing a key come out next to each other even from different runs
 */
TEST (external_sorter, key_order_and_equal_keys)
{
	nano::external_sorter sorter{ nano::unique_path () / "sort" };

	// Two writers put the same key into different runs, among keys of differing length and an empty value
	{
		nano::external_sorter::writer first{ sorter, /* buffer_size */ 1024 };
		nano::external_sorter::writer second{ sorter, /* buffer_size */ 1024 };
		first.add (to_bytes ("b"), to_bytes ("1"));
		first.add (to_bytes ("ab"), to_bytes (""));
		second.add (to_bytes ("b"), to_bytes ("2"));
		second.add (to_bytes ("a"), to_bytes ("3"));
		second.add (std::vector<uint8_t>{ 0xff, 0x00 }, to_bytes ("4"));
		second.add (std::vector<uint8_t>{ 0xff }, to_bytes ("5"));
	}
	ASSERT_EQ (2, sorter.runs ());

	// The order is that of the key bytes, the two entries under "b" follow one another
	auto const entries = merged (sorter);
	ASSERT_EQ (6, entries.size ());
	ASSERT_EQ (to_bytes ("a"), entries[0].first);
	ASSERT_EQ (to_bytes ("ab"), entries[1].first);
	ASSERT_TRUE (entries[1].second.empty ());
	ASSERT_EQ (to_bytes ("b"), entries[2].first);
	ASSERT_EQ (to_bytes ("b"), entries[3].first);
	ASSERT_NE (entries[2].second, entries[3].second);
	ASSERT_EQ ((std::vector<uint8_t>{ 0xff }), entries[4].first);
	ASSERT_EQ ((std::vector<uint8_t>{ 0xff, 0x00 }), entries[5].first);
}

/*
 * A sorter nothing was added to merges to nothing, and its directory is gone once it is destroyed
 */
TEST (external_sorter, empty_and_cleanup)
{
	auto const directory = nano::unique_path () / "sort";
	{
		// A writer without entries writes no run
		nano::external_sorter sorter{ directory };
		{
			nano::external_sorter::writer writer{ sorter, /* buffer_size */ 1024 };
		}
		ASSERT_EQ (0, sorter.runs ());
		ASSERT_TRUE (merged (sorter).empty ());

		// A run file exists while the sorter holds entries
		{
			nano::external_sorter::writer writer{ sorter, /* buffer_size */ 1024 };
			writer.add (to_bytes ("key"), to_bytes ("value"));
		}
		ASSERT_EQ (1, sorter.runs ());
		ASSERT_TRUE (std::filesystem::exists (directory));
	}

	// Destroying the sorter removed its run files
	ASSERT_FALSE (std::filesystem::exists (directory));
}
