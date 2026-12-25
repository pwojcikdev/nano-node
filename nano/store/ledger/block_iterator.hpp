#pragma once

#include <nano/lib/numbers.hpp>
#include <nano/store/block_w_sideband.hpp>
#include <nano/store/iterator.hpp>
#include <nano/store/ledger/position_layout.hpp>

#include <functional>
#include <iterator>
#include <utility>
#include <vector>

namespace nano::store::ledger
{
// Iterates blocks forward in hash order, whichever layout holds them
class block_iterator final
{
public:
	using iterator_category = std::forward_iterator_tag;
	using value_type = std::pair<nano::block_hash, nano::store::block_w_sideband>;
	using difference_type = std::ptrdiff_t;
	using pointer = value_type *;
	using const_pointer = value_type const *;
	using reference = value_type &;
	using const_reference = value_type const &;

	// Reads the block stored at a position, nullptr when there is none
	using position_reader = std::function<std::shared_ptr<nano::block> (block_position const &)>;

	// Iterates the rows of the blocks table of the hash layout
	explicit block_iterator (nano::store::iterator && rows);
	// Iterates the hash index of the position layout, reading each block from its position
	block_iterator (nano::store::iterator && index, position_reader);

	block_iterator (block_iterator const &) = delete;
	block_iterator & operator= (block_iterator const &) = delete;
	block_iterator (block_iterator &&) noexcept = default;
	block_iterator & operator= (block_iterator &&) noexcept = default;

	block_iterator & operator++ ();
	const_pointer operator->() const;
	const_reference operator* () const;
	bool operator== (block_iterator const &) const;
	bool is_end () const;

private:
	// Loads the blocks of the row the store iterator is at
	void load ();

	nano::store::iterator iter;
	position_reader reader; // Set when iterating the position layout
	std::vector<value_type> blocks; // Blocks of the current row in hash order, one unless hash prefixes collide
	size_t index{ 0 };
};
}
