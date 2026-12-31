// A made-up BS-X BIOS for the tests (test_bsx_save, udp_harness bsxsave): the
// BIOS's new-record code where the real one has it (support/snes/bsx_save.cpp),
// made-up values and tables, filler elsewhere. Never a real BIOS.
#ifndef FAKE_BSX_BIOS_H
#define FAKE_BSX_BIOS_H

#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

static inline size_t fake_bsx_lorom(unsigned bank, unsigned addr) { return ((size_t)(bank & 0x7F) << 15) | (addr & 0x7FFF); }

static inline void fake_bsx_put(std::vector<uint8_t> &rom, unsigned bank, unsigned addr, const char *hex)
{
	size_t at = fake_bsx_lorom(bank, addr);
	for (const char *p = hex; *p; )
	{
		while (*p == ' ') p++;
		if (!*p) break;
		rom[at++] = (uint8_t)strtoul(std::string(p, 2).c_str(), nullptr, 16);
		p += 2;
	}
}

static inline std::vector<uint8_t> fake_bsx_bios()
{
	std::vector<uint8_t> r(0x100000, 0xEE);
	memcpy(r.data() + 0x7FC0, "Satellaview BS-X     ", 21);
	fake_bsx_put(r, 0x80, 0xC957, "22 8F C9 80 22 FF BC 94 AD 8E C9 8F 74 59 10 8F 78 59 10 8F 7C 59 10 8F 80 59 10 "
	                              "8F 84 59 10 8F 88 59 10 A9 53 47 8F 00 50 10 22 D7 C5 81 22 BC C5 80 22 AA C9 80");
	fake_bsx_put(r, 0x80, 0xC98E, "6B");   // (LDA $C98E reads 6B 08: the code's own bytes)
	fake_bsx_put(r, 0x80, 0xC98F, "08 C2 30 A9 00 00 A2 FE 0F 9F 00 50 10 9F 00 50 11 9F 00 50 12 CA CA 10 F0 28 6B");
	fake_bsx_put(r, 0x94, 0xBCFF, "08 8B F4 00 10 AB AB E2 20 C2 10 A2 6D 09 A9 00 9D 06 50 CA 10 FA "
	                              "A2 88 13 8E 1E 50 A2 D9 98 8E 6A 59 A9 94 8D 6C 59 A2 31 A4 8E 6D 59 A9 94 8D 6F 59 "
	                              "AB 22 AA C9 80 28 6B");
	fake_bsx_put(r, 0x81, 0xC5D7, "DA A2 00 02 BF E9 C5 81 9F A0 5C 10 CA CA 10 F4 FA 6B");
	for (unsigned i = 0; i < 0x202; i++) r[fake_bsx_lorom(0x81, 0xC5E9) + i] = (uint8_t)(i * 7 + 1);
	fake_bsx_put(r, 0x80, 0xC5BC, "08 C2 30 A2 12 03 BF D0 C5 80 9F 8C 59 10 CA CA 10 F4 28 6B");
	for (unsigned i = 0; i < 0x314; i++) r[fake_bsx_lorom(0x80, 0xC5D0) + i] = (uint8_t)(i * 13 + 5);
	return r;
}

#endif
