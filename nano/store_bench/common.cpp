#include <nano/lib/assert.hpp>
#include <nano/lib/blocks.hpp>
#include <nano/lib/files.hpp>
#include <nano/lib/stream.hpp>
#include <nano/node/make_store.hpp>
#include <nano/node/nodeconfig.hpp>
#include <nano/secure/ledger.hpp>
#include <nano/store/ledger_store.hpp>
#include <nano/store/lmdb/backend_lmdb.hpp>
#include <nano/store/rocksdb/backend_rocksdb.hpp>
#include <nano/store_bench/common.hpp>

#include <algorithm>
#include <fstream>
#include <sstream>

#include <fmt/format.h>
#include <sys/resource.h>

namespace
{
// Value after the label on a line such as "read_bytes: 123" or "anon 123", zero when the file has no such line
uint64_t labelled_value (std::filesystem::path const & path, std::string const & label)
{
	auto file = nano::open_file (path);
	if (!file)
	{
		return 0;
	}
	std::string line;
	while (std::getline (file.value (), line))
	{
		std::istringstream stream{ line };
		std::string name;
		uint64_t value{ 0 };
		if (stream >> name >> value && (name == label || name == label + ":"))
		{
			return value;
		}
	}
	return 0;
}

// Largest value of the key over the devices listed in the container's io.stat, which is the device the others sit under
uint64_t device_bytes (std::string const & key)
{
	auto file = nano::open_file ("/sys/fs/cgroup/io.stat");
	if (!file)
	{
		return 0;
	}
	uint64_t result = 0;
	std::string line;
	while (std::getline (file.value (), line))
	{
		std::istringstream stream{ line };
		std::string field;
		while (stream >> field)
		{
			if (field.rfind (key + "=", 0) == 0)
			{
				result = std::max<uint64_t> (result, std::stoull (field.substr (key.size () + 1)));
			}
		}
	}
	return result;
}

nano::node_config make_node_config (nano::network_params const & params, nano::database_backend backend, nano::store_bench::engine_options const & options)
{
	nano::node_config config{ params };
	config.database_backend = backend;
	if (options.rocksdb_read_cache_mb != 0)
	{
		config.rocksdb_config->read_cache = static_cast<long> (options.rocksdb_read_cache_mb);
	}
	if (options.rocksdb_write_cache_mb != 0)
	{
		config.rocksdb_config->write_cache = static_cast<long> (options.rocksdb_write_cache_mb);
	}
	return config;
}
}

/*
 * resource_usage
 */

auto nano::store_bench::resource_usage::now () -> resource_usage
{
	resource_usage result;
	result.time = std::chrono::steady_clock::now ();

	rusage usage{};
	getrusage (RUSAGE_SELF, &usage);
	result.cpu_user = usage.ru_utime.tv_sec + usage.ru_utime.tv_usec / 1e6;
	result.cpu_system = usage.ru_stime.tv_sec + usage.ru_stime.tv_usec / 1e6;
	result.major_faults = static_cast<uint64_t> (usage.ru_majflt);

	result.storage_read_bytes = labelled_value ("/proc/self/io", "read_bytes");
	result.storage_write_bytes = labelled_value ("/proc/self/io", "write_bytes");
	result.read_calls = labelled_value ("/proc/self/io", "syscr");
	result.write_calls = labelled_value ("/proc/self/io", "syscw");
	result.device_read_bytes = device_bytes ("rbytes");
	result.device_write_bytes = device_bytes ("wbytes");
	result.file_cache_bytes = labelled_value ("/sys/fs/cgroup/memory.stat", "file");
	result.anonymous_bytes = labelled_value ("/sys/fs/cgroup/memory.stat", "anon");
	return result;
}

/*
 * resource_delta
 */

auto nano::store_bench::resource_delta::between (resource_usage const & before, resource_usage const & after) -> resource_delta
{
	resource_delta result;
	result.seconds = std::chrono::duration<double> (after.time - before.time).count ();
	result.cpu_user = after.cpu_user - before.cpu_user;
	result.cpu_system = after.cpu_system - before.cpu_system;
	result.major_faults = after.major_faults - before.major_faults;
	result.storage_read_bytes = after.storage_read_bytes - before.storage_read_bytes;
	result.storage_write_bytes = after.storage_write_bytes - before.storage_write_bytes;
	result.read_calls = after.read_calls - before.read_calls;
	result.write_calls = after.write_calls - before.write_calls;
	result.device_read_bytes = after.device_read_bytes - before.device_read_bytes;
	result.device_write_bytes = after.device_write_bytes - before.device_write_bytes;
	result.file_cache_bytes = after.file_cache_bytes;
	result.anonymous_bytes = after.anonymous_bytes;
	return result;
}

std::string nano::store_bench::resource_delta::json () const
{
	return fmt::format ("\"seconds\": {:.3f}, \"cpu_user\": {:.3f}, \"cpu_system\": {:.3f}, \"major_faults\": {}, \"storage_read_bytes\": {}, \"storage_write_bytes\": {}, \"read_calls\": {}, \"write_calls\": {}, \"device_read_bytes\": {}, \"device_write_bytes\": {}, \"file_cache_bytes\": {}, \"anonymous_bytes\": {}",
	seconds, cpu_user, cpu_system, major_faults, storage_read_bytes, storage_write_bytes, read_calls, write_calls, device_read_bytes, device_write_bytes, file_cache_bytes, anonymous_bytes);
}

/*
 * opened_ledger
 */

nano::store_bench::opened_ledger::opened_ledger (ledger_location const & location, nano::network_params const & params_a, engine_options const & options, bool read_only) :
	stats{ logger },
	params{ params_a }
{
	auto const config = make_node_config (params, location.backend, options);
	store = nano::make_store (logger, stats, location.path, params.ledger, read_only, /* add_db_postfix */ true, config);

	// The balance check walks every account and receivable, which a benchmark run has no use for
	auto cache = nano::generate_cache_flags::all_enabled ();
	cache.consistency_check = false;
	ledger = std::make_unique<nano::ledger> (*store, params, stats, logger, nano::ledger_options{ .generate_cache = cache });
}

nano::store_bench::opened_ledger::~opened_ledger () = default;

/*
 *
 */

std::unique_ptr<nano::store::backend> nano::store_bench::make_backend (ledger_location const & location, nano::logger & logger, engine_options const & options)
{
	nano::network_params const params{ nano::get_active_network () };
	auto const config = make_node_config (params, location.backend, options);
	auto const database_path = nano::database_path_for_backend (location.path, location.backend);
	std::filesystem::create_directories (location.path);
	if (location.backend == nano::database_backend::lmdb)
	{
		return std::make_unique<nano::store::lmdb::backend_lmdb> (database_path, *config.lmdb_config, logger);
	}
	return std::make_unique<nano::store::rocksdb::backend_rocksdb> (database_path, *config.rocksdb_config, logger);
}

void nano::store_bench::write_blocks (std::filesystem::path const & path, std::deque<std::shared_ptr<nano::block>> const & blocks)
{
	std::ofstream file{ path, std::ios::binary | std::ios::trunc };
	release_assert (file.is_open (), "block file could not be created", path.string ());
	uint64_t const count = blocks.size ();
	file.write (reinterpret_cast<char const *> (&count), sizeof (count));
	for (auto const & block : blocks)
	{
		nano::stream_writer stream;
		nano::serialize_block (stream, *block);
		auto const bytes = stream.release ();
		uint32_t const size = static_cast<uint32_t> (bytes.size ());
		file.write (reinterpret_cast<char const *> (&size), sizeof (size));
		file.write (reinterpret_cast<char const *> (bytes.data ()), bytes.size ());
	}
	release_assert (file.good (), "block file could not be written", path.string ());
}

std::deque<std::shared_ptr<nano::block>> nano::store_bench::read_blocks (std::filesystem::path const & path)
{
	std::ifstream file{ path, std::ios::binary };
	release_assert (file.is_open (), "block file could not be opened", path.string ());
	uint64_t count{ 0 };
	file.read (reinterpret_cast<char *> (&count), sizeof (count));
	std::deque<std::shared_ptr<nano::block>> result;
	std::vector<uint8_t> bytes;
	for (uint64_t index = 0; index < count; ++index)
	{
		uint32_t size{ 0 };
		file.read (reinterpret_cast<char *> (&size), sizeof (size));
		bytes.resize (size);
		file.read (reinterpret_cast<char *> (bytes.data ()), size);
		release_assert (file.good (), "block file is truncated", path.string ());
		nano::stream_reader stream{ bytes };
		auto block = nano::deserialize_block (stream);
		release_assert (block != nullptr, "block file holds a block that does not parse", path.string ());
		result.push_back (std::move (block));
	}
	return result;
}

uint64_t nano::store_bench::percentile (std::vector<uint64_t> const & sorted, double fraction)
{
	if (sorted.empty ())
	{
		return 0;
	}
	auto const index = std::min (sorted.size () - 1, static_cast<size_t> (fraction * sorted.size ()));
	return sorted[index];
}
