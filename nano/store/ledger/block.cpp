#include <nano/secure/parallel_traversal.hpp>
#include <nano/store/db_val_templ.hpp>
#include <nano/store/ledger/block.hpp>
#include <nano/store/ledger/block_row.hpp>
#include <nano/store/ledger/position_layout.hpp>
#include <nano/store/ledger/successor.hpp>

namespace nano::store::ledger
{
block_view::block_view (nano::store::backend & backend_a, nano::store::ledger::successor_view & successor_store_a, nano::store::ledger::position_layout & position_layout_a) :
	backend{ backend_a },
	successor_store{ successor_store_a },
	position_layout{ position_layout_a }
{
}

void block_view::put (nano::store::write_transaction const & txn, nano::block_hash const & hash, nano::block const & block)
{
	release_assert (block.hash () == hash);
	if (position_layout.enabled ())
	{
		position_layout.put (txn, hash, block);
		return;
	}
	auto const vector = serialize_block_row (block);
	raw_put (txn, vector, hash);
	if (!block.previous ().is_zero ())
	{
		successor_store.put (txn, block.previous (), hash);
	}
	debug_assert (block.previous ().is_zero () || successor_store.get (txn, block.previous ()) == hash);
}

void block_view::raw_put (nano::store::write_transaction const & txn, std::vector<uint8_t> const & data, nano::block_hash const & hash)
{
	release_assert (!position_layout.enabled (), "raw block rows are not supported by the position block layout");
	nano::store::db_val value{ data.size (), (void *)data.data () };
	auto status = backend.put (txn, nano::store::table::blocks, hash, value);
	backend.release_assert_success (status);
}

std::shared_ptr<nano::block> block_view::get (nano::store::transaction const & txn, nano::block_hash const & hash) const
{
	if (position_layout.enabled ())
	{
		return position_layout.get (txn, hash);
	}
	auto const value = block_raw_get (txn, hash);
	std::shared_ptr<nano::block> result;
	if (value)
	{
		result = deserialize_block_row (value.value ().span_view);
	}
	return result;
}

void block_view::del (nano::store::write_transaction const & txn, nano::block_hash const & hash)
{
	if (position_layout.enabled ())
	{
		position_layout.del (txn, hash);
		return;
	}
	auto status = backend.del (txn, nano::store::table::blocks, hash);
	backend.release_assert_success (status);
}

bool block_view::exists (nano::store::transaction const & txn, nano::block_hash const & hash) const
{
	if (position_layout.enabled ())
	{
		return position_layout.get (txn, hash) != nullptr;
	}
	return backend.exists (txn, nano::store::table::blocks, hash);
}

uint64_t block_view::count (nano::store::transaction const & txn) const
{
	if (position_layout.enabled ())
	{
		return position_layout.count (txn);
	}
	return backend.count (txn, nano::store::table::blocks);
}

auto block_view::begin (nano::store::transaction const & txn) const -> iterator
{
	if (position_layout.enabled ())
	{
		return position_layout.begin (txn);
	}
	return iterator{ backend.begin (txn, nano::store::table::blocks) };
}

auto block_view::begin (nano::store::transaction const & txn, nano::block_hash const & hash) const -> iterator
{
	if (position_layout.enabled ())
	{
		return position_layout.begin (txn, hash);
	}
	return iterator{ backend.begin (txn, nano::store::table::blocks, hash) };
}

auto block_view::end (nano::store::transaction const & txn) const -> iterator
{
	if (position_layout.enabled ())
	{
		return position_layout.end (txn);
	}
	return iterator{ backend.end (txn, nano::store::table::blocks) };
}

void block_view::for_each_par (std::function<void (nano::store::read_transaction const &, iterator, iterator)> const & action) const
{
	parallel_traversal<nano::uint256_t> (
	[&action, this] (nano::uint256_t const & start, nano::uint256_t const & end, bool const is_last) {
		auto txn = this->backend.tx_begin_read ();
		action (txn, this->begin (txn, start), !is_last ? this->begin (txn, end) : this->end (txn));
	});
}

std::optional<nano::store::db_val> block_view::block_raw_get (nano::store::transaction const & txn, nano::block_hash const & hash) const
{
	nano::store::db_val value;
	auto status = backend.get (txn, nano::store::table::blocks, hash, value);
	release_assert (backend.success (status) || backend.not_found (status), backend.error_string (status));
	std::optional<nano::store::db_val> result;
	if (backend.success (status))
	{
		result = value;
	}
	return result;
}

}
