// fuzz_score: a game's score description from the server (score_logic.cpp).
#include <cstddef>
#include <cstdint>
#include <string>
#include "../../score_logic.h"

extern "C" int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size)
{
	ScoreDef d;
	std::string why;
	score_parse(std::string((const char *)data, size), &d, &why);
	return 0;
}
