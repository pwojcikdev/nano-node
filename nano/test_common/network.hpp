#pragma once

#include <nano/node/endpoint.hpp>
#include <nano/node/fwd.hpp>
#include <nano/test_common/system.hpp>

namespace nano
{
namespace test
{
	class system;
	/** Waits until a TCP connection is established and returns the TCP channel on success*/
	std::shared_ptr<nano::transport::tcp_channel> establish_tcp (nano::test::system &, nano::node &, nano::endpoint const &);

	/** speculatively (it is not guaranteed that the port will remain free) find a free tcp binding port and return it */
	uint16_t speculatively_choose_a_free_tcp_bind_port ();
}
}
