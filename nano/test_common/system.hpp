#pragma once

#include <nano/lib/blocks.hpp>
#include <nano/lib/errors.hpp>
#include <nano/lib/logging.hpp>
#include <nano/lib/stats.hpp>
#include <nano/lib/threading.hpp>
#include <nano/lib/work.hpp>
#include <nano/node/fwd.hpp>
#include <nano/node/node.hpp>
#include <nano/node/nodeconfig.hpp>
#include <nano/node/transport/channel.hpp>
#include <nano/secure/network_params.hpp>

#include <chrono>
#include <filesystem>
#include <functional>
#include <memory>
#include <optional>
#include <ranges>
#include <vector>

namespace nano
{
/** Test-system related error codes */
enum class error_system
{
	generic = 1,
	deadline_expired
};
}

namespace nano::test
{
/**
 * How the system builds a node. Every default gives a started node, peered with the system's other nodes, with one empty wallet.
 */
struct node_options
{
	std::optional<nano::node_config> config; // Test defaults when unset

	nano::node_flags flags;

	std::optional<nano::keypair> rep; // Inserted into the node's wallet before it starts

	std::optional<std::filesystem::path> path; // Fresh path when unset, set it to restart a node

	bool connect{ true }; // Peer with the system's other nodes

	bool start{ true };

	std::function<void (nano::node &)> before_start; // Runs after construction, before the node starts
};

class system final
{
public:
	system ();
	// Starts `count` nodes with test defaults and the given flags, all peered with each other
	explicit system (uint16_t count, nano::node_flags const & = {});
	~system ();

	void stop ();

	void set_initialization_blocks (std::deque<std::shared_ptr<nano::block>> blocks);
	void set_cemented_initialization_blocks (std::deque<std::shared_ptr<nano::block>> blocks);
	void ledger_initialization_set (std::deque<nano::keypair> const & reps, nano::amount const & reserve = 0);

	void generate_activity (nano::node &, std::vector<nano::account> &);
	void generate_mass_activity (uint32_t, nano::node &);
	void generate_usage_traffic (uint32_t, uint32_t, size_t);
	void generate_usage_traffic (uint32_t, uint32_t);
	nano::account get_random_account (std::vector<nano::account> &);
	nano::uint128_t get_random_amount (secure::transaction const &, nano::node &, nano::account const &);
	void generate_rollback (nano::node &, std::vector<nano::account> &);
	void generate_change_known (nano::node &, std::vector<nano::account> &);
	void generate_change_unknown (nano::node &, std::vector<nano::account> &);
	void generate_receive (nano::node &);
	void generate_send_new (nano::node &, std::vector<nano::account> &);
	void generate_send_existing (nano::node &, std::vector<nano::account> &);
	std::shared_ptr<nano::state_block> upgrade_genesis_epoch (nano::node &, nano::epoch const);

	// Work for `root` at the dev network's difficulty, which never fails
	uint64_t work_generate (nano::root const & root);
	uint64_t work_generate (nano::root const & root, uint64_t difficulty);
	/** Generate work with difficulty between \p min_difficulty_a (inclusive) and \p max_difficulty_a (exclusive) */
	uint64_t work_generate_limited (nano::block_hash const & root_a, uint64_t min_difficulty_a, uint64_t max_difficulty_a);

	/**
	 * Polls, sleep if there's no work to be done (default 10ms), then check the deadline
	 * @returns 0 or nano::deadline_expired
	 */
	std::error_code poll (std::chrono::nanoseconds const & sleep_time = std::chrono::milliseconds (10));
	std::error_code poll_until_true (std::chrono::nanoseconds deadline, std::function<bool ()>);
	void delay_ms (std::chrono::milliseconds const & delay);
	void deadline_set (std::chrono::duration<double, std::nano> const & delta);

	// Adds a node and starts it, unless the options say otherwise
	nano::node & add_node (node_options = {});
	nano::node & add_node (nano::node_config const &, nano::node_flags const & = {});
	nano::node & add_node (nano::node_flags const &);

	// Node at `index` in the order they were added, bounds checked
	nano::node & node (std::size_t index) const;
	// Every node in the order they were added, started or not, peered or not
	auto nodes () const
	{
		return nodes_m | std::views::transform ([] (entry const & entry) -> nano::node & { return *entry.node; });
	}
	// The one wallet of the node at `index`
	nano::wallet::wallet & wallet (std::size_t index);

	void stop_node (nano::node &);

	/*
	 * Returns default config for node running in test environment
	 */
	nano::node_config default_config ();

	/*
	 * Returns port 0 by default, to let the O/S choose a port number.
	 * If NANO_TEST_BASE_PORT is set then it allocates numbers by itself from that range.
	 */
	uint16_t get_available_port ();

private:
	// A node the system owns, with how it was added
	struct entry
	{
		std::shared_ptr<nano::node> node;
		bool connect;
		bool started;
	};

	void setup_node (nano::node &);
	void connect_node (nano::node &);

public:
	std::shared_ptr<boost::asio::io_context> io_ctx;
	boost::asio::executor_work_guard<boost::asio::io_context::executor_type> io_guard;
	nano::logger logger;
	nano::stats stats;
	nano::work_pool work{ nano::dev::network_params.network, std::max (nano::hardware_concurrency (), 1u) };
	std::chrono::time_point<std::chrono::steady_clock, std::chrono::duration<double>> deadline{ std::chrono::steady_clock::time_point::max () };
	double deadline_scaling_factor{ 1.0 };
	std::deque<std::shared_ptr<nano::block>> initialization_blocks;
	std::deque<std::shared_ptr<nano::block>> initialization_blocks_cemented;

private:
	std::vector<entry> nodes_m;
};

std::shared_ptr<nano::state_block> upgrade_epoch (nano::work_pool &, nano::ledger &, nano::epoch);
void cleanup_dev_directories_on_exit ();
}
REGISTER_ERROR_CODES (nano, error_system);
