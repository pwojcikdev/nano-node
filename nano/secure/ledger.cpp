#include <nano/crypto_lib/random_pool.hpp>
#include <nano/lib/block_type.hpp>
#include <nano/lib/blocks.hpp>
#include <nano/lib/bounded_lazy_dfs.hpp>
#include <nano/lib/files.hpp>
#include <nano/lib/formatting.hpp>
#include <nano/lib/logging.hpp>
#include <nano/lib/numbers.hpp>
#include <nano/lib/stats.hpp>
#include <nano/lib/utility.hpp>
#include <nano/lib/work.hpp>
#include <nano/secure/common.hpp>
#include <nano/secure/ledger.hpp>
#include <nano/secure/ledger_process.hpp>
#include <nano/secure/ledger_rollback.hpp>
#include <nano/secure/ledger_set_any.hpp>
#include <nano/secure/ledger_set_cemented.hpp>
#include <nano/secure/network_params.hpp>
#include <nano/secure/rep_weights.hpp>
#include <nano/store/ledger/account.hpp>
#include <nano/store/ledger/block.hpp>
#include <nano/store/ledger/confirmation_height.hpp>
#include <nano/store/ledger/extended/account_block_by_height.hpp>
#include <nano/store/ledger/extended/account_delegator_by_weight.hpp>
#include <nano/store/ledger/extended/account_receivable_by_amount.hpp>
#include <nano/store/ledger/extended/receive_block_by_send_block.hpp>
#include <nano/store/ledger/final_vote.hpp>
#include <nano/store/ledger/online_weight.hpp>
#include <nano/store/ledger/peer.hpp>
#include <nano/store/ledger/pending.hpp>
#include <nano/store/ledger/pruned.hpp>
#include <nano/store/ledger/rep_weight.hpp>
#include <nano/store/ledger/successor.hpp>
#include <nano/store/ledger/topology.hpp>
#include <nano/store/ledger/version.hpp>
#include <nano/store/ledger_store.hpp>

#include <algorithm>
#include <stack>
#include <stdexcept>

#include <cryptopp/words.h>

namespace
{
// The ledger stat counted for a block that goes into the ledger
nano::stat::detail to_ledger_stat_detail (nano::block const &);
}

nano::ledger::ledger (nano::store::ledger_store & store_a, nano::network_params const & params_a, nano::stats & stats_a, nano::logger & logger_a, ledger_options options_a) :
	constants{ params_a.ledger },
	work{ params_a.work },
	store{ store_a },
	stats{ stats_a },
	logger{ logger_a },
	options{ options_a },
	rep_weights{ store_a.rep_weight, options_a.min_rep_weight },
	max_backlog_size{ options_a.max_backlog },
	any_impl{ std::make_unique<ledger_set_any> (*this) },
	cemented_impl{ std::make_unique<ledger_set_cemented> (*this) },
	any{ *any_impl },
	cemented{ *cemented_impl }
{
	initialize ();
}

nano::ledger::~ledger ()
{
}

auto nano::ledger::tx_begin_write (nano::store::writer guard_type) const -> secure::write_transaction
{
	auto guard = store.write_queue.wait (guard_type);
	auto txn = store.tx_begin_write ();
	return secure::write_transaction{ std::move (txn), std::move (guard) };
}

auto nano::ledger::tx_begin_read () const -> secure::read_transaction
{
	return secure::read_transaction{ store.tx_begin_read () };
}

void nano::ledger::seed_genesis (nano::store::ledger_store & store, nano::store::write_transaction const & txn, nano::ledger_constants const & constants, ledger_options const & options)
{
	release_assert (store.empty (txn), "attempt to seed a non-empty ledger store");
	release_assert (constants.genesis->has_sideband ());
	release_assert (!(options.enable_pruning && options.enable_topo_index), "pruning is incompatible with the topo index, initialize a pruned ledger with --disable_topo_index");

	store.block.put (txn, constants.genesis->hash (), *constants.genesis);

	store.confirmation_height.put (txn, constants.genesis->account (),
	nano::confirmation_height_info{ /* height */ 1, /* frontier */ constants.genesis->hash () });

	store.account.put (txn, constants.genesis->account (),
	nano::account_info{
	/* head */ constants.genesis->hash (),
	/* representative */ constants.genesis->account (),
	/* open_block */ constants.genesis->hash (),
	/* balance */ std::numeric_limits<nano::uint128_t>::max (),
	/* modified */ nano::seconds_since_epoch (),
	/* block_count */ 1,
	/* epoch */ nano::epoch::epoch_0 });

	store.rep_weight.put (txn, constants.genesis->account (), std::numeric_limits<nano::uint128_t>::max ());

	if (options.enable_pruning)
	{
		store.meta.put_flag (txn, nano::store::meta_key::pruning_enabled, true);
	}
	if (options.enable_topo_index)
	{
		store.topology.put (txn, { /* topo_height */ 1, /* hash */ constants.genesis->hash () });
		store.meta.put_flag (txn, nano::store::meta_key::topo_index_enabled, true);
	}

	store.meta.put_version (txn, nano::store::ledger_store::version_current);
}

void nano::ledger::initialize ()
{
	debug_assert (rep_weights.empty ());

	logger.info (nano::log::type::ledger, "Loading ledger, this may take a while...");

	bool is_initialized = false;
	{
		auto const transaction = store.tx_begin_read ();
		is_initialized = (store.account.begin (transaction) != store.account.end (transaction));
	}
	if (!is_initialized && store.get_mode () != nano::store::open_mode::read_only)
	{
		// Store was empty meaning we just created it, seed it with genesis state
		logger.info (nano::log::type::ledger, "Initializing ledger with genesis: {}", constants.genesis->hash ());

		auto transaction = store.tx_begin_write ();
		seed_genesis (store, transaction, constants, options);
	}

	// Load ledger flags
	{
		auto const transaction = store.tx_begin_read ();
		flags.pruning = store.meta.get_flag (transaction, nano::store::meta_key::pruning_enabled);
		flags.topo_index = store.meta.get_flag (transaction, nano::store::meta_key::topo_index_enabled);
		flags.account_delegator_by_weight_index = store.meta.get_flag (transaction, nano::store::meta_key::account_delegator_by_weight_index_enabled);
		flags.account_receivable_by_amount_index = store.meta.get_flag (transaction, nano::store::meta_key::account_receivable_by_amount_index_enabled);
		flags.receive_block_by_send_block_index = store.meta.get_flag (transaction, nano::store::meta_key::receive_block_by_send_block_index_enabled);
		flags.account_block_by_height_index = store.meta.get_flag (transaction, nano::store::meta_key::account_block_by_height_index_enabled);

		logger.debug (nano::log::type::ledger, "Ledger flags loaded: pruning={}, topo_index={}, account_delegator_by_weight={}, account_receivable_by_amount={}, receive_block_by_send_block={}, account_block_by_height={}",
		flags.pruning,
		flags.topo_index,
		flags.account_delegator_by_weight_index,
		flags.account_receivable_by_amount_index,
		flags.receive_block_by_send_block_index,
		flags.account_block_by_height_index);

		// Persisted flags must form a valid combination and every index flag needs its backing table
		// Skipped without the consistency check so the --drop_* recovery commands can still open such a store
		if (options.generate_cache.consistency_check)
		{
			release_assert (!(flags.pruning && flags.topo_index), "ledger has both pruning and the topology index enabled, run --drop_topo_index to recover");
			release_assert (!(flags.pruning && flags.any_extended_ledger_index_enabled ()), "ledger has both pruning and extended ledger indices enabled, run --drop_extended_ledger_indices to recover");
			release_assert (!flags.account_delegator_by_weight_index || store.extended.account_delegator_by_weight.present (), "delegator weight index flag is set but its table is absent, run --drop_extended_ledger_indices to recover");
			release_assert (!flags.account_receivable_by_amount_index || store.extended.account_receivable_by_amount.present (), "receivable amount index flag is set but its table is absent, run --drop_extended_ledger_indices to recover");
			release_assert (!flags.receive_block_by_send_block_index || store.extended.receive_block_by_send_block.present (), "receive block lookup index flag is set but its table is absent, run --drop_extended_ledger_indices to recover");
			release_assert (!flags.account_block_by_height_index || store.extended.account_block_by_height.present (), "account block height index flag is set but its table is absent, run --drop_extended_ledger_indices to recover");
		}
	}

	// Apply the requested one-way pruning transition, making the pruning flag authoritative from here on
	if (options.enable_pruning)
	{
		enable_pruning ();
	}

	auto const & generate_cache_flags = options.generate_cache;

	if (generate_cache_flags.account_count || generate_cache_flags.block_count)
	{
		logger.debug (nano::log::type::ledger, "Generating block count cache...");

		store.account.for_each_par (
		[this] (store::read_transaction const &, auto i, auto n) {
			uint64_t block_count_l{ 0 };
			uint64_t account_count_l{ 0 };
			for (; i != n; ++i)
			{
				nano::account_info const & info (i->second);
				block_count_l += info.block_count;
				++account_count_l;
			}
			this->cache.block_count += block_count_l;
			this->cache.account_count += account_count_l;
		});

		logger.debug (nano::log::type::ledger, "Block count cache generated");
	}

	if (generate_cache_flags.cemented_count)
	{
		logger.debug (nano::log::type::ledger, "Generating cemented count cache...");

		store.confirmation_height.for_each_par (
		[this] (store::read_transaction const &, auto i, auto n) {
			uint64_t cemented_count_l (0);
			for (; i != n; ++i)
			{
				cemented_count_l += i->second.height;
			}
			this->cache.cemented_count += cemented_count_l;
		});

		logger.debug (nano::log::type::ledger, "Cemented count cache generated");
	}

	{
		logger.debug (nano::log::type::ledger, "Generating pruned count cache...");

		auto transaction = store.tx_begin_read ();
		cache.pruned_count = store.pruned.count (transaction);

		logger.debug (nano::log::type::ledger, "Pruned count cache generated");

		// The persisted pruning flag is authoritative, pruned entries must never exist without it
		if (options.generate_cache.consistency_check)
		{
			release_assert (flags.pruning || cache.pruned_count == 0, "ledger contains pruned blocks but is not marked as pruned", std::to_string (cache.pruned_count));
		}
	}

	if (generate_cache_flags.reps)
	{
		logger.debug (nano::log::type::ledger, "Generating representative weights cache...");

		store.rep_weight.for_each_par (
		[this] (store::read_transaction const &, auto i, auto n) {
			nano::rep_weights rep_weights_l{ this->store.rep_weight };
			for (; i != n; ++i)
			{
				rep_weights_l.put (i->first, i->second.number ());
			}
			this->rep_weights.append_from (rep_weights_l);
		});

		store.pending.for_each_par (
		[this] (store::read_transaction const &, auto i, auto n) {
			nano::rep_weights rep_weights_l{ this->store.rep_weight };
			for (; i != n; ++i)
			{
				rep_weights_l.put_unused (i->second.amount.number ());
			}
			this->rep_weights.append_from (rep_weights_l);
		});

		logger.debug (nano::log::type::ledger, "Representative weights cache generated");
	}

	// Use larger precision types to detect potential overflow issues
	nano::uint256_t active_balance, pending_balance, burned_balance;

	if (generate_cache_flags.consistency_check)
	{
		logger.debug (nano::log::type::ledger, "Verifying ledger balance consistency...");

		// Verify sum of all account and pending balances
		nano::locked<nano::uint256_t> active_balance_s{ 0 };
		nano::locked<nano::uint256_t> pending_balance_s{ 0 };
		nano::locked<nano::uint256_t> burned_balance_s{ 0 };

		store.account.for_each_par (
		[&] (store::read_transaction const &, auto i, auto n) {
			nano::uint256_t balance_l{ 0 };
			nano::uint256_t burned_l{ 0 };
			for (; i != n; ++i)
			{
				nano::account_info const & info = i->second;
				if (i->first == constants.burn_account)
				{
					burned_l += info.balance.number ();
				}
				else
				{
					balance_l += info.balance.number ();
				}
			}
			(*active_balance_s.lock ()) += balance_l;
			release_assert (burned_l == 0); // The burn account should not have any active balance
		});

		store.pending.for_each_par (
		[&] (store::read_transaction const &, auto i, auto n) {
			nano::uint256_t balance_l{ 0 };
			nano::uint256_t burned_l{ 0 };
			for (; i != n; ++i)
			{
				nano::pending_key const & key = i->first;
				nano::pending_info const & info = i->second;
				if (key.account == constants.burn_account)
				{
					burned_l += info.amount.number ();
				}
				else
				{
					balance_l += info.amount.number ();
				}
			}
			(*pending_balance_s.lock ()) += balance_l;
			(*burned_balance_s.lock ()) += burned_l;
		});

		active_balance = *active_balance_s.lock ();
		pending_balance = *pending_balance_s.lock ();
		burned_balance = *burned_balance_s.lock ();

		release_assert (active_balance <= std::numeric_limits<nano::uint128_t>::max ());
		release_assert (pending_balance <= std::numeric_limits<nano::uint128_t>::max ());
		release_assert (burned_balance <= std::numeric_limits<nano::uint128_t>::max ());

		release_assert (active_balance + pending_balance + burned_balance == constants.genesis_amount, "ledger corruption detected: account and pending balances do not match genesis amount", to_string (active_balance) + " + " + to_string (pending_balance) + " + " + to_string (burned_balance) + " != " + to_string (constants.genesis_amount));
		release_assert (active_balance == rep_weights.get_weight_committed (), "ledger corruption detected: active balance does not match committed representative weights", to_string (active_balance) + " != " + to_string (rep_weights.get_weight_committed ()));
		release_assert (pending_balance + burned_balance == rep_weights.get_weight_unused (), "ledger corruption detected: pending balance does not match unused representative weights", to_string (pending_balance) + " != " + to_string (rep_weights.get_weight_unused ()));

		logger.debug (nano::log::type::ledger, "Ledger balance consistency verified");
	}
	else
	{
		logger.warn (nano::log::type::ledger, "Ledger consistency check skipped; ensure your environment provides data-integrity safeguards");
	}

	if (generate_cache_flags.reps && generate_cache_flags.consistency_check)
	{
		logger.debug (nano::log::type::ledger, "Verifying total weights consistency...");

		rep_weights.verify_consistency (static_cast<nano::uint128_t> (burned_balance));

		logger.debug (nano::log::type::ledger, "Total weights consistency verified");
	}

	logger.info (nano::log::type::ledger, "Block count:    {:>11}", cache.block_count.load ());
	logger.info (nano::log::type::ledger, "Cemented count: {:>11}", cache.cemented_count.load ());
	logger.info (nano::log::type::ledger, "Account count:  {:>11}", cache.account_count.load ());
	logger.info (nano::log::type::ledger, "Pruned count:   {:>11}", cache.pruned_count.load ());
	logger.info (nano::log::type::ledger, "Representative count: {:>5}", rep_weights.size ());
	logger.info (nano::log::type::ledger, "Active balance: {} | pending: {} | burned: {}",
	nano::log::as_nano (static_cast<nano::uint128_t> (active_balance)),
	nano::log::as_nano (static_cast<nano::uint128_t> (pending_balance)),
	nano::log::as_nano (static_cast<nano::uint128_t> (burned_balance)));
	logger.info (nano::log::type::ledger, "Weight committed: {} | unused: {}",
	nano::log::as_nano (rep_weights.get_weight_committed ()),
	nano::log::as_nano (rep_weights.get_weight_unused ()));

	initialize_extended_ledger_indices ();
}

void nano::ledger::verify_consistency (secure::transaction const & transaction) const
{
	rep_weights.verify_consistency (0); // It's impractical to recompute burned weight, so we skip it here
}

bool nano::ledger::block_uncemented (secure::transaction const & transaction, nano::block_hash const & hash) const
{
	auto block = any.block_get (transaction, hash);
	if (block)
	{
		return !cemented.block_exists (transaction, *block);
	}
	return false; // Block doesn't exist
}

nano::uint128_t nano::ledger::account_receivable (secure::transaction const & transaction_a, nano::account const & account_a, bool only_confirmed_a) const
{
	nano::uint128_t result (0);
	nano::account end (account_a.number () + 1);
	for (auto i (store.pending.begin (transaction_a, nano::pending_key (account_a, 0))), n (store.pending.begin (transaction_a, nano::pending_key (end, 0))); i != n; ++i)
	{
		nano::pending_info const & info (i->second);
		if (only_confirmed_a)
		{
			if (cemented.block_exists_or_pruned (transaction_a, i->first.hash))
			{
				result += info.amount.number ();
			}
		}
		else
		{
			result += info.amount.number ();
		}
	}
	return result;
}

/*
 * Cements the target after everything it depends on, each block after its previous block and a receive after its source.
 * A block waits for the first uncemented block of its own account, or of its source's account once its previous block is cemented.
 * The walk thereby goes from the target straight to the cemented frontier and keeps one waiting block for each account it crosses.
 * One call cements at most max_blocks blocks and keeps as many waiting, the next call finds its way from the target again.
 */
std::deque<std::shared_ptr<nano::block>> nano::ledger::cement (secure::write_transaction & transaction, nano::block_hash const & target_hash, size_t max_blocks)
{
	std::deque<std::shared_ptr<nano::block>> result;

	auto const target = any.block_get (transaction, target_hash);
	release_assert (target, "attempting to cement a non-existent block", target_hash.to_string ());

	// A refresh lets other writers in, and the walk ends once one of them rolled the target back
	bool target_gone = false;

	// Cements a block whose dependencies are cemented, true as well for a block cemented already
	auto const try_cement = [&] (std::shared_ptr<nano::block> const & block) {
		if (target_gone)
		{
			return false;
		}
		auto const confirmed = store.confirmation_height.get (transaction, block->account ()).value_or (nano::confirmation_height_info{});
		auto const height = block->sideband ().height;
		if (height <= confirmed.height)
		{
			return true;
		}
		auto const source = block->dependencies ()[1];
		if (height > confirmed.height + 1 || !(source.is_zero () || cemented.block_exists_or_pruned (transaction, source)))
		{
			return false;
		}

		cement_one (transaction, *block);
		result.push_back (block);

		// Refresh the transaction to avoid long-running transactions, which lets a rollback in
		if (transaction.refresh_if_needed () && !any.block_exists (transaction, target_hash))
		{
			target_gone = true;
		}
		return true;
	};

	// The first uncemented block of the account the block waits for: its own while its previous block is not cemented, else its source's
	auto const get_blocker = [&] (std::shared_ptr<nano::block> const & block) -> std::optional<std::shared_ptr<nano::block>> {
		if (target_gone)
		{
			return std::nullopt;
		}
		auto account = block->account ();
		auto confirmed = store.confirmation_height.get (transaction, account).value_or (nano::confirmation_height_info{});
		if (block->sideband ().height <= confirmed.height + 1)
		{
			auto const source = any.block_get (transaction, block->dependencies ()[1]);
			release_assert (source != nullptr, "missing dependency block", block->dependencies ()[1].to_string ());
			account = source->account ();
			confirmed = store.confirmation_height.get (transaction, account).value_or (nano::confirmation_height_info{});
		}
		return first_uncemented (transaction, account, confirmed);
	};

	// Nothing the walk waits for leads back to an account it already waits on
	auto const get_account = [] (std::shared_ptr<nano::block> const & block) {
		return block->account ();
	};

	auto const walk = nano::bounded_lazy_dfs (target, try_cement, get_blocker, get_account, { .max_depth = max_blocks, .max_resolved = max_blocks });
	release_assert (walk.status != nano::bounded_lazy_dfs_status::cycle, "cementing reached an account it already waits on");
	release_assert (walk.status != nano::bounded_lazy_dfs_status::blocked || target_gone);

	stats.inc (nano::stat::type::ledger, walk.status == nano::bounded_lazy_dfs_status::resolved ? nano::stat::detail::cementing : nano::stat::detail::cementing_overflow);
	stats.inc (nano::stat::type::ledger, nano::stat::detail::cemented, result.size ());

	return result;
}

std::shared_ptr<nano::block> nano::ledger::first_uncemented (secure::transaction const & transaction, nano::account const & account, nano::confirmation_height_info const & confirmed) const
{
	// The account's first block when none is cemented, else the successor of its cemented frontier
	auto const hash = confirmed.height == 0 ? any.account_get (transaction, account).value_or (nano::account_info{}).open_block : any.block_successor (transaction, confirmed.frontier).value_or (0);
	auto block = any.block_get (transaction, hash);
	release_assert (block != nullptr, "account has no uncemented block", account.to_account ());
	release_assert (block->sideband ().height == confirmed.height + 1, "confirmation height and cemented frontier disagree", account.to_account ());
	return block;
}

nano::block_status nano::ledger::process (secure::write_transaction const & transaction, std::shared_ptr<nano::block> block, std::optional<nano::signature_verification> const & verification)
{
	debug_assert (!work.validate_entry (*block) || constants.genesis == nano::dev::genesis);

	auto const verdict = nano::ledger_process{ transaction, *this, verification }.check (*block);
	if (verdict.status == nano::block_status::progress)
	{
		block->sideband_set (verdict.sideband);
		apply (transaction, *block, verdict.change);
	}
	return verdict.status;
}

namespace
{
class representative_block_visitor final : public nano::block_visitor
{
public:
	representative_block_visitor (nano::secure::transaction const & transaction, nano::ledger const & ledger) :
		transaction{ transaction },
		ledger{ ledger }
	{
	}

	void compute (nano::block_hash const & hash)
	{
		current = hash;
		while (result.is_zero ())
		{
			auto block = ledger.any.block_get (transaction, current);
			release_assert (block != nullptr);
			block->visit (*this);
		}
	}

	void send_block (nano::send_block const & block) override
	{
		current = block.previous ();
	}
	void receive_block (nano::receive_block const & block) override
	{
		current = block.previous ();
	}
	void open_block (nano::open_block const & block) override
	{
		result = block.hash ();
	}
	void change_block (nano::change_block const & block) override
	{
		result = block.hash ();
	}
	void state_block (nano::state_block const & block) override
	{
		result = block.hash ();
	}

	nano::secure::transaction const & transaction;
	nano::ledger const & ledger;

	nano::block_hash current{ 0 };
	nano::block_hash result{ 0 };
};
}

nano::block_hash nano::ledger::representative_block (secure::transaction const & transaction, nano::block_hash const & hash) const
{
	representative_block_visitor visitor{ transaction, *this };
	visitor.compute (hash);
	auto result = visitor.result;
	debug_assert (result.is_zero () || any.block_exists (transaction, result));
	return result;
}

std::string nano::ledger::block_text (char const * hash_a)
{
	return block_text (nano::block_hash (hash_a));
}

std::string nano::ledger::block_text (nano::block_hash const & hash_a)
{
	std::string result;
	auto transaction = tx_begin_read ();
	auto block_l = any.block_get (transaction, hash_a);
	if (block_l != nullptr)
	{
		block_l->serialize_json (result);
	}
	return result;
}

std::deque<std::shared_ptr<nano::block>> nano::ledger::random_blocks (secure::transaction const & transaction, size_t count) const
{
	std::deque<std::shared_ptr<nano::block>> result;

	auto const starting_hash = nano::random_pool::generate<nano::block_hash> ();

	// It is more efficient to choose a random starting point and pick a few sequential blocks from there
	auto it = store.block.begin (transaction, starting_hash);
	auto const end = store.block.end (transaction);
	while (result.size () < count)
	{
		if (it != end)
		{
			result.push_back (it->second.block);
		}
		++it; // Store iterators wrap around when reaching the end
	}

	return result;
}

bool nano::ledger::bootstrap_height_reached () const
{
	return cache.block_count >= bootstrap_weights.max_blocks;
}

nano::rep_weight_map nano::ledger::rep_weights_snapshot () const
{
	if (!bootstrap_height_reached ())
	{
		nano::rep_weight_map result;
		result.reserve (bootstrap_weights.representatives.size ());
		result.insert (bootstrap_weights.representatives.begin (), bootstrap_weights.representatives.end ());
		return result;
	}
	else
	{
		return rep_weights.get_all ();
	}
}

nano::uint128_t nano::ledger::weight (nano::account const & account) const
{
	if (!bootstrap_height_reached ())
	{
		auto weight = bootstrap_weights.representatives.find (account);
		if (weight != bootstrap_weights.representatives.end ())
		{
			return weight->second;
		}
		return 0;
	}
	else
	{
		return rep_weights.get (account);
	}
}

nano::rep_weight_map nano::ledger::weights (std::span<nano::account const> reps) const
{
	if (!bootstrap_height_reached ())
	{
		nano::rep_weight_map result;
		result.reserve (reps.size ());
		for (auto const & rep : reps)
		{
			auto weight = bootstrap_weights.representatives.find (rep);
			result[rep] = weight != bootstrap_weights.representatives.end () ? weight->second : 0;
		}
		return result;
	}
	else
	{
		return rep_weights.get (reps);
	}
}

void nano::ledger::weights (std::span<nano::account const> reps, std::span<nano::uint128_t> weights) const
{
	release_assert (reps.size () == weights.size ());

	if (!bootstrap_height_reached ())
	{
		for (size_t index = 0; index < reps.size (); ++index)
		{
			auto const weight = bootstrap_weights.representatives.find (reps[index]);
			weights[index] = weight != bootstrap_weights.representatives.end () ? weight->second : 0;
		}
	}
	else
	{
		rep_weights.get (reps, weights);
	}
}

nano::uint128_t nano::ledger::weight_exact (secure::transaction const & txn_a, nano::account const & representative_a) const
{
	return store.rep_weight.get (txn_a, representative_a);
}

/*
 * The target's account comes off from its head down to the target.
 * A send whose receive is in the ledger first needs the account that received it to come off down to that receive, and so on along a cascade.
 * bounded_lazy_dfs walks that cascade for each head with its stack on the heap, so the depth of a cascade costs no call stack.
 * Every block removed was at the head of its account with nothing depending on it, so the ledger is consistent wherever a call stops.
 * Nothing is kept between calls: the next one finds its way from the target again.
 */
nano::rollback_result nano::ledger::rollback (secure::write_transaction const & transaction, nano::block_hash const & target, size_t const max_blocks)
{
	nano::rollback_result result;
	nano::ledger_rollback rollback{ transaction, *this };

	// Reads a block the rollback has to remove, which a consistent ledger has
	auto const block_to_remove = [&] (nano::block_hash const & hash) {
		auto block = any.block_get (transaction, hash);
		if (block == nullptr)
		{
			throw std::runtime_error{ "Block to roll back is missing from the ledger: " + hash.to_string () };
		}
		return block;
	};

	// Undoes a block at the head of its account, false for a send whose receive is still in the ledger
	auto const try_remove = [&] (std::shared_ptr<nano::block> const & block) {
		auto const change = rollback.check (*block);
		if (!change)
		{
			return false;
		}
		undo (transaction, *block, change.value ());
		result.blocks.push_back (block);
		return true;
	};

	// What such a send waits for: the head of the account that received it, nothing when that head is cemented
	auto const get_blocker = [&] (std::shared_ptr<nano::block> const & send) -> std::optional<std::shared_ptr<nano::block>> {
		auto head = block_to_remove (any.account_head (transaction, send->destination ()));
		if (cemented.block_exists (transaction, *head))
		{
			return std::nullopt;
		}
		return head;
	};

	// A cascade passes through an account once, coming back to one takes a cycle of blocks
	auto const get_account = [] (std::shared_ptr<nano::block> const & block) {
		return block->account ();
	};

	auto const first = block_to_remove (target);
	if (cemented.block_exists (transaction, *first))
	{
		result.status = nano::rollback_status::cemented;
		return result;
	}

	// Each head of the target's account goes with everything its removal waits for, the target last
	while (true)
	{
		auto const info = any.account_get (transaction, first->account ());
		release_assert (info);
		auto const head = info->head == target ? first : any.block_get (transaction, info->head);
		release_assert (head != nullptr);

		// The walk keeps as many blocks waiting as the call may remove, and removes no more than the call has left
		auto const walk = nano::bounded_lazy_dfs (head, try_remove, get_blocker, get_account, { .max_depth = max_blocks, .max_resolved = max_blocks - result.blocks.size () });
		release_assert (walk.status != nano::bounded_lazy_dfs_status::cycle, "rollback cascade reached an account it is already rolling back");
		if (walk.status == nano::bounded_lazy_dfs_status::blocked)
		{
			result.status = nano::rollback_status::cemented;
			return result;
		}
		if (walk.status == nano::bounded_lazy_dfs_status::resolved && info->head == target)
		{
			return result;
		}
		if (result.blocks.size () >= max_blocks)
		{
			result.status = nano::rollback_status::incomplete;
			return result;
		}
	}
}

// Return latest root for account, account number if there are no blocks for this account.
nano::root nano::ledger::latest_root (secure::transaction const & transaction_a, nano::account const & account_a)
{
	auto info = any.account_get (transaction_a, account_a);
	if (!info)
	{
		return account_a;
	}
	else
	{
		return info->head;
	}
}

bool nano::ledger::dependencies_cemented (secure::transaction const & transaction, nano::block const & block) const
{
	release_assert (block.has_sideband ());
	auto dependencies = block.dependencies ();
	return std::all_of (dependencies.begin (), dependencies.end (), [this, &transaction] (nano::block_hash const & hash) {
		return hash.is_zero () || cemented.block_exists_or_pruned (transaction, hash);
	});
}

bool nano::ledger::is_epoch_link (nano::link const & link_a) const
{
	return constants.epochs.is_epoch_link (link_a);
}

std::optional<nano::block_hash> nano::ledger::find_block_hash_by_height (secure::transaction const & transaction, nano::account const & account, uint64_t height) const
{
	if (height == 0)
	{
		return std::nullopt;
	}

	if (flags.account_block_by_height_index)
	{
		if (auto indexed_hash = store.extended.account_block_by_height.get (transaction, { account, height }))
		{
			return indexed_hash;
		}
		else
		{
			return std::nullopt;
		}
	}

	auto info = any.account_get (transaction, account);
	if (!info || height > info->block_count)
	{
		return std::nullopt;
	}

	if (height - 1 <= info->block_count - height)
	{
		auto hash = info->open_block;
		while (!hash.is_zero ())
		{
			auto block = any.block_get (transaction, hash);
			if (!block)
			{
				return std::nullopt;
			}
			auto const block_height = block->sideband ().height;
			if (block_height == height)
			{
				return hash;
			}
			if (block_height > height)
			{
				break;
			}
			hash = any.block_successor (transaction, hash).value_or (0);
		}
	}
	else
	{
		auto hash = info->head;
		while (!hash.is_zero ())
		{
			auto block = any.block_get (transaction, hash);
			if (!block)
			{
				return std::nullopt;
			}
			auto const block_height = block->sideband ().height;
			if (block_height == height)
			{
				return hash;
			}
			if (block_height < height)
			{
				break;
			}
			hash = block->previous ();
		}
	}
	return std::nullopt;
}

/** Given the block hash of a send block, find the associated receive block that receives that send.
 *  The send block hash is not checked in any way, it is assumed to be correct.
 * @return Return the receive block on success and null on failure
 */
std::shared_ptr<nano::block> nano::ledger::find_receive_block_by_send_hash (secure::transaction const & transaction, nano::account const & destination, nano::block_hash const & send_block_hash)
{
	std::shared_ptr<nano::block> result;
	debug_assert (send_block_hash != 0);

	if (flags.receive_block_by_send_block_index)
	{
		if (auto receive_block_hash = store.extended.receive_block_by_send_block.get (transaction, send_block_hash))
		{
			return cemented.block_get (transaction, receive_block_hash.value ());
		}
		return nullptr;
	}

	// get the cemented frontier
	auto const info = store.confirmation_height.get (transaction, destination);
	if (!info)
	{
		return nullptr;
	}
	auto possible_receive_block = any.block_get (transaction, info.value ().frontier);

	// walk down the chain until the source field of a receive block matches the send block hash
	while (possible_receive_block != nullptr)
	{
		if (possible_receive_block->is_receive () && send_block_hash == possible_receive_block->source ())
		{
			// we have a match
			result = possible_receive_block;
			break;
		}

		possible_receive_block = any.block_get (transaction, possible_receive_block->previous ());
	}

	return result;
}

std::shared_ptr<nano::block> nano::ledger::block_find (secure::transaction const & transaction, nano::block_hash const & hash, nano::root const & root) const
{
	// First try lookup by hash
	if (auto block = any.block_get (transaction, hash))
	{
		return block;
	}
	// If hash is not found, try lookup by root
	if (!root.is_zero ())
	{
		// Search for successor of root
		if (auto successor = any.block_successor (transaction, root.as_block_hash ()))
		{
			return any.block_get (transaction, successor.value ());
		}
		// If that fails treat root as account
		if (auto info = any.account_get (transaction, root.as_account ()))
		{
			return any.block_get (transaction, info->open_block);
		}
	}
	return nullptr;
}

std::optional<nano::account> nano::ledger::linked_account (secure::transaction const & transaction, nano::block const & block)
{
	if (block.is_send ())
	{
		return block.destination ();
	}
	if (block.is_receive ())
	{
		return any.block_account (transaction, block.source ());
	}
	return std::nullopt;
}

nano::account nano::ledger::epoch_signer (nano::link const & link) const
{
	return constants.epochs.signer (constants.epochs.epoch (link));
}

std::optional<nano::account> nano::ledger::block_signer (secure::transaction const & transaction, nano::block const & block) const
{
	switch (block.type ())
	{
		case nano::block_type::open:
		{
			return block.account_field ().value ();
		}
		case nano::block_type::state:
		{
			auto const account = block.account_field ().value ();
			auto const link = block.link_field ().value ();
			if (!is_epoch_link (link))
			{
				return account;
			}
			else
			{
				// An epoch block keeps its predecessor's balance and carries the epoch signer's signature, any other block with an epoch link is a send signed by the account
				nano::amount previous_balance{ 0 };
				if (!block.previous ().is_zero ())
				{
					auto const balance = any.block_balance (transaction, block.previous ());
					if (!balance)
					{
						return std::nullopt;
					}
					previous_balance = balance.value ();
				}
				return block.balance_field ().value () == previous_balance ? epoch_signer (link) : account;
			}
		}
		case nano::block_type::send:
		case nano::block_type::receive:
		case nano::block_type::change:
		{
			// Legacy blocks are signed by the account that owns their predecessor
			return any.block_account (transaction, block.previous ());
		}
		default:
		{
			release_assert (false, "unexpected block type");
		}
	}
}

nano::link nano::ledger::epoch_link (nano::epoch epoch) const
{
	return constants.epochs.link (epoch);
}

/*
 * A block moves between the ledger's sets one step at a time: apply adds it, undo removes it, cement_one cements it and prune_one prunes it.
 * Per account the pruned blocks, the cemented blocks and the blocks in the ledger are prefixes of the chain, each inside the next, genesis staying unpruned.
 * Each move takes the block at the edge it moves and asserts so: undo an uncemented head, cement_one the block right above the confirmation height, prune_one a block below the cemented frontier.
 */

/*
 * A block that follows its account's head goes into the ledger with everything adding it changes.
 * The sideband is set already: it is stored with the block, and it tells a send and a receive apart.
 */
void nano::ledger::apply (secure::write_transaction const & transaction, nano::block const & block, nano::block_change const & change)
{
	auto const & hash = block.hash ();
	auto const account = block.account ();
	release_assert (change.before.head == block.previous (), "block does not follow its account's head", hash.to_string ());
	release_assert (change.after.head == hash);

	// The block with its sideband, and its place in the topology
	put_block (transaction, hash, block);
	auto const topo_height = block.sideband ().topo_height;
	if (topo_height != 0)
	{
		store.topology.put (transaction, { topo_height, hash });
	}

	// The account's weight follows its balance and representative
	move_weight (transaction, change.before, change.after);

	// A send leaves an entry to receive, a receive takes one
	if (block.is_send ())
	{
		put_pending (transaction, nano::pending_key{ block.destination (), hash }, change.receivable.value ());
	}
	else if (block.is_receive ())
	{
		del_pending (transaction, nano::pending_key{ account, block.source () }, change.receivable.value ());
	}

	// The account now ends at the block
	update_account (transaction, account, change.before, change.after);
	++cache.block_count;

	stats.inc (nano::stat::type::ledger, to_ledger_stat_detail (block));
}

/*
 * A block at the head of its account comes off the ledger with everything adding it changed.
 */
void nano::ledger::undo (secure::write_transaction const & transaction, nano::block const & block, nano::block_change const & change)
{
	auto const & hash = block.hash ();
	auto const account = block.account ();
	release_assert (change.after.head == hash, "block to undo is not the head of its account", hash.to_string ());
	release_assert (change.before.head == block.previous ());

	// Only a block above its account's confirmation height comes off
	auto const confirmed = store.confirmation_height.get (transaction, account).value_or (nano::confirmation_height_info{});
	release_assert (block.sideband ().height > confirmed.height, "rolling back a cemented block", hash.to_string ());

	// The account ends at the block's predecessor again, or is gone when the block opened it
	update_account (transaction, account, change.after, change.before);

	// A send takes back the entry it left, a receive gives back the entry it took
	if (block.is_send ())
	{
		del_pending (transaction, nano::pending_key{ block.destination (), hash }, change.receivable.value ());
	}
	else if (block.is_receive ())
	{
		put_pending (transaction, nano::pending_key{ account, block.source () }, change.receivable.value ());
	}

	// The weight moves back
	move_weight (transaction, change.after, change.before);

	// The block with its successor entry and its place in the topology
	del_block (transaction, hash, block);
	if (!block.previous ().is_zero ())
	{
		store.successor.del (transaction, block.previous ());
	}
	auto const topo_height = block.sideband ().topo_height;
	if (topo_height != 0)
	{
		store.topology.del (transaction, { topo_height, hash });
	}
	--cache.block_count;

	// Legacy blocks count by their type, a state block as the send or receive it was and as an open when it was the account's first block
	if (block.type () == nano::block_type::state)
	{
		if (block.is_send ())
		{
			stats.inc (nano::stat::type::rollback, nano::stat::detail::send);
		}
		else if (block.is_receive ())
		{
			stats.inc (nano::stat::type::rollback, nano::stat::detail::receive);
		}
		if (block.previous ().is_zero ())
		{
			stats.inc (nano::stat::type::rollback, nano::stat::detail::open);
		}
	}
	else
	{
		stats.inc (nano::stat::type::rollback, to_ledger_stat_detail (block));
	}
}

/*
 * A block whose dependencies are cemented becomes its account's cemented frontier.
 */
void nano::ledger::cement_one (secure::write_transaction & transaction, nano::block const & block)
{
	auto const account = block.account ();
	auto const height = block.sideband ().height;

	// Only the block right above its account's confirmation height is cemented
	auto const confirmed = store.confirmation_height.get (transaction, account).value_or (nano::confirmation_height_info{});
	release_assert (height == confirmed.height + 1, "cementing a block that is not right above the confirmation height", block.hash ().to_string ());
	debug_assert (dependencies_cemented (transaction, block));

	store.confirmation_height.put (transaction, account, nano::confirmation_height_info{ height, block.hash () });
	++cache.cemented_count;

	stats.inc (nano::stat::type::confirmation_height, nano::stat::detail::blocks_cemented);
}

/*
 * A cemented block below its account's cemented frontier leaves the block table and stays known by its hash.
 */
void nano::ledger::prune_one (secure::write_transaction & transaction, nano::block const & block)
{
	auto const & hash = block.hash ();

	// Only a block below the cemented frontier is pruned, the frontier stays for the block that follows it
	auto const confirmed = store.confirmation_height.get (transaction, block.account ()).value_or (nano::confirmation_height_info{});
	release_assert (block.sideband ().height < confirmed.height, "pruning a block that is not below the cemented frontier", hash.to_string ());

	del_block (transaction, hash, block);
	store.pruned.put (transaction, hash);
	++cache.pruned_count;
}

/*
 * Weight moves between representatives as an account's entry changes.
 * An account that is not open carries no weight, so opening one adds its balance and removing its first block takes it away.
 */
void nano::ledger::move_weight (secure::write_transaction const & transaction, nano::account_info const & from, nano::account_info const & to)
{
	if (from.head.is_zero ())
	{
		// Nothing moves for an account that opens with no balance
		if (!to.balance.is_zero ())
		{
			rep_weights.add (transaction, to.representative, to.balance.number ());
		}
	}
	else if (to.head.is_zero ())
	{
		// Nothing moves for an account that closes with no balance
		if (!from.balance.is_zero ())
		{
			rep_weights.sub (transaction, from.representative, from.balance.number ());
		}
	}
	else
	{
		rep_weights.move_add_sub (transaction, from.representative, from.balance.number (), to.representative, to.balance.number ());
	}
}

void nano::ledger::update_account (secure::write_transaction const & transaction_a, nano::account const & account_a, nano::account_info const & old_a, nano::account_info const & new_a)
{
	if (!new_a.head.is_zero ())
	{
		// Blocks that change neither representative nor balance, e.g. epoch blocks, keep the existing delegator index entry valid
		bool const delegator_key_changed = old_a.head.is_zero () || old_a.representative != new_a.representative || old_a.balance != new_a.balance;
		if (flags.account_delegator_by_weight_index && delegator_key_changed && !old_a.head.is_zero ())
		{
			store.extended.account_delegator_by_weight.del (transaction_a, { old_a.representative, old_a.balance, account_a });
		}
		if (old_a.head.is_zero () && new_a.open_block == new_a.head)
		{
			++cache.account_count;
		}
		if (!old_a.head.is_zero () && old_a.epoch () != new_a.epoch ())
		{
			// store.account.put won't erase existing entries if they're in different tables
			store.account.del (transaction_a, account_a);
		}
		store.account.put (transaction_a, account_a, new_a);
		if (flags.account_delegator_by_weight_index && delegator_key_changed)
		{
			store.extended.account_delegator_by_weight.put (transaction_a, { new_a.representative, new_a.balance, account_a });
		}
	}
	else
	{
		debug_assert (!store.confirmation_height.exists (transaction_a, account_a));
		store.account.del (transaction_a, account_a);
		if (flags.account_delegator_by_weight_index && !old_a.head.is_zero ())
		{
			store.extended.account_delegator_by_weight.del (transaction_a, { old_a.representative, old_a.balance, account_a });
		}
		release_assert (cache.account_count > 0);
		--cache.account_count;
	}
}

void nano::ledger::put_block (nano::store::write_transaction const & transaction_a, nano::block_hash const & hash_a, nano::block const & block_a)
{
	release_assert (block_a.hash () == hash_a);
	store.block.put (transaction_a, hash_a, block_a);
	if (flags.account_block_by_height_index)
	{
		store.extended.account_block_by_height.put (transaction_a, { block_a.account (), block_a.sideband ().height }, hash_a);
	}
	if (flags.receive_block_by_send_block_index && block_a.is_receive ())
	{
		store.extended.receive_block_by_send_block.put (transaction_a, block_a.source (), hash_a);
	}
}

void nano::ledger::del_block (nano::store::write_transaction const & transaction_a, nano::block_hash const & hash_a, nano::block const & block_a)
{
	release_assert (block_a.hash () == hash_a);
	if (flags.account_block_by_height_index)
	{
		store.extended.account_block_by_height.del (transaction_a, { block_a.account (), block_a.sideband ().height });
	}
	if (flags.receive_block_by_send_block_index && block_a.is_receive ())
	{
		store.extended.receive_block_by_send_block.del (transaction_a, block_a.source ());
	}
	store.block.del (transaction_a, hash_a);
}

void nano::ledger::put_pending (nano::store::write_transaction const & transaction_a, nano::pending_key const & key_a, nano::pending_info const & info_a)
{
	// A pending entry must never be overwritten, each send block creates its pending entry exactly once
	debug_assert (!store.pending.exists (transaction_a, key_a), "pending entry already exists", key_a.hash.to_string ());
	store.pending.put (transaction_a, key_a, info_a);
	if (flags.account_receivable_by_amount_index)
	{
		store.extended.account_receivable_by_amount.put (transaction_a, { key_a.account, info_a.amount, key_a.hash }, { info_a.source, info_a.epoch });
	}
}

void nano::ledger::del_pending (nano::store::write_transaction const & transaction_a, nano::pending_key const & key_a, nano::pending_info const & info_a)
{
	// The receivable index key is derived from the stored amount, so info_a must be the ledger's own entry
	debug_assert (store.pending.get (transaction_a, key_a) == info_a, "pending entry to be deleted differs from the ledger", key_a.hash.to_string ());
	if (flags.account_receivable_by_amount_index)
	{
		store.extended.account_receivable_by_amount.del (transaction_a, { key_a.account, info_a.amount, key_a.hash });
	}
	store.pending.del (transaction_a, key_a);
}

std::shared_ptr<nano::block> nano::ledger::forked_block (secure::transaction const & transaction_a, nano::block const & block_a)
{
	debug_assert (!any.block_exists (transaction_a, block_a.hash ()));
	auto root (block_a.root ());
	debug_assert (any.block_exists (transaction_a, root.as_block_hash ()) || store.account.exists (transaction_a, root.as_account ()));
	std::shared_ptr<nano::block> result;
	auto successor_l = any.block_successor (transaction_a, root.as_block_hash ());
	if (successor_l)
	{
		result = any.block_get (transaction_a, successor_l.value ());
	}
	if (result == nullptr)
	{
		auto info = any.account_get (transaction_a, root.as_account ());
		release_assert (info);
		result = any.block_get (transaction_a, info->open_block);
		release_assert (result != nullptr);
	}
	return result;
}

void nano::ledger::enable_pruning ()
{
	if (flags.pruning)
	{
		return;
	}

	release_assert (store.get_mode () != nano::store::open_mode::read_only, "pruning cannot be enabled while the backend is opened in read-only mode");
	release_assert (!flags.topo_index, "pruning is incompatible with the topology index, run --drop_topo_index first");
	release_assert (!flags.any_extended_ledger_index_enabled (), "pruning is incompatible with extended ledger indices, run --drop_extended_ledger_indices first");

	{
		auto txn = tx_begin_write ();
		store.meta.put_flag (txn, nano::store::meta_key::pruning_enabled, true);
	}
	flags.pruning = true;

	logger.info (nano::log::type::ledger, "Ledger permanently marked as pruned");
}

/*
 * Prunes the target and the blocks below it in its account, from the lowest one up.
 * An account's pruned blocks thereby stay a prefix of its chain, however a pruning run ends after a batch commit.
 * What a block above the cemented frontier reads stays: the frontier, which it follows, and below a legacy send or receive the blocks down to the one that names the representative, which removing the block reads.
 * Genesis is never pruned.
 */
uint64_t nano::ledger::pruning_action (secure::write_transaction & transaction, nano::block_hash const & target, uint64_t const batch_size)
{
	debug_assert (flags.pruning);

	// A pruned target leaves nothing to do, and genesis stays
	if (target.is_zero () || target == constants.genesis->hash ())
	{
		return 0;
	}
	auto const top = any.block_get (transaction, target);
	if (top == nullptr)
	{
		release_assert (store.pruned.exists (transaction, target), "error finding block for pruning", target.to_string ());
		return 0;
	}

	// The blocks from the cemented frontier down to the one that names the representative stay, or down to the lowest one left where that block is pruned already
	auto const confirmed = store.confirmation_height.get (transaction, top->account ()).value_or (nano::confirmation_height_info{});
	release_assert (top->sideband ().height <= confirmed.height, "pruning a block that is not cemented", target.to_string ());
	auto kept_height = confirmed.height;
	for (auto kept = any.block_get (transaction, confirmed.frontier); kept != nullptr; kept = any.block_get (transaction, kept->previous ()))
	{
		kept_height = kept->sideband ().height;
		if (kept->representative_field ())
		{
			break;
		}
	}

	// The highest block to prune is the target or the one below the blocks that stay, and the lowest is the account's first block, the one above genesis or the one above the blocks pruned before
	// Reading a long chain takes a while, so the walk down lets other writers in after every batch of blocks
	std::shared_ptr<nano::block> highest;
	auto bottom = top;
	uint64_t walked = 0;
	while (true)
	{
		if (bottom->sideband ().height < kept_height && highest == nullptr)
		{
			highest = bottom;
		}
		if (bottom->previous ().is_zero () || bottom->previous () == constants.genesis->hash ())
		{
			break;
		}
		if (++walked % batch_size == 0)
		{
			transaction.commit ();
			transaction.renew ();
		}
		auto previous = any.block_get (transaction, bottom->previous ());
		if (previous == nullptr)
		{
			release_assert (store.pruned.exists (transaction, bottom->previous ()), "error finding block for pruning", bottom->previous ().to_string ());
			break;
		}
		bottom = previous;
	}
	if (highest == nullptr)
	{
		return 0;
	}

	// Each block goes after the blocks below it, with a commit after every batch, and one another pruning run took while the writer was let go is passed over
	uint64_t pruned_count = 0;
	auto hash = bottom->hash ();
	while (true)
	{
		if (auto const block = any.block_get (transaction, hash))
		{
			prune_one (transaction, *block);
			++pruned_count;
			if (pruned_count % batch_size == 0)
			{
				transaction.commit ();
				transaction.renew ();
			}
		}
		else
		{
			release_assert (store.pruned.exists (transaction, hash), "error finding block for pruning", hash.to_string ());
		}
		if (hash == highest->hash ())
		{
			return pruned_count;
		}

		// A pruned block keeps its successor entry
		hash = any.block_successor (transaction, hash).value_or (0);
		release_assert (!hash.is_zero (), "error finding block for pruning");
	}
}

// Balance uses the maximum of current and previous block balance to avoid deprioritizing full sends
// Timestamp uses the previous block's timestamp for least-recently-used ordering within a bucket,
// falling back to the current block's sideband timestamp when there is no previous block (e.g. open blocks)
auto nano::ledger::block_priority (nano::secure::transaction const & transaction, nano::block const & block) const -> block_priority_result
{
	auto const balance = block.balance ();
	auto const previous_block = !block.previous ().is_zero () ? any.block_get (transaction, block.previous ()) : nullptr;
	auto const previous_balance = previous_block ? previous_block->balance () : 0;

	// Handle full send case nicely where the balance would otherwise be 0
	auto const priority_balance = std::max (balance, block.is_send () ? previous_balance : 0);

	// Use previous block timestamp as priority timestamp for least recently used prioritization within the same bucket
	// Account info timestamp is not used here because it will get out of sync when rollbacks happen
	auto const priority_timestamp = previous_block ? previous_block->sideband ().timestamp : block.sideband ().timestamp;
	return { priority_balance, priority_timestamp };
}

nano::epoch nano::ledger::version (nano::block const & block)
{
	if (block.type () == nano::block_type::state)
	{
		return block.sideband ().details.epoch;
	}
	return nano::epoch::epoch_0;
}

nano::epoch nano::ledger::version (secure::transaction const & transaction, nano::block_hash const & hash) const
{
	auto block_l = any.block_get (transaction, hash);
	if (block_l == nullptr)
	{
		return nano::epoch::epoch_0;
	}
	return version (*block_l);
}

uint64_t nano::ledger::cemented_count () const
{
	return cache.cemented_count;
}

uint64_t nano::ledger::block_count () const
{
	return cache.block_count;
}

uint64_t nano::ledger::account_count () const
{
	return cache.account_count;
}

uint64_t nano::ledger::pruned_count () const
{
	return cache.pruned_count;
}

uint64_t nano::ledger::backlog_size () const
{
	auto blocks = cache.block_count.load ();
	auto cemented = cache.cemented_count.load ();
	return (blocks > cemented) ? blocks - cemented : 0;
}

uint64_t nano::ledger::max_backlog () const
{
	auto const count = cemented_count ();
	auto const max_bootstrap_count = bootstrap_weights.max_blocks;

	if (max_backlog_size == 0)
	{
		return 0; // Unlimited backlog
	}

	// Use cemented block count to determine the switch point for backlog
	if (count >= max_bootstrap_count)
	{
		return max_backlog_size;
	}
	else
	{
		// If the bootstrap weight hasn't been reached, we allow a backlog of up to bootstrap_weights.max_blocks
		// This should avoid having to rollback too many blocks once the bootstrap weight is reached
		auto const allowed_backlog = max_bootstrap_count - count;
		return std::max (allowed_backlog, max_backlog_size);
	}
}

nano::container_info nano::ledger::container_info () const
{
	nano::container_info info;
	info.put ("bootstrap_weights", bootstrap_weights.representatives);
	info.add ("rep_weights", rep_weights.container_info ());
	return info;
}

/*
 *
 */

namespace
{
nano::stat::detail to_ledger_stat_detail (nano::block const & block)
{
	switch (block.type ())
	{
		case nano::block_type::send:
			return nano::stat::detail::send;
		case nano::block_type::receive:
			return nano::stat::detail::receive;
		case nano::block_type::open:
			return nano::stat::detail::open;
		case nano::block_type::change:
			return nano::stat::detail::change;
		case nano::block_type::state:
			return block.is_epoch () ? nano::stat::detail::epoch_block : nano::stat::detail::state_block;
		default:
			debug_assert (false);
			return nano::stat::detail::unknown;
	}
}
}
