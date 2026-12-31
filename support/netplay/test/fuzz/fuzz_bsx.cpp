// fuzz_bsx: what the server's /bsx answers hold (bsx_net.cpp): the broadcast
// body, the room index (the matchmaker), /bsx/clock's answer. The first byte
// picks which.
#include <cstddef>
#include <cstdint>
#include <string>
#include "../../../snes/bsx_net.h"

extern "C" int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size)
{
	if (size < 1) return 0;
	std::string s((const char *)data + 1, size - 1);
	switch (data[0] % 3)
	{
	case 0: { uint32_t v = 0; BsxFiles f; bsx_parse(s, &v, &f); break; }
	case 1: { BsxRooms r = bsx_room_index(s); (void)r; break; }
	case 2: { long long ms = 0; int off = 0; bsx_clock_parse(s, &ms, &off); break; }
	}
	return 0;
}
