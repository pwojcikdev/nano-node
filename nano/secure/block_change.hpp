#pragma once

#include <nano/secure/account_info.hpp>
#include <nano/secure/pending_info.hpp>

#include <optional>

namespace nano
{
// What adding a block to its account writes besides the block itself, and what removing the block writes back
struct block_change
{
	nano::account_info before; // The account's entry without the block, empty when the block opens the account
	nano::account_info after; // The account's entry with the block as its head
	std::optional<nano::pending_info> receivable; // The entry a send creates or a receive takes, empty for any other block
};
}
