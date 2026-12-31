// fuzz_mp3: the radio's MP3 frames from the server (dr_mp3's frame decoder,
// as bsx_radio.cpp decode() calls it on whatever comes).
#include <cstddef>
#include <cstdint>
#define DR_MP3_IMPLEMENTATION
#define DR_MP3_NO_STDIO
#include "../../../../lib/dr_mp3/dr_mp3.h"

extern "C" int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size)
{
	drmp3dec dec;
	drmp3dec_init(&dec);
	drmp3d_sample_t pcm[DRMP3_MAX_SAMPLES_PER_FRAME];
	size_t used = 0;
	while (used < size)
	{
		drmp3dec_frame_info info;
		drmp3dec_decode_frame(&dec, data + used, (int)(size - used), pcm, &info);
		if (!info.frame_bytes) break;
		used += info.frame_bytes;
	}
	return 0;
}
