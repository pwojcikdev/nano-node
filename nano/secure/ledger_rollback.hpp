#pragma once

#include <nano/lib/blocks.hpp>
#include <nano/lib/fwd.hpp>
#include <nano/secure/common.hpp>
#include <nano/secure/fwd.hpp>

namespace nano
{
class ledger_rollback final : public nano::block_visitor
{
public:
	ledger_rollback (nano::secure::write_transaction const &, nano::ledger &);

	// Undoes the block at the head of its account, false for a send whose receivable is gone: that changes nothing, and the chain of the account that received it has to come off down to the receive first
	[[nodiscard]] bool undo (nano::block const &);

	void send_block (nano::send_block const &) override;
	void receive_block (nano::receive_block const &) override;
	void open_block (nano::open_block const &) override;
	void change_block (nano::change_block const &) override;
	void state_block (nano::state_block const &) override;

	nano::secure::write_transaction const & transaction;
	nano::ledger & ledger;
	// Set by a send whose receivable is gone, which stays in the ledger
	bool waiting{ false };
};
}