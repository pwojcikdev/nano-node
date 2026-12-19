#include <nano/lib/blocks.hpp>
#include <nano/lib/numbers.hpp>
#include <nano/lib/utility.hpp>
#include <nano/secure/ledger.hpp>
#include <nano/secure/ledger_rollback.hpp>
#include <nano/secure/ledger_set_any.hpp>

nano::ledger_rollback::ledger_rollback (nano::secure::transaction const & transaction_a, nano::ledger const & ledger_a) :
	transaction{ transaction_a },
	ledger{ ledger_a }
{
}

auto nano::ledger_rollback::check (nano::block const & block) const -> std::optional<nano::block_change>
{
	auto const & hash = block.hash ();
	auto const account = block.account ();

	// A send comes off only while nobody received it
	std::optional<nano::pending_info> sent;
	if (block.is_send ())
	{
		sent = ledger.any.pending_get (transaction, nano::pending_key{ block.destination (), hash });
		if (!sent)
		{
			return std::nullopt;
		}
	}

	// The account's entry with the block as its head
	auto const after = ledger.any.account_get (transaction, account);
	release_assert (after && after.value ().head == hash, "block to roll back is not the head of its account", hash.to_string ());
	nano::block_change change{ .after = after.value () };

	// The entry as the predecessor left it, empty for the account's first block
	if (!block.previous ().is_zero ())
	{
		auto const previous = ledger.any.block_get (transaction, block.previous ());
		release_assert (previous != nullptr, "predecessor of a block to roll back is missing", hash.to_string ());
		change.before = nano::account_info{
			/* head */ block.previous (),
			/* representative */ representative_before (block, *previous, change.after),
			/* open_block */ change.after.open_block,
			/* balance */ previous->balance (),
			/* modified */ nano::seconds_since_epoch (),
			/* block_count */ change.after.block_count - 1,
			/* epoch */ nano::ledger::version (*previous)
		};
	}

	// A send takes back the entry it left, a receive gives back the entry it took
	if (block.is_send ())
	{
		change.receivable = sent;
	}
	else if (block.is_receive ())
	{
		// A pruned source no longer tells its account, and the entry goes back without one
		auto const source_account = ledger.any.block_account (transaction, block.source ());
		auto const amount = change.after.balance.number () - change.before.balance.number ();
		change.receivable = nano::pending_info{ source_account.value_or (0), amount, block.sideband ().source_epoch };
	}
	return change;
}

nano::account nano::ledger_rollback::representative_before (nano::block const & block, nano::block const & previous, nano::account_info const & after) const
{
	// A block without a representative field kept the account's representative
	if (!block.representative_field ())
	{
		return after.representative;
	}

	// The predecessor names it, or else the last block below the predecessor that does
	if (auto const representative = previous.representative_field ())
	{
		return representative.value ();
	}
	auto const naming = ledger.any.block_get (transaction, ledger.representative_block (transaction, previous.previous ()));
	release_assert (naming != nullptr);
	return naming->representative_field ().value ();
}
