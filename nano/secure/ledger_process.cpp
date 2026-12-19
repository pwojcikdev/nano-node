#include <nano/lib/block_type.hpp>
#include <nano/lib/blocks.hpp>
#include <nano/lib/epochs.hpp>
#include <nano/lib/numbers.hpp>
#include <nano/lib/utility.hpp>
#include <nano/lib/work.hpp>
#include <nano/secure/common.hpp>
#include <nano/secure/ledger.hpp>
#include <nano/secure/ledger_process.hpp>
#include <nano/secure/ledger_set_any.hpp>
#include <nano/secure/network_params.hpp>
#include <nano/store/ledger/account.hpp>
#include <nano/store/ledger/block.hpp>
#include <nano/store/ledger/pending.hpp>
#include <nano/store/ledger/pruned.hpp>
#include <nano/store/ledger_store.hpp>

#include <algorithm>

nano::ledger_process::ledger_process (nano::secure::transaction const & transaction_a, nano::ledger const & ledger_a, std::optional<nano::signature_verification> const & verification_a) :
	transaction{ transaction_a },
	ledger{ ledger_a },
	verification{ verification_a }
{
}

auto nano::ledger_process::check (nano::block const & block) const -> nano::process_verdict
{
	auto const type = block.type ();
	switch (type)
	{
		case nano::block_type::send:
			return check_send (static_cast<nano::send_block const &> (block));
		case nano::block_type::receive:
			return check_receive (static_cast<nano::receive_block const &> (block));
		case nano::block_type::open:
			return check_open (static_cast<nano::open_block const &> (block));
		case nano::block_type::change:
			return check_change (static_cast<nano::change_block const &> (block));
		case nano::block_type::state:
			return check_state (static_cast<nano::state_block const &> (block));
		default:
			release_assert (false, "unexpected block type");
	}
}

auto nano::ledger_process::check_send (nano::send_block const & block) const -> nano::process_verdict
{
	// A send follows the head of the account that signed it
	auto const head = follow_legacy (block);
	if (head.status != nano::block_status::progress)
	{
		return { .status = head.status };
	}

	// The work a legacy block needs does not depend on the ledger
	nano::block_details const details{ nano::epoch::epoch_0, false, false, false };
	if (!sufficient_work (block, details))
	{
		return { .status = nano::block_status::insufficient_work };
	}

	// A send lowers the balance or keeps it
	if (block.hashables.balance.number () > head.info.balance.number ())
	{
		return { .status = nano::block_status::negative_spend };
	}

	auto const now = nano::seconds_since_epoch ();
	auto const amount = head.info.balance.number () - block.hashables.balance.number ();
	nano::block_sideband const sideband{
		/* account */ head.account,
		/* balance */ block.hashables.balance,
		/* height */ head.info.block_count + 1,
		/* timestamp */ now,
		/* details */ details,
		/* source_epoch */ nano::epoch::epoch_0,
		/* topo_height */ topology_height (head.previous)
	};
	nano::block_change const change{
		.before = head.info,
		.after = nano::account_info{ block.hash (), head.info.representative, head.info.open_block, block.hashables.balance, now, head.info.block_count + 1, nano::epoch::epoch_0 },
		.receivable = nano::pending_info{ head.account, amount, nano::epoch::epoch_0 }
	};
	return accept (block, head.account, sideband, change);
}

auto nano::ledger_process::check_receive (nano::receive_block const & block) const -> nano::process_verdict
{
	// A receive follows the head of the account that signed it
	auto const head = follow_legacy (block);
	if (head.status != nano::block_status::progress)
	{
		return { .status = head.status };
	}

	// The send it receives is in the ledger and still receivable by the account, whose receivable entry exists only while both hold
	auto const & source = block.hashables.source;
	auto const receivable = ledger.store.pending.get (transaction, nano::pending_key{ head.account, source });
	if (!receivable)
	{
		return { .status = known (source) ? nano::block_status::unreceivable : nano::block_status::gap_source };
	}

	// A legacy block receives only a legacy send
	if (receivable.value ().epoch != nano::epoch::epoch_0)
	{
		return { .status = nano::block_status::unreceivable };
	}

	// The work a legacy block needs does not depend on the ledger
	nano::block_details const details{ nano::epoch::epoch_0, false, false, false };
	if (!sufficient_work (block, details))
	{
		return { .status = nano::block_status::insufficient_work };
	}

	auto const now = nano::seconds_since_epoch ();
	auto const balance = head.info.balance.number () + receivable.value ().amount.number ();
	nano::block_sideband const sideband{
		/* account */ head.account,
		/* balance */ balance,
		/* height */ head.info.block_count + 1,
		/* timestamp */ now,
		/* details */ details,
		/* source_epoch */ nano::epoch::epoch_0,
		/* topo_height */ topology_height (head.previous, topology_source (source))
	};
	nano::block_change const change{
		.before = head.info,
		.after = nano::account_info{ block.hash (), head.info.representative, head.info.open_block, balance, now, head.info.block_count + 1, nano::epoch::epoch_0 },
		.receivable = receivable
	};
	return accept (block, head.account, sideband, change);
}

auto nano::ledger_process::check_open (nano::open_block const & block) const -> nano::process_verdict
{
	auto const & hash = block.hash ();
	auto const & account = block.hashables.account;
	auto const & source = block.hashables.source;

	// A block the ledger has seen
	if (known (hash))
	{
		return { .status = nano::block_status::old };
	}

	// Signed by the account it opens
	if (!signed_by (account, block))
	{
		return { .status = nano::block_status::bad_signature };
	}

	// The send it receives is in the ledger, which its receivable entry shows while the account can still receive it
	auto const receivable = ledger.store.pending.get (transaction, nano::pending_key{ account, source });
	if (!receivable && !known (source))
	{
		return { .status = nano::block_status::gap_source };
	}

	// An account opens once
	if (ledger.store.account.exists (transaction, account))
	{
		return { .status = nano::block_status::fork };
	}

	// The account can still receive the send
	if (!receivable)
	{
		return { .status = nano::block_status::unreceivable };
	}

	// The burn account never opens
	if (account == ledger.constants.burn_account)
	{
		return { .status = nano::block_status::opened_burn_account };
	}

	// A legacy block receives only a legacy send
	if (receivable.value ().epoch != nano::epoch::epoch_0)
	{
		return { .status = nano::block_status::unreceivable };
	}

	// The work a legacy block needs does not depend on the ledger
	nano::block_details const details{ nano::epoch::epoch_0, false, false, false };
	if (!sufficient_work (block, details))
	{
		return { .status = nano::block_status::insufficient_work };
	}

	auto const now = nano::seconds_since_epoch ();
	auto const balance = receivable.value ().amount;
	nano::block_sideband const sideband{
		/* account */ account,
		/* balance */ balance,
		/* height */ uint64_t{ 1 },
		/* timestamp */ now,
		/* details */ details,
		/* source_epoch */ nano::epoch::epoch_0,
		/* topo_height */ topology_height (topology_source (source))
	};
	nano::block_change const change{
		.before = nano::account_info{},
		.after = nano::account_info{ hash, block.hashables.representative, hash, balance, now, 1, nano::epoch::epoch_0 },
		.receivable = receivable
	};
	return accept (block, account, sideband, change);
}

auto nano::ledger_process::check_change (nano::change_block const & block) const -> nano::process_verdict
{
	// A change follows the head of the account that signed it
	auto const head = follow_legacy (block);
	if (head.status != nano::block_status::progress)
	{
		return { .status = head.status };
	}

	// The work a legacy block needs does not depend on the ledger
	nano::block_details const details{ nano::epoch::epoch_0, false, false, false };
	if (!sufficient_work (block, details))
	{
		return { .status = nano::block_status::insufficient_work };
	}

	auto const now = nano::seconds_since_epoch ();
	nano::block_sideband const sideband{
		/* account */ head.account,
		/* balance */ head.info.balance,
		/* height */ head.info.block_count + 1,
		/* timestamp */ now,
		/* details */ details,
		/* source_epoch */ nano::epoch::epoch_0,
		/* topo_height */ topology_height (head.previous)
	};
	nano::block_change const change{
		.before = head.info,
		.after = nano::account_info{ block.hash (), block.hashables.representative, head.info.open_block, head.info.balance, now, head.info.block_count + 1, nano::epoch::epoch_0 }
	};
	return accept (block, head.account, sideband, change);
}

/*
 * A state block is checked against its account as its predecessor left it, wherever it goes.
 * An epoch block and any other state block share every step up to the rules of their own kind: which kind a block with an epoch link is follows from its predecessor's balance.
 * A block that does not follow the head competes with the account's own block there, and is a fork once it passed every check that does not depend on that block.
 */
auto nano::ledger_process::check_state (nano::state_block const & block) const -> nano::process_verdict
{
	auto const & hash = block.hash ();
	auto const & account = block.hashables.account;
	auto const & previous_hash = block.hashables.previous;
	auto const & link = block.hashables.link;
	auto const epoch_link = ledger.is_epoch_link (link);

	// What a block with an epoch link is depends on its previous block, which it waits for before anything else when either signer signed it
	std::shared_ptr<nano::block> previous;
	if (epoch_link && !previous_hash.is_zero ())
	{
		previous = ledger.store.block.get (transaction, previous_hash);
		if (previous == nullptr)
		{
			auto const signed_by_either = signed_by (account, block) || signed_by (ledger.epoch_signer (link), block);
			return { .status = signed_by_either ? nano::block_status::gap_previous : nano::block_status::bad_signature };
		}
	}

	// A block the ledger has seen
	if (known (hash))
	{
		return { .status = nano::block_status::old };
	}

	// An epoch block keeps its predecessor's balance and carries the epoch signer's signature, any other block carries its account's
	auto const is_epoch = epoch_link && block.hashables.balance == (previous != nullptr ? previous->balance () : nano::amount{ 0 });
	auto const signer = is_epoch ? ledger.epoch_signer (link) : account;
	if (!signed_by (signer, block))
	{
		return { .status = nano::block_status::bad_signature };
	}

	// The burn account has no blocks
	if (account.is_zero ())
	{
		return { .status = nano::block_status::opened_burn_account };
	}

	// The previous block, which is the account's head unless the block competes with the head
	if (previous == nullptr && !previous_hash.is_zero ())
	{
		previous = ledger.store.block.get (transaction, previous_hash);
	}

	// Where the block goes, and the account as its predecessor left it
	auto const entry = ledger.store.account.get (transaction, account);
	auto place = placement::opens;
	nano::account_info before;
	auto predecessor_epoch = nano::epoch::epoch_0;
	nano::amount predecessor_balance{ 0 };
	if (!entry)
	{
		// An account that is not open yet has no previous block, and one that is in the ledger belongs to another account
		if (!previous_hash.is_zero ())
		{
			return { .status = previous != nullptr ? nano::block_status::block_position : nano::block_status::gap_previous };
		}
	}
	else if (previous_hash == entry.value ().head)
	{
		// The head has to be in the ledger, since removing the block later reads it
		if (previous == nullptr)
		{
			return { .status = nano::block_status::gap_previous };
		}
		place = placement::follows;
		before = entry.value ();
		predecessor_epoch = before.epoch ();
		predecessor_balance = before.balance;
	}
	else
	{
		// The head belongs to a competing block, so the predecessor itself tells how it left the account, and no predecessor left it empty
		place = placement::competes;
		if (!previous_hash.is_zero ())
		{
			if (previous == nullptr)
			{
				return { .status = nano::block_status::gap_previous };
			}
			if (previous->account () != account)
			{
				return { .status = nano::block_status::block_position };
			}
			predecessor_epoch = previous->sideband ().details.epoch;
			predecessor_balance = previous->balance ();
		}
	}

	// The rules of the block's own kind, which tell what it does and the epoch whose work it needs
	nano::block_details details;
	auto source_epoch = nano::epoch::epoch_0;
	nano::amount amount{ 0 };
	std::optional<nano::pending_info> receivable;
	std::shared_ptr<nano::block> source_dependency;
	if (is_epoch)
	{
		// An epoch block keeps the balance its predecessor left
		release_assert (block.hashables.balance == predecessor_balance);
		auto const epoch = ledger.constants.epochs.epoch (link);
		if (place == placement::follows)
		{
			// It keeps the representative and raises the account by one epoch
			if (block.hashables.representative != before.representative)
			{
				return { .status = nano::block_status::representative_mismatch };
			}
			if (!nano::epochs::is_sequential (before.epoch (), epoch))
			{
				return { .status = nano::block_status::block_position };
			}
		}
		if (place == placement::opens)
		{
			// Opening an account it names no representative
			if (!block.hashables.representative.is_zero ())
			{
				return { .status = nano::block_status::representative_mismatch };
			}
		}
		details = nano::block_details{ epoch, false, false, true };
	}
	else
	{
		auto const is_send = block.hashables.balance < predecessor_balance;
		auto const is_receive = place == placement::opens || (!is_send && !link.is_zero ());
		amount = is_send ? predecessor_balance.number () - block.hashables.balance.number () : block.hashables.balance.number () - predecessor_balance.number ();
		auto epoch = predecessor_epoch;

		// An account's first block receives
		if (place == placement::opens && link.is_zero ())
		{
			return { .status = nano::block_status::gap_source };
		}

		if (place == placement::competes)
		{
			// What the account can receive depends on the competing block, so a receive is asked only for the epoch of its source, which lifts the account unless it is at the last epoch already
			if (is_receive && epoch != nano::epoch::max)
			{
				auto const source = link.as_block_hash ();
				if (auto const competing = ledger.store.pending.get (transaction, nano::pending_key{ account, source }))
				{
					source_epoch = competing.value ().epoch;
				}
				else if (auto const source_block = ledger.store.block.get (transaction, source))
				{
					source_epoch = source_block->sideband ().details.epoch;
				}
				else
				{
					// Without the source the work this block needs cannot be told, an absent source may still arrive and a pruned one never tells
					return { .status = ledger.store.pruned.exists (transaction, source) ? nano::block_status::fork : nano::block_status::gap_source };
				}
				epoch = std::max (epoch, source_epoch);
			}
		}
		else if (is_receive)
		{
			// The send it receives is in the ledger and still receivable by the account, whose receivable entry exists only while both hold, and it adds that amount
			auto const source = link.as_block_hash ();
			receivable = ledger.store.pending.get (transaction, nano::pending_key{ account, source });
			if (!receivable)
			{
				return { .status = known (source) ? nano::block_status::unreceivable : nano::block_status::gap_source };
			}
			if (amount != receivable.value ().amount)
			{
				return { .status = nano::block_status::balance_mismatch };
			}
			source_epoch = receivable.value ().epoch;
			epoch = std::max (epoch, source_epoch);
			source_dependency = topology_source (source);
		}
		else if (!is_send && !amount.is_zero ())
		{
			// A block that neither sends nor receives keeps the balance, only the representative can change
			return { .status = nano::block_status::balance_mismatch };
		}
		details = nano::block_details{ epoch, is_send, is_receive, false };
	}

	// The work the block needs follows from what it does and in which epoch
	if (!sufficient_work (block, details))
	{
		return { .status = nano::block_status::insufficient_work };
	}

	// A block with the work it needs that does not follow the head is a fork
	if (place == placement::competes)
	{
		return { .status = nano::block_status::fork };
	}

	// An epoch block that opens an account starts the topology like genesis, since its link is no block it could depend on
	auto const opens_with_epoch = details.is_epoch && place == placement::opens;
	auto const topo_height = opens_with_epoch ? (ledger.flags.topo_index ? uint64_t{ 1 } : uint64_t{ 0 }) : topology_height (previous, source_dependency);

	auto const now = nano::seconds_since_epoch ();
	nano::block_sideband const sideband{
		/* account */ account,
		/* balance */ block.hashables.balance,
		/* height */ before.block_count + 1,
		/* timestamp */ now,
		/* details */ details,
		/* source_epoch */ source_epoch,
		/* topo_height */ topo_height
	};
	nano::block_change change{
		.before = before,
		.after = nano::account_info{ hash, block.hashables.representative, before.open_block.is_zero () ? hash : before.open_block, block.hashables.balance, now, before.block_count + 1, details.epoch }
	};
	if (details.is_send)
	{
		change.receivable = nano::pending_info{ account, amount, details.epoch };
	}
	else if (details.is_receive)
	{
		change.receivable = receivable;
	}
	return accept (block, signer, sideband, change);
}

auto nano::ledger_process::follow_legacy (nano::block const & block) const -> legacy_head
{
	// A block the ledger has seen
	if (known (block.hash ()))
	{
		return { .status = nano::block_status::old };
	}

	// The previous block names the account
	auto const previous = ledger.store.block.get (transaction, block.previous ());
	if (previous == nullptr)
	{
		return { .status = nano::block_status::gap_previous };
	}

	// A legacy block follows only a legacy block
	if (!block.valid_predecessor (*previous))
	{
		return { .status = nano::block_status::block_position };
	}

	// Signed by the account that owns the previous block
	auto const account = previous->account ();
	auto const info = ledger.any.account_get (transaction, account);
	release_assert (info);
	if (!signed_by (account, block))
	{
		return { .status = nano::block_status::bad_signature };
	}

	// A signed block that does not follow the head is a fork
	if (info.value ().head != block.previous ())
	{
		return { .status = nano::block_status::fork };
	}

	return { .previous = previous, .account = account, .info = info.value () };
}

auto nano::ledger_process::accept (nano::block const & block, nano::account const & signer, nano::block_sideband const & sideband, nano::block_change const & change) const -> nano::process_verdict
{
	debug_assert (!validate_message (signer, block.hash (), block.block_signature ()));
	return { .status = nano::block_status::progress, .sideband = sideband, .change = change };
}

bool nano::ledger_process::signed_by (nano::account const & signer, nano::block const & block) const
{
	nano::signed_message const message{ .signer = signer, .message = block.hash (), .signature = block.block_signature () };
	if (verification)
	{
		// A verdict handed in with a block must be about that block, anything else is a caller bug
		release_assert (verification->subject ().message == message.message && verification->subject ().signature == message.signature);

		// The signer the verdict names may legitimately differ from the one checked here, so a mismatch means verifying ourselves rather than failing.
		// The expected signer of a state block with an epoch link depends on its predecessor: an epoch block keeps the predecessor's balance and is signed by the epoch signer, any other balance makes it a send signed by the account.
		// The verdict was made from a read snapshot taken before the ledger writer was acquired, and the predecessor can be rolled back in between, by a forced block earlier in the same batch or by the bounded backlog.
		// The block then waits for its previous block, which asks about the account first and the epoch signer second, and at most one of those can match the verdict.
		if (verification->covers (message))
		{
			return verification->valid ();
		}
	}
	return nano::signature_verification::verify (message).valid ();
}

bool nano::ledger_process::known (nano::block_hash const & hash) const
{
	return ledger.any.block_exists_or_pruned (transaction, hash);
}

bool nano::ledger_process::sufficient_work (nano::block const & block, nano::block_details const & details) const
{
	return ledger.work.difficulty (block) >= ledger.work.threshold (block.work_version (), details);
}

uint64_t nano::ledger_process::topology_height (std::shared_ptr<nano::block> const & dep1, std::shared_ptr<nano::block> const & dep2) const
{
	if (!ledger.flags.topo_index)
	{
		return 0;
	}
	uint64_t result{ 0 };
	auto consider = [&result] (std::shared_ptr<nano::block> const & dep) -> bool {
		if (!dep)
		{
			return true; // No dep at this slot — skip
		}
		auto const topo = dep->sideband ().topo_height;
		if (topo == 0)
		{
			return false; // Dependency unindexed — propagate the sentinel
		}
		result = std::max (result, topo + 1);
		return true;
	};
	if (!consider (dep1) || !consider (dep2))
	{
		return 0;
	}
	return result;
}

std::shared_ptr<nano::block> nano::ledger_process::topology_source (nano::block_hash const & source) const
{
	if (!ledger.flags.topo_index)
	{
		return nullptr;
	}
	auto block = ledger.store.block.get (transaction, source);
	release_assert (block != nullptr); // topo_index is incompatible with pruning; deps must be present
	return block;
}
