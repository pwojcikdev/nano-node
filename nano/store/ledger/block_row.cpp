#include <nano/lib/assert.hpp>
#include <nano/lib/block_sideband.hpp>
#include <nano/lib/block_type.hpp>
#include <nano/lib/blocks.hpp>
#include <nano/lib/stream.hpp>
#include <nano/store/ledger/block_row.hpp>

std::vector<uint8_t> nano::store::ledger::serialize_block_row (nano::block const & block)
{
	nano::stream_writer stream;
	nano::serialize_block (stream, block);
	block.sideband ().serialize (stream, block.type ());
	return stream.release ();
}

std::shared_ptr<nano::block> nano::store::ledger::deserialize_block_row (std::span<uint8_t const> bytes)
{
	nano::stream_reader stream{ bytes };
	auto const type = stream.try_read<nano::block_type> ();
	release_assert (type.has_value ());
	auto result = nano::deserialize_block (stream, type.value ());
	release_assert (result != nullptr);
	nano::block_sideband sideband;
	bool const error = sideband.deserialize (stream, type.value ());
	release_assert (!error);
	result->sideband_set (sideband);
	return result;
}
