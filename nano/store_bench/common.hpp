#pragma once

#include <nano/lib/common.hpp>
#include <nano/lib/logging.hpp>
#include <nano/lib/numbers.hpp>
#include <nano/lib/stats.hpp>
#include <nano/secure/generate_cache_flags.hpp>
#include <nano/secure/network_params.hpp>
#include <nano/store/fwd.hpp>

#include <chrono>
#include <cstdint>
#include <deque>
#include <filesystem>
#include <memory>
#include <string>
#include <utility>
#include <vector>

namespace nano
{
class block;
class ledger;
}

namespace nano::store_bench
{
// A ledger database on disk
struct ledger_location
{
	std::filesystem::path path; // Data directory holding data.ldb or the rocksdb folder
	nano::database_backend backend{ nano::database_backend::lmdb };
};

// Engine settings a benchmark run opens its ledger with, zero keeps the node's default
struct engine_options
{
	uint64_t rocksdb_read_cache_mb{ 0 };
	uint64_t rocksdb_write_cache_mb{ 0 };
};

// Counters of this process and of the container it runs in, zero where the platform does not offer one
struct resource_usage
{
	std::chrono::steady_clock::time_point time{};
	double cpu_user{ 0 }; // Seconds
	double cpu_system{ 0 }; // Seconds
	uint64_t major_faults{ 0 };
	uint64_t storage_read_bytes{ 0 }; // Bytes this process caused to be fetched from storage
	uint64_t storage_write_bytes{ 0 }; // Bytes this process caused to be sent to storage
	uint64_t read_calls{ 0 };
	uint64_t write_calls{ 0 };
	uint64_t device_read_bytes{ 0 }; // Bytes the container read from its block devices
	uint64_t device_write_bytes{ 0 }; // Bytes the container wrote to its block devices
	uint64_t file_cache_bytes{ 0 }; // Page cache the container holds right now
	uint64_t anonymous_bytes{ 0 }; // Process memory the container holds right now

	static resource_usage now ();
};

// What a stretch of work between two readings cost, ready to be printed
struct resource_delta
{
	double seconds{ 0 };
	double cpu_user{ 0 };
	double cpu_system{ 0 };
	uint64_t major_faults{ 0 };
	uint64_t storage_read_bytes{ 0 };
	uint64_t storage_write_bytes{ 0 };
	uint64_t read_calls{ 0 };
	uint64_t write_calls{ 0 };
	uint64_t device_read_bytes{ 0 };
	uint64_t device_write_bytes{ 0 };
	uint64_t file_cache_bytes{ 0 }; // At the end of the stretch
	uint64_t anonymous_bytes{ 0 }; // At the end of the stretch

	static resource_delta between (resource_usage const & before, resource_usage const & after);
	// The counters as the members of a JSON object, without the braces
	std::string json () const;
};

// A ledger opened for a benchmark, with everything it needs kept alive
class opened_ledger final
{
public:
	opened_ledger (ledger_location const &, nano::network_params const &, engine_options const & = {}, bool read_only = false);
	~opened_ledger ();

	nano::logger logger;
	nano::stats stats;
	nano::network_params params;
	std::unique_ptr<nano::store::ledger_store> store;
	std::unique_ptr<nano::ledger> ledger;
};

// Raw backend of the given engine at the location, not opened yet
std::unique_ptr<nano::store::backend> make_backend (ledger_location const &, nano::logger &, engine_options const & = {});

// Blocks without their sidebands, in the order given
void write_blocks (std::filesystem::path const &, std::deque<std::shared_ptr<nano::block>> const &);
std::deque<std::shared_ptr<nano::block>> read_blocks (std::filesystem::path const &);

// Value at the given fraction of the sorted samples, zero when there are none
uint64_t percentile (std::vector<uint64_t> const & sorted, double fraction);
}
