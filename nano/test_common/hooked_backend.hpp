#pragma once

#include <nano/store/backend.hpp>
#include <nano/store/ledger_store.hpp>

#include <functional>
#include <map>
#include <memory>
#include <span>
#include <string_view>

namespace nano::test
{
// What a point access does with its key
enum class access_kind
{
	get, // Reads the value stored under the key
	exists, // Probes whether the key is stored
	put, // Stores a value under the key
	del, // Deletes the key
};

// A point access about to reach the wrapped backend; the key is only valid while the hook runs
struct point_access
{
	nano::store::table table; // The table accessed
	nano::test::access_kind kind; // What the access does
	std::span<uint8_t const> key; // The key accessed
};

/*
 * Store backend that wraps another backend and runs a callback right before every point access, so a test can observe or interleave at exactly that moment.
 * Everything else is forwarded unchanged, opening and table creation included, so a ledger store can be built on it like on the wrapped backend.
 */
class hooked_backend final : public nano::store::backend
{
public:
	// Called with the point access about to run
	using access_hook = std::function<void (nano::test::point_access const &)>;
	// Called with the table about to be counted
	using count_hook = std::function<void (nano::store::table)>;

	hooked_backend (std::unique_ptr<nano::store::backend> inner, nano::logger &);

	// Runs on the calling thread before get, put, del and exists reach the wrapped backend
	access_hook before_access;
	// Runs on the calling thread before count reaches the wrapped backend, after the caller opened its transaction
	count_hook before_count;

public: // nano::store::backend
	int get (nano::store::transaction const &, nano::store::table, nano::store::db_val const & key, nano::store::db_val & value) const override;
	int put (nano::store::write_transaction const &, nano::store::table, nano::store::db_val const & key, nano::store::db_val const & value) override;
	int del (nano::store::write_transaction const &, nano::store::table, nano::store::db_val const & key) override;
	bool exists (nano::store::transaction const &, nano::store::table, nano::store::db_val const & key) const override;
	uint64_t count (nano::store::transaction const &, nano::store::table) const override;
	bool count_is_exact (nano::store::table) const override;
	int clear (nano::store::table) override;
	bool table_open (nano::store::table) const override;
	bool drop_table_by_name (std::string const & name) override;
	bool table_exists (std::string const & name) const override;
	nano::store::iterator begin (nano::store::transaction const &, nano::store::table) const override;
	nano::store::iterator begin (nano::store::transaction const &, nano::store::table, nano::store::db_val const & key) const override;
	nano::store::iterator end (nano::store::transaction const &, nano::store::table) const override;
	void copy_with_compaction (std::filesystem::path const & destination) override;
	void backup () override;
	void collect_txn_tracker (boost::property_tree::ptree &, std::chrono::milliseconds min_read_time, std::chrono::milliseconds min_write_time) const override;
	void collect_memory_stats (boost::property_tree::ptree &) const override;
	bool success (int status) const override;
	bool not_found (int status) const override;
	std::string error_string (int status) const override;
	nano::store::read_transaction tx_begin_read () const override;
	nano::store::write_transaction tx_begin_write () override;
	nano::database_backend get_type () const override;
	std::string get_vendor () const override;
	std::string get_database_path () const override;

protected:
	void open_impl (nano::store::column_schema, nano::store::open_mode) override;
	void close_impl () override;
	void create_table_impl (nano::store::table, std::string const & name) override;

private:
	void notify (nano::store::table, nano::test::access_kind, nano::store::db_val const & key) const;

	std::unique_ptr<nano::store::backend> inner;
};

// A ledger store built on a hooked backend, with the backend exposed so the test can install its hook
struct hooked_store
{
	std::unique_ptr<nano::store::ledger_store> store;
	hooked_backend & backend;
};

// Fresh ledger store on the default database backend, wrapped in a hooked_backend
hooked_store make_hooked_store ();

// Point accesses of one operation, per table
struct access_counts
{
	std::map<std::string_view, size_t> reads; // Gets and probes per table
	std::map<std::string_view, size_t> writes; // Puts and deletions per table
};

// Counts the point accesses the operation makes through the hooked backend
access_counts count_accesses (nano::test::hooked_backend &, std::function<void ()> const & operation);
}
