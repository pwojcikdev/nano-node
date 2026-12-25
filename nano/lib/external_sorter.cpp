#include <nano/lib/assert.hpp>
#include <nano/lib/external_sorter.hpp>

#include <algorithm>
#include <array>
#include <cstdio>
#include <cstring>
#include <limits>
#include <memory>
#include <optional>
#include <queue>

namespace
{
// Sizes of an entry's key and value, written ahead of their bytes
struct entry_header
{
	uint16_t key_size;
	uint32_t value_size;
};

constexpr size_t header_size = sizeof (uint16_t) + sizeof (uint32_t);
constexpr size_t file_buffer_size = 4 * 1024 * 1024;

void write_header (uint8_t * target, entry_header const & header)
{
	std::memcpy (target, &header.key_size, sizeof (header.key_size));
	std::memcpy (target + sizeof (header.key_size), &header.value_size, sizeof (header.value_size));
}

entry_header read_header (uint8_t const * source)
{
	entry_header result;
	std::memcpy (&result.key_size, source, sizeof (result.key_size));
	std::memcpy (&result.value_size, source + sizeof (result.key_size), sizeof (result.value_size));
	return result;
}

// First key bytes as a big endian number, short keys are padded with zeros
uint64_t key_prefix (std::span<uint8_t const> key)
{
	uint64_t result = 0;
	for (size_t i = 0; i < sizeof (result); ++i)
	{
		result = (result << 8) | (i < key.size () ? key[i] : 0);
	}
	return result;
}

int compare_keys (std::span<uint8_t const> first, std::span<uint8_t const> second)
{
	auto const common = std::min (first.size (), second.size ());
	auto const order = common == 0 ? 0 : std::memcmp (first.data (), second.data (), common);
	if (order != 0)
	{
		return order;
	}
	return first.size () < second.size () ? -1 : (first.size () > second.size () ? 1 : 0);
}

struct file_closer
{
	void operator() (std::FILE * file) const
	{
		std::fclose (file);
	}
};
using file_handle = std::unique_ptr<std::FILE, file_closer>;

// Reads the entries of one run file in order
class run_reader final
{
public:
	explicit run_reader (std::filesystem::path const & path);

	// Moves to the next entry, false at the end of the run
	bool next ();
	std::span<uint8_t const> key () const;
	std::span<uint8_t const> value () const;

private:
	std::vector<char> file_buffer; // Declared ahead of the file, which uses it until closed
	file_handle file;
	std::vector<uint8_t> entry;
	size_t key_size{ 0 };
};

run_reader::run_reader (std::filesystem::path const & path) :
	file_buffer (file_buffer_size / 4),
	file{ std::fopen (path.string ().c_str (), "rb") }
{
	release_assert (file != nullptr, "sort run could not be opened", path.string ());
	std::setvbuf (file.get (), file_buffer.data (), _IOFBF, file_buffer.size ());
}

bool run_reader::next ()
{
	std::array<uint8_t, header_size> header_bytes;
	auto const header_read = std::fread (header_bytes.data (), 1, header_bytes.size (), file.get ());
	if (header_read == 0)
	{
		release_assert (std::ferror (file.get ()) == 0, "sort run could not be read");
		return false;
	}
	release_assert (header_read == header_bytes.size (), "sort run is truncated");
	auto const header = read_header (header_bytes.data ());
	key_size = header.key_size;
	entry.resize (static_cast<size_t> (header.key_size) + header.value_size);
	auto const entry_read = std::fread (entry.data (), 1, entry.size (), file.get ());
	release_assert (entry_read == entry.size (), "sort run is truncated");
	return true;
}

std::span<uint8_t const> run_reader::key () const
{
	return std::span<uint8_t const>{ entry }.first (key_size);
}

std::span<uint8_t const> run_reader::value () const
{
	return std::span<uint8_t const>{ entry }.subspan (key_size);
}
}

/*
 * external_sorter
 */

nano::external_sorter::external_sorter (std::filesystem::path const & directory_a) :
	directory{ directory_a }
{
	std::filesystem::create_directories (directory);
}

nano::external_sorter::~external_sorter ()
{
	// Only the runs this sorter wrote go, and the directory with them when nothing else is in it
	std::error_code ignored;
	for (auto const & file : run_files)
	{
		std::filesystem::remove (file, ignored);
	}
	std::filesystem::remove (directory, ignored);
}

void nano::external_sorter::merge (entry_callback const & callback) const
{
	cursor walker{ *this };
	uint64_t merged = 0;
	while (walker.next ())
	{
		callback (walker.key (), walker.value ());
		++merged;
	}
	release_assert (merged == entry_count, "sort runs gave back another number of entries than were added");
}

uint64_t nano::external_sorter::entries () const
{
	return entry_count;
}

uint64_t nano::external_sorter::bytes () const
{
	return byte_count;
}

size_t nano::external_sorter::runs () const
{
	std::lock_guard guard{ mutex };
	return run_files.size ();
}

std::filesystem::path nano::external_sorter::next_run ()
{
	std::lock_guard guard{ mutex };
	auto path = directory / ("run-" + std::to_string (run_files.size ()));
	run_files.push_back (path);
	return path;
}

/*
 * external_sorter::writer
 */

nano::external_sorter::writer::writer (external_sorter & sorter_a, size_t buffer_size_a) :
	sorter{ sorter_a },
	buffer_size{ buffer_size_a }
{
	buffer.reserve (buffer_size);
}

nano::external_sorter::writer::~writer ()
{
	flush ();
}

void nano::external_sorter::writer::add (std::span<uint8_t const> key, std::span<uint8_t const> value)
{
	release_assert (key.size () <= std::numeric_limits<uint16_t>::max ());
	release_assert (value.size () <= std::numeric_limits<uint32_t>::max ());

	// An entry takes its bytes and a slot for sorting it
	auto const size = header_size + key.size () + value.size ();
	auto const held = buffer.size () + slots.size () * sizeof (slot);
	if (!buffer.empty () && held + size + sizeof (slot) > buffer_size)
	{
		flush ();
	}

	auto const offset = buffer.size ();
	buffer.resize (offset + size);
	write_header (buffer.data () + offset, { static_cast<uint16_t> (key.size ()), static_cast<uint32_t> (value.size ()) });
	std::memcpy (buffer.data () + offset + header_size, key.data (), key.size ());
	if (!value.empty ())
	{
		std::memcpy (buffer.data () + offset + header_size + key.size (), value.data (), value.size ());
	}
	slots.push_back ({ key_prefix (key), offset });

	++sorter.entry_count;
	sorter.byte_count += key.size () + value.size ();
}

void nano::external_sorter::writer::flush ()
{
	if (slots.empty ())
	{
		return;
	}

	auto const key_at = [this] (slot const & slot) {
		auto const header = read_header (buffer.data () + slot.offset);
		return std::span<uint8_t const>{ buffer.data () + slot.offset + header_size, header.key_size };
	};
	std::sort (slots.begin (), slots.end (), [&key_at] (slot const & first, slot const & second) {
		if (first.prefix != second.prefix)
		{
			return first.prefix < second.prefix;
		}
		return compare_keys (key_at (first), key_at (second)) < 0;
	});

	auto const path = sorter.next_run ();
	file_handle file{ std::fopen (path.string ().c_str (), "wb") };
	release_assert (file != nullptr, "sort run could not be created", path.string ());
	std::vector<char> file_buffer (file_buffer_size);
	std::setvbuf (file.get (), file_buffer.data (), _IOFBF, file_buffer.size ());
	for (auto const & slot : slots)
	{
		auto const header = read_header (buffer.data () + slot.offset);
		auto const size = header_size + header.key_size + header.value_size;
		auto const written = std::fwrite (buffer.data () + slot.offset, 1, size, file.get ());
		release_assert (written == size, "sort run could not be written", path.string ());
	}
	release_assert (std::fflush (file.get ()) == 0, "sort run could not be written", path.string ());
	file.reset ();

	buffer.clear ();
	slots.clear ();
}

/*
 * external_sorter::cursor
 */

// The open runs and which of them comes next
class nano::external_sorter::cursor::state final
{
public:
	explicit state (std::vector<std::filesystem::path> const & files);

	bool next ();

	std::vector<std::unique_ptr<run_reader>> readers;

	// Orders run indices so that the run with the smallest current key is on top
	struct later
	{
		std::vector<std::unique_ptr<run_reader>> const * readers;
		bool operator() (size_t first, size_t second) const;
	};
	std::priority_queue<size_t, std::vector<size_t>, later> pending;
	std::optional<size_t> current;
};

nano::external_sorter::cursor::state::state (std::vector<std::filesystem::path> const & files) :
	pending{ later{ &readers } }
{
	readers.reserve (files.size ());
	for (auto const & file : files)
	{
		readers.push_back (std::make_unique<run_reader> (file));
	}
	for (size_t index = 0; index < readers.size (); ++index)
	{
		if (readers[index]->next ())
		{
			pending.push (index);
		}
	}
}

bool nano::external_sorter::cursor::state::later::operator() (size_t first, size_t second) const
{
	return compare_keys ((*readers)[first]->key (), (*readers)[second]->key ()) > 0;
}

bool nano::external_sorter::cursor::state::next ()
{
	// The run the last entry came from rejoins the others with its next entry
	if (current && readers[current.value ()]->next ())
	{
		pending.push (current.value ());
	}
	if (pending.empty ())
	{
		current.reset ();
		return false;
	}
	current = pending.top ();
	pending.pop ();
	return true;
}

nano::external_sorter::cursor::cursor (external_sorter const & sorter)
{
	std::vector<std::filesystem::path> files;
	{
		std::lock_guard guard{ sorter.mutex };
		files = sorter.run_files;
	}
	impl = std::make_unique<state> (files);
}

nano::external_sorter::cursor::~cursor () = default;

bool nano::external_sorter::cursor::next ()
{
	return impl->next ();
}

std::span<uint8_t const> nano::external_sorter::cursor::key () const
{
	release_assert (impl->current.has_value ());
	return impl->readers[impl->current.value ()]->key ();
}

std::span<uint8_t const> nano::external_sorter::cursor::value () const
{
	release_assert (impl->current.has_value ());
	return impl->readers[impl->current.value ()]->value ();
}
