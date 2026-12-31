// fuzz_proto: the netplay packet decoder (netplay_proto.cpp decode), which
// reads every packet from the other player and from the server's relay.
#include <cstddef>
#include <cstdint>
#include "../../netplay_proto.h"

extern "C" int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size)
{
	netplay::Packet p;
	netplay::decode(data, size, &p, false);
	netplay::decode(data, size, &p, true);
	return 0;
}
