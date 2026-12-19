#pragma once

#include <nano/lib/fwd.hpp>
#include <nano/secure/block_change.hpp>
#include <nano/secure/fwd.hpp>

#include <optional>

namespace nano
{
// Reads back what a block at the head of its account changed, which removing the block writes back
class ledger_rollback final
{
public:
	ledger_rollback (nano::secure::transaction const &, nano::ledger const &);

	// What the block changed, nullopt for a send whose receivable is gone, since the account that received it has to come off down to the receive first
	[[nodiscard]] auto check (nano::block const &) const -> std::optional<nano::block_change>;

private:
	// The representative the account had before the block
	nano::account representative_before (nano::block const & block, nano::block const & previous, nano::account_info const & after) const;

	nano::secure::transaction const & transaction;
	nano::ledger const & ledger;
};
}
