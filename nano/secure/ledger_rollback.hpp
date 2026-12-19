#pragma once

#include <nano/lib/blocks.hpp>
#include <nano/lib/fwd.hpp>
#include <nano/secure/common.hpp>
#include <nano/secure/fwd.hpp>

#include <optional>

namespace nano
{
class ledger_rollback final : public nano::block_visitor
{
public:
	ledger_rollback (nano::secure::write_transaction const &, nano::ledger &);

	// Undoes the block at the head of its account, unless it is a send whose receivable is gone: then it changes nothing and returns the destination, whose chain has to come off down to the receive first
	std::optional<nano::account> undo (nano::block const &);

	void send_block (nano::send_block const &) override;
	void receive_block (nano::receive_block const &) override;
	void open_block (nano::open_block const &) override;
	void change_block (nano::change_block const &) override;
	void state_block (nano::state_block const &) override;

	nano::secure::write_transaction const & transaction;
	nano::ledger & ledger;
	// Set by a send whose receivable is gone, to the destination that received it
	std::optional<nano::account> waiting_on;
};
}