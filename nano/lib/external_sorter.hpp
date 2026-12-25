#pragma once

#include <atomic>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <memory>
#include <mutex>
#include <span>
#include <vector>

namespace nano
{
/**
 * Sorts more entries than fit in memory.
 * Writers collect entries, each sorts what it holds and writes it to a run file whenever its buffer fills up.
 * Merging the runs gives every entry in key order.
 */
class external_sorter final
{
public:
	using entry_callback = std::function<void (std::span<uint8_t const> key, std::span<uint8_t const> value)>;

	// Keeps its run files in the given directory, which it creates and removes again
	explicit external_sorter (std::filesystem::path const & directory);
	~external_sorter ();

	external_sorter (external_sorter const &) = delete;
	external_sorter & operator= (external_sorter const &) = delete;

	// Collects the entries of one thread; several writers may fill the same sorter at once
	class writer final
	{
	public:
		// Holds up to `buffer_size` bytes of entries in memory before writing a run
		writer (external_sorter &, size_t buffer_size);
		~writer ();

		writer (writer const &) = delete;
		writer & operator= (writer const &) = delete;

		void add (std::span<uint8_t const> key, std::span<uint8_t const> value);
		// Writes the entries still held in memory to a run
		void flush ();

	private:
		// Leading key bytes as a number that orders like the bytes, and where the entry starts in the buffer
		struct slot
		{
			uint64_t prefix;
			uint64_t offset;
		};

		external_sorter & sorter;
		size_t const buffer_size;
		std::vector<uint8_t> buffer;
		std::vector<slot> slots;
	};

	// Walks the merged entries one at a time in ascending bytewise key order, entries with equal keys follow one another
	class cursor final
	{
	public:
		explicit cursor (external_sorter const &);
		~cursor ();

		cursor (cursor const &) = delete;
		cursor & operator= (cursor const &) = delete;

		// Moves to the next entry, false when there is none; the first call moves to the first entry
		bool next ();
		// Key and value of the entry the cursor is at, valid until the next call to `next`
		[[nodiscard]] std::span<uint8_t const> key () const;
		[[nodiscard]] std::span<uint8_t const> value () const;

	private:
		class state;
		std::unique_ptr<state> impl;
	};

	// Calls back with every entry in the order a cursor walks them; may be called more than once
	void merge (entry_callback const &) const;

	// Entries added so far
	[[nodiscard]] uint64_t entries () const;
	// Key and value bytes added so far
	[[nodiscard]] uint64_t bytes () const;
	// Run files written so far
	[[nodiscard]] size_t runs () const;

private:
	// Path for the next run file
	[[nodiscard]] std::filesystem::path next_run ();

	std::filesystem::path const directory;
	mutable std::mutex mutex;
	std::vector<std::filesystem::path> run_files;
	std::atomic<uint64_t> entry_count{ 0 };
	std::atomic<uint64_t> byte_count{ 0 };
};
}
