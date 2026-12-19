#pragma once

#include <nano/store/fwd.hpp>
#include <nano/store/tables.hpp>

#include <cstdint>
#include <map>
#include <string>
#include <vector>

namespace nano::test
{
/*
 * Every entry of every table a ledger store has open, as raw bytes ordered by key.
 * Account modification times are cleared, since processing a block and rolling it back both stamp the time they ran.
 */
struct store_dump
{
	std::map<nano::store::table, std::map<std::vector<uint8_t>, std::vector<uint8_t>>> tables;
};

// Reads every open table of the store through the transaction, writes it has not committed included
nano::test::store_dump dump_store (nano::store::ledger_store const &, nano::store::transaction const &);
// One line for each entry that is missing from, added to or changed in the actual dump, nothing when the dumps are equal
std::vector<std::string> dump_difference (nano::test::store_dump const & expected, nano::test::store_dump const & actual);
}
