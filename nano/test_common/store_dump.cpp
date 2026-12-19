#include <nano/secure/account_info.hpp>
#include <nano/store/backend.hpp>
#include <nano/store/db_val_templ.hpp>
#include <nano/store/ledger_store.hpp>
#include <nano/test_common/store_dump.hpp>

#include <boost/algorithm/hex.hpp>

#include <iterator>
#include <set>

namespace
{
// The value as the dump keeps it: an account entry without its modification time, anything else as stored
std::vector<uint8_t> dump_value (nano::store::table table, std::span<uint8_t const> value)
{
	if (table != nano::store::table::accounts)
	{
		return { value.begin (), value.end () };
	}
	auto info = nano::store::db_val{ value }.convert_to<nano::account_info> ();
	info.modified = 0;
	nano::store::db_val const cleared{ info };
	return { cleared.span_view.begin (), cleared.span_view.end () };
}
}

nano::test::store_dump nano::test::dump_store (nano::store::ledger_store const & store, nano::store::transaction const & transaction)
{
	nano::test::store_dump result;
	for (auto const & definition : store.backend.get_schema ())
	{
		// An optional table that was never created holds nothing
		if (!store.backend.table_open (definition.table))
		{
			continue;
		}
		auto & entries = result.tables[definition.table];
		auto const end = store.backend.end (transaction, definition.table);
		for (auto it = store.backend.begin (transaction, definition.table); it != end; ++it)
		{
			auto const & entry = *it;
			entries.emplace (std::vector<uint8_t> (entry.first.begin (), entry.first.end ()), dump_value (definition.table, entry.second));
		}
	}
	return result;
}

std::vector<std::string> nano::test::dump_difference (nano::test::store_dump const & expected, nano::test::store_dump const & actual)
{
	std::vector<std::string> result;
	auto describe = [&result] (nano::store::table table, std::vector<uint8_t> const & key, std::string_view what) {
		std::string line{ nano::store::to_string (table) };
		line += ": ";
		boost::algorithm::hex (key.begin (), key.end (), std::back_inserter (line));
		line += " ";
		line += what;
		result.push_back (line);
	};

	// A table only one of the dumps has open holds nothing in the other
	std::set<nano::store::table> tables;
	for (auto const & table : expected.tables)
	{
		tables.insert (table.first);
	}
	for (auto const & table : actual.tables)
	{
		tables.insert (table.first);
	}

	std::map<std::vector<uint8_t>, std::vector<uint8_t>> const none;
	for (auto const table : tables)
	{
		auto const expected_table = expected.tables.find (table);
		auto const actual_table = actual.tables.find (table);
		auto const & expected_entries = expected_table != expected.tables.end () ? expected_table->second : none;
		auto const & actual_entries = actual_table != actual.tables.end () ? actual_table->second : none;

		// Entries the actual dump lost or changed
		for (auto const & entry : expected_entries)
		{
			auto const found = actual_entries.find (entry.first);
			if (found == actual_entries.end ())
			{
				describe (table, entry.first, "missing");
			}
			else if (found->second != entry.second)
			{
				describe (table, entry.first, "changed");
			}
		}

		// Entries the actual dump gained
		for (auto const & entry : actual_entries)
		{
			if (!expected_entries.contains (entry.first))
			{
				describe (table, entry.first, "added");
			}
		}
	}
	return result;
}
