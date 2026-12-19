#pragma once

#include <nano/lib/block_sideband.hpp>
#include <nano/lib/blocks.hpp>
#include <nano/lib/fwd.hpp>
#include <nano/lib/signature_verification.hpp>
#include <nano/secure/block_change.hpp>
#include <nano/secure/common.hpp>
#include <nano/secure/fwd.hpp>

#include <memory>
#include <optional>

namespace nano
{
// What checking a block decided, and for a block that applies, what adding it writes
struct process_verdict
{
	nano::block_status status{ nano::block_status::invalid }; // progress when the block applies on the ledger as it is
	nano::block_sideband sideband; // The sideband of a block that applies
	nano::block_change change; // What adding a block that applies writes besides the block
};

// Decides whether a block applies on the ledger, reading the ledger and writing nothing
class ledger_process final
{
public:
	ledger_process (nano::secure::transaction const &, nano::ledger const &, std::optional<nano::signature_verification> const & verification);

	// The verdict for the block on the ledger as the transaction sees it
	[[nodiscard]] auto check (nano::block const &) const -> nano::process_verdict;

private:
	// Where a state block goes
	enum class placement
	{
		opens, // The block opens an account that has no blocks yet
		follows, // The block follows its account's head
		competes, // The block competes with the account's own block at its root
	};

	// The head a legacy send, receive or change block follows
	struct legacy_head
	{
		nano::block_status status{ nano::block_status::progress }; // progress when the block is signed by the account and follows its head
		std::shared_ptr<nano::block> previous; // The block it follows
		nano::account account{}; // The account that owns the previous block
		nano::account_info info; // The account's entry
	};

	auto check_send (nano::send_block const &) const -> nano::process_verdict;
	auto check_receive (nano::receive_block const &) const -> nano::process_verdict;
	auto check_open (nano::open_block const &) const -> nano::process_verdict;
	auto check_change (nano::change_block const &) const -> nano::process_verdict;
	auto check_state (nano::state_block const &) const -> nano::process_verdict;

	// Checks what a legacy send, receive or change block has to pass before its own rules: a new hash, its previous block, its signature and the account's head
	auto follow_legacy (nano::block const &) const -> legacy_head;

	// A verdict that applies the block, whose signature a debug build checks once more
	auto accept (nano::block const &, nano::account const & signer, nano::block_sideband const &, nano::block_change const &) const -> nano::process_verdict;

	// True when the signer signed the block, taking the answer from the upfront verdict when it names this signer
	bool signed_by (nano::account const & signer, nano::block const &) const;
	// True when the block or a pruned block of that hash is in the ledger
	bool known (nano::block_hash const &) const;
	bool sufficient_work (nano::block const &, nano::block_details const &) const;
	// Returns 1 + max(deps' topo_height) or 0 (unindexed sentinel) when the index is disabled or any dependency is itself unindexed
	uint64_t topology_height (std::shared_ptr<nano::block> const & dep1, std::shared_ptr<nano::block> const & dep2 = nullptr) const;
	// The source block a receive depends on in the topology, read only when the ledger keeps the topology index
	std::shared_ptr<nano::block> topology_source (nano::block_hash const & source) const;

	nano::secure::transaction const & transaction;
	nano::ledger const & ledger;
	// Verdict obtained ahead of processing, reused when it covers exactly the signature the ledger would check
	std::optional<nano::signature_verification> const verification;
};
}
