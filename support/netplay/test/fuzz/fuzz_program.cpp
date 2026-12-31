// fuzz_program: a program's manifest from the server (bsx_program.cpp).
#include <cstddef>
#include <cstdint>
#include <string>
#include "../../../snes/bsx_program.h"

extern "C" int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size)
{
	BsxProgramManifest m;
	bsx_program_manifest(std::string((const char *)data, size), &m);
	return 0;
}
