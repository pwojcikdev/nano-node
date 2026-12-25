#include <nano/lib/config.hpp>
#include <nano/lib/logging.hpp>
#include <nano/lib/networks.hpp>
#include <nano/store_bench/commands.hpp>

#include <boost/program_options.hpp>

#include <iostream>

namespace
{
nano::database_backend parse_backend (std::string const & name)
{
	auto const backend = nano::parse_database_backend (name);
	if (!backend)
	{
		std::cerr << "Unknown backend: " << name << ", use lmdb or rocksdb" << std::endl;
		std::exit (2);
	}
	return backend.value ();
}

nano::store::block_layout parse_layout (std::string const & name)
{
	if (name == "hash")
	{
		return nano::store::block_layout::hash;
	}
	if (name == "position")
	{
		return nano::store::block_layout::position;
	}
	std::cerr << "Unknown layout: " << name << ", use hash or position" << std::endl;
	std::exit (2);
}
}

int main (int argc, char ** argv)
{
	namespace po = boost::program_options;

	po::options_description description{ "Measures the ledger store on a real ledger\nCommands: migrate, info, generate, tail, requests, process, cement, serve, verify\nOptions" };
	// clang-format off
	description.add_options ()
		("help", "Print this message")
		("command", po::value<std::string> (), "What to do")
		("network", po::value<std::string> ()->default_value ("live"), "Network the ledger belongs to: live, beta, test or dev")
		("data", po::value<std::string> (), "Data directory of the ledger")
		("backend", po::value<std::string> ()->default_value ("lmdb"), "Engine of the ledger: lmdb or rocksdb")
		("source", po::value<std::string> (), "migrate, verify: data directory of the ledger to read from")
		("source-backend", po::value<std::string> ()->default_value ("lmdb"), "migrate, verify: engine of the ledger to read from")
		("layout", po::value<std::string> ()->default_value ("position"), "migrate: block layout of the new ledger, hash or position")
		("scratch", po::value<std::string> (), "migrate: directory for sort runs")
		("sort-memory", po::value<uint64_t> ()->default_value (2ULL * 1024 * 1024 * 1024), "migrate: bytes of entries held in memory while sorting")
		("threads", po::value<size_t> ()->default_value (8), "migrate: reading threads; process: extra signature threads; serve: serving threads")
		("file", po::value<std::string> (), "Block file or request file to write or read")
		("count", po::value<size_t> ()->default_value (1'000'000), "tail: blocks to roll back; requests: requests per kind; generate: blocks; verify: samples")
		("accounts", po::value<size_t> ()->default_value (1000), "generate: accounts")
		("seed", po::value<uint64_t> ()->default_value (1), "generate, requests, verify: random seed")
		("batch", po::value<size_t> ()->default_value (256), "process, cement: items per write transaction; serve: requests per read transaction")
		("limit", po::value<size_t> ()->default_value (0), "process, cement, serve: items of the file to use, 0 for all")
		("kind", po::value<std::string> ()->default_value (""), "serve: answer only this kind of request: account_blocks, chain_blocks, single_block or block_account")
		("interval", po::value<size_t> ()->default_value (100'000), "process, cement: items between progress readings")
		("compute-topology", "migrate: derive the topology index from the blocks instead of copying the source's")
		("ignore-timestamps", "verify: do not compare the time the blocks were processed at")
		("ignore-topology", "verify: do not compare the topology heights of the blocks")
		("rocksdb-read-cache", po::value<uint64_t> ()->default_value (0), "Megabytes of RocksDB block cache, 0 for the node's default")
		("rocksdb-write-cache", po::value<uint64_t> ()->default_value (0), "Megabytes of RocksDB write buffer per table, 0 for the node's default");
	// clang-format on
	po::positional_options_description positional;
	positional.add ("command", 1);

	po::variables_map vm;
	try
	{
		po::store (po::command_line_parser (argc, argv).options (description).positional (positional).run (), vm);
		po::notify (vm);
	}
	catch (po::error const & error)
	{
		std::cerr << error.what () << std::endl;
		return 2;
	}
	if (vm.count ("help") || !vm.count ("command"))
	{
		std::cout << description << std::endl;
		return vm.count ("help") ? 0 : 2;
	}

	auto const network = nano::parse_network (vm["network"].as<std::string> ());
	if (!network)
	{
		std::cerr << "Invalid network. Valid values are live, test, beta and dev." << std::endl;
		return 2;
	}
	nano::set_active_network (network.value ());
	nano::logger::initialize (nano::log_config::cli_default (nano::log::level::info));

	auto const require = [&vm] (std::string const & name) {
		if (!vm.count (name))
		{
			std::cerr << "Missing option --" << name << std::endl;
			std::exit (2);
		}
		return vm[name].as<std::string> ();
	};
	auto const command = vm["command"].as<std::string> ();
	auto const ledger = [&] {
		return nano::store_bench::ledger_location{ require ("data"), parse_backend (vm["backend"].as<std::string> ()) };
	};
	auto const other = [&] {
		return nano::store_bench::ledger_location{ require ("source"), parse_backend (vm["source-backend"].as<std::string> ()) };
	};
	auto const workload = [&] {
		nano::store_bench::workload_options options;
		options.ledger = ledger ();
		options.engine.rocksdb_read_cache_mb = vm["rocksdb-read-cache"].as<uint64_t> ();
		options.engine.rocksdb_write_cache_mb = vm["rocksdb-write-cache"].as<uint64_t> ();
		options.input = require ("file");
		options.batch = std::max<size_t> (1, vm["batch"].as<size_t> ());
		options.limit = vm["limit"].as<size_t> ();
		options.threads = vm["threads"].as<size_t> ();
		options.interval = vm["interval"].as<size_t> ();
		options.kind = vm["kind"].as<std::string> ();
		return options;
	};

	if (command == "migrate")
	{
		nano::store_bench::migrate_options options;
		options.source = other ();
		options.destination = ledger ();
		options.layout = parse_layout (vm["layout"].as<std::string> ());
		options.scratch = require ("scratch");
		options.threads = std::max<size_t> (1, vm["threads"].as<size_t> ());
		options.sort_memory = vm["sort-memory"].as<uint64_t> ();
		options.compute_topology = vm.count ("compute-topology") > 0;
		return nano::store_bench::run_migrate (options);
	}
	if (command == "info")
	{
		return nano::store_bench::run_info (ledger ());
	}
	if (command == "generate")
	{
		nano::store_bench::generate_options options;
		options.ledger = ledger ();
		options.accounts = vm["accounts"].as<size_t> ();
		options.blocks = vm["count"].as<size_t> ();
		options.seed = vm["seed"].as<uint64_t> ();
		return nano::store_bench::run_generate (options);
	}
	if (command == "tail")
	{
		nano::store_bench::tail_options options;
		options.ledger = ledger ();
		options.output = require ("file");
		options.count = vm["count"].as<size_t> ();
		return nano::store_bench::run_tail (options);
	}
	if (command == "requests")
	{
		nano::store_bench::requests_options options;
		options.ledger = ledger ();
		options.output = require ("file");
		options.count = vm["count"].as<size_t> ();
		options.seed = vm["seed"].as<uint64_t> ();
		return nano::store_bench::run_requests (options);
	}
	if (command == "process")
	{
		return nano::store_bench::run_process (workload ());
	}
	if (command == "cement")
	{
		return nano::store_bench::run_cement (workload ());
	}
	if (command == "serve")
	{
		auto options = workload ();
		options.threads = std::max<size_t> (1, options.threads);
		return nano::store_bench::run_serve (options);
	}
	if (command == "verify")
	{
		nano::store_bench::verify_options options;
		options.ledger = ledger ();
		options.reference = other ();
		options.samples = vm["count"].as<size_t> ();
		options.seed = vm["seed"].as<uint64_t> ();
		options.ignore_timestamps = vm.count ("ignore-timestamps") > 0;
		options.ignore_topology = vm.count ("ignore-topology") > 0;
		return nano::store_bench::run_verify (options);
	}

	std::cerr << "Unknown command: " << command << std::endl;
	return 2;
}
