#ifndef FE_GIF_H
#define FE_GIF_H

// GIF decoder for the animations of the themes (no library): GIF87a/GIF89a, local and global
// palettes, transparency, interlacing, disposal methods and the delay of every frame.
// The frames are given one at a time, already composed on the whole canvas, so the caller can
// scale each one and drop it: a long GIF never sits in memory at its full size.

#include <inttypes.h>
#include <functional>
#include <vector>

// px: w*h pixels 0xAARRGGBB (alpha 0 or 0xFF), valid only during the call; delay_ms >= 10;
// return 0 to stop. Returns the number of frames given (0 = not a readable GIF).
int fe_gif_decode(const std::vector<uint8_t> &data, int *w, int *h,
	const std::function<int(const uint32_t *px, int delay_ms)> &frame);

#endif
