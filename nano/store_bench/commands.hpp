#pragma once

#include <nano/store/common.hpp>
#include <nano/store_bench/common.hpp>

#include <cstdint>
#include <filesystem>
#include <string>

namespace nano::store_bench
{
// What a serving request asks for
enum class request_kind : uint8_t
{
	account_blocks = 1, // Blocks of an account from its first block on
	chain_blocks = 2, // Blocks following a given block of some account
	single_block = 3, // One block by hash
	block_account = 4, // Account information of the account owning a block
};

// One request of a serving workload
struct request
{
	request_kind kind;
	nano::uint256_union start; // Account or block hash the request names
};

struct migrate_options
{
	ledger_location source;
	ledger_location destination;
	nano::store::block_layout layout{ nano::store::block_layout::position };
	std::filesystem::path scratch;
	size_t threads{ 8 };
	uint64_t sort_memory{ 2ULL * 1024 * 1024 * 1024 };
	bool compute_topology{ false };
};

struct generate_options
{
	ledger_location ledger;
	size_t accounts{ 1000 };
	size_t blocks{ 20000 };
	uint64_t seed{ 1 };
};

struct tail_options
{
	ledger_location ledger;
	std::filesystem::path output;
	size_t count{ 1'000'000 };
};

struct requests_options
{
	ledger_location ledger;
	std::filesystem::path output;
	size_t count{ 10000 }; // Requests of each kind
	uint64_t seed{ 1 };
};

struct workload_options
{
	ledger_location ledger;
	engine_options engine;
	std::filesystem::path input; // Block file or request file
	size_t batch{ 256 };
	size_t limit{ 0 }; // Items of the input to use, zero for all
	size_t threads{ 1 };
	size_t interval{ 100'000 }; // Items between two progress readings
	std::string kind; // serve: the one kind of request to answer, empty for every kind
};

struct verify_options
{
	ledger_location ledger;
	ledger_location reference;
	size_t samples{ 100000 };
	uint64_t seed{ 1 };
	bool ignore_timestamps{ false }; // Set when the ledger processed its blocks at another time than the reference
	bool ignore_topology{ false }; // Set when only one of the two ledgers carries topology heights
};

// Copies a ledger into a new database with its blocks in the given layout, timing every step
int run_migrate (migrate_options const &);
// Prints the size and entry count of every table of a ledger
int run_info (ledger_location const &);
// Creates a small development network ledger with random transfers, for trying the other commands
int run_generate (generate_options const &);
// Rolls the newest blocks of a ledger back and writes them to a file in an order they can be processed again
int run_tail (tail_options const &);
// Samples a serving workload from a ledger and writes it to a file
int run_requests (requests_options const &);
// Processes the blocks of a block file into the ledger the way the block processor does
int run_process (workload_options const &);
// Cements the blocks of a block file the way the cementing set does
int run_cement (workload_options const &);
// Answers the requests of a request file the way the bootstrap server does
int run_serve (workload_options const &);
// Checks that blocks and successors sampled from the reference ledger read the same from the ledger
int run_verify (verify_options const &);
}
