#pragma once

#include <nano/lib/numbers.hpp>
#include <nano/store/backend.hpp>
#include <nano/store/block_w_sideband.hpp>
#include <nano/store/crawler.hpp>
#include <nano/store/ledger/block_iterator.hpp>

#include <functional>
#include <optional>

namespace nano::store::ledger
{
class position_layout;
class successor_view;

class block_view
{
public:
	using iterator = nano::store::ledger::block_iterator;

public:
	block_view (nano::store::backend &, nano::store::ledger::successor_view &, nano::store::ledger::position_layout &);

	void put (nano::store::write_transaction const &, nano::block_hash const &, nano::block const &);
	void raw_put (nano::store::write_transaction const &, std::vector<uint8_t> const & data, nano::block_hash const &);
	std::shared_ptr<nano::block> get (nano::store::transaction const &, nano::block_hash const &) const;
	void del (nano::store::write_transaction const &, nano::block_hash const &);
	bool exists (nano::store::transaction const &, nano::block_hash const &) const;
	uint64_t count (nano::store::transaction const &) const;
	iterator begin (nano::store::transaction const &, nano::block_hash const &) const;
	iterator begin (nano::store::transaction const &) const;
	iterator end (nano::store::transaction const &) const;
	void for_each_par (std::function<void (nano::store::read_transaction const &, iterator, iterator)> const & action) const;

	template <typename Transaction>
	auto crawl (Transaction & txn, nano::block_hash const & start = { 0 }) const -> nano::store::crawler<block_view, Transaction>
	{
		return nano::store::crawler<block_view, Transaction>{ *this, txn, start };
	}

private:
	std::optional<nano::store::db_val> block_raw_get (nano::store::transaction const &, nano::block_hash const &) const;

private:
	nano::store::backend & backend;
	nano::store::ledger::successor_view & successor_store;
	nano::store::ledger::position_layout & position_layout; // Holds the blocks instead of the blocks table when enabled
};
}
