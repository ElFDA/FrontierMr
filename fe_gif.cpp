// GIF decoder, see fe_gif.h

#include "fe_gif.h"

#include <string.h>

namespace
{

const int MAX_CANVAS = 2048 * 2048; // pixels

struct reader
{
	const uint8_t *p;
	size_t n, i;

	int ok(size_t k) const { return i + k <= n; }
	int u8() { return i < n ? p[i++] : 0; }
	int u16() { int a = u8(); return a | (u8() << 8); }
};

// the data of the sub-blocks (size byte, bytes, ... , 0) in one buffer
int sub_blocks(reader &r, std::vector<uint8_t> *out)
{
	for (;;)
	{
		if (!r.ok(1)) return 0;
		int len = r.u8();
		if (!len) return 1;
		if (!r.ok(len)) return 0;
		if (out) out->insert(out->end(), r.p + r.i, r.p + r.i + len);
		r.i += len;
	}
}

// LZW of the image: indices (w*h) of the palette; 0 if the data is wrong
int lzw(const std::vector<uint8_t> &data, int min_bits, uint8_t *out, size_t count)
{
	if (min_bits < 2 || min_bits > 8) return 0;

	const int clear = 1 << min_bits, end = clear + 1;
	static thread_local uint16_t prefix[4096];
	static thread_local uint8_t suffix[4096], stack[4097];

	int bits = min_bits + 1, next = end + 1, prev = -1;
	uint32_t acc = 0;
	int have = 0;
	size_t pos = 0, done = 0;

	for (int i = 0; i < clear; i++)
	{
		prefix[i] = 0;
		suffix[i] = i;
	}

	while (done < count)
	{
		while (have < bits)
		{
			if (pos >= data.size()) return done > 0;
			acc |= (uint32_t)data[pos++] << have;
			have += 8;
		}
		int code = acc & ((1 << bits) - 1);
		acc >>= bits;
		have -= bits;

		if (code == clear)
		{
			bits = min_bits + 1;
			next = end + 1;
			prev = -1;
			continue;
		}
		if (code == end) break;

		int cur = code, sp = 0;
		if (prev < 0)
		{
			if (code >= clear) return 0;
			out[done++] = suffix[code];
			prev = code;
			continue;
		}

		if (code >= next)
		{
			if (code > next) return 0;
			// the string of the previous code plus its first character
			cur = prev;
			int c = prev;
			while (c >= clear) c = prefix[c];
			stack[sp++] = suffix[c];
		}
		while (cur >= clear)
		{
			if (sp >= 4096) return 0;
			stack[sp++] = suffix[cur];
			cur = prefix[cur];
		}
		stack[sp++] = suffix[cur];
		int first = stack[sp - 1];

		while (sp > 0 && done < count) out[done++] = stack[--sp];

		if (next < 4096)
		{
			prefix[next] = prev;
			suffix[next] = first;
			next++;
			if (next == (1 << bits) && bits < 12) bits++;
		}
		prev = code;
	}
	return done > 0;
}

} // namespace

int fe_gif_decode(const std::vector<uint8_t> &data, int *w_out, int *h_out,
	const std::function<int(const uint32_t *px, int delay_ms)> &frame)
{
	if (data.size() < 14 || memcmp(data.data(), "GIF8", 4) || (data[4] != '7' && data[4] != '9') || data[5] != 'a') return 0;

	reader r = { data.data(), data.size(), 6 };
	int w = r.u16(), h = r.u16();
	int flags = r.u8();
	r.u8(); // background (the canvas starts transparent, as browsers do)
	r.u8(); // aspect
	if (w <= 0 || h <= 0 || (int64_t)w * h > MAX_CANVAS) return 0;

	uint32_t global[256];
	int global_n = 0;
	if (flags & 0x80)
	{
		global_n = 2 << (flags & 7);
		if (!r.ok(3 * global_n)) return 0;
		for (int i = 0; i < global_n; i++, r.i += 3) global[i] = 0xFF000000 | (r.p[r.i] << 16) | (r.p[r.i + 1] << 8) | r.p[r.i + 2];
	}

	std::vector<uint32_t> canvas((size_t)w * h, 0), saved;
	std::vector<uint8_t> idx, lz;
	int count = 0;

	// graphic control extension of the next image
	int delay = 0, disposal = 0, transparent = -1;
	// what the previous image asks for before the next one
	int prev_disposal = 0, px0 = 0, py0 = 0, pw = 0, ph = 0;

	*w_out = w;
	*h_out = h;

	while (r.ok(1))
	{
		int b = r.u8();
		if (b == 0x3B) break;

		if (b == 0x21)
		{
			int label = r.u8();
			if (label == 0xF9 && r.ok(5) && r.p[r.i] >= 4)
			{
				int len = r.u8();
				int packed = r.u8();
				delay = r.u16();
				int t = r.u8();
				r.i += len - 4;
				disposal = (packed >> 2) & 7;
				transparent = (packed & 1) ? t : -1;
			}
			if (!sub_blocks(r, 0)) break;
			continue;
		}
		if (b != 0x2C) break;

		if (!r.ok(9)) break;
		int ix = r.u16(), iy = r.u16(), iw = r.u16(), ih = r.u16();
		int ipacked = r.u8();

		uint32_t local[256];
		const uint32_t *pal = global;
		int pal_n = global_n;
		if (ipacked & 0x80)
		{
			pal_n = 2 << (ipacked & 7);
			if (!r.ok(3 * pal_n)) break;
			for (int i = 0; i < pal_n; i++, r.i += 3) local[i] = 0xFF000000 | (r.p[r.i] << 16) | (r.p[r.i + 1] << 8) | r.p[r.i + 2];
			pal = local;
		}

		int min_bits = r.u8();
		lz.clear();
		if (!sub_blocks(r, &lz)) break;
		if (iw <= 0 || ih <= 0 || (int64_t)iw * ih > MAX_CANVAS) break;

		idx.assign((size_t)iw * ih, 0);
		if (!lzw(lz, min_bits, idx.data(), idx.size())) break;

		// the previous image is disposed of before this one is drawn
		if (prev_disposal == 2)
		{
			for (int y = py0; y < py0 + ph && y < h; y++)
				for (int x = px0; x < px0 + pw && x < w; x++) canvas[(size_t)y * w + x] = 0;
		}
		else if (prev_disposal == 3 && saved.size() == canvas.size()) canvas = saved;

		if (disposal == 3) saved = canvas;

		static const int start[4] = { 0, 4, 2, 1 }, step[4] = { 8, 8, 4, 2 };
		int row = 0, pass = 0;
		int y = (ipacked & 0x40) ? 0 : -1;
		for (int n = 0; n < ih; n++)
		{
			int dy;
			if (ipacked & 0x40)
			{
				while (pass < 4 && (y = start[pass] + step[pass] * row) >= ih)
				{
					pass++;
					row = 0;
				}
				dy = y;
				row++;
			}
			else dy = n;
			int cy = iy + dy;
			if (cy < 0 || cy >= h) continue;
			for (int x = 0; x < iw; x++)
			{
				int cx = ix + x;
				if (cx < 0 || cx >= w) continue;
				int c = idx[(size_t)n * iw + x];
				if (c == transparent || c >= pal_n) continue;
				canvas[(size_t)cy * w + cx] = pal[c];
			}
		}

		// a delay of 0 or 1/100 s is shown for 1/10 s, as browsers do
		int ms = delay <= 1 ? 100 : delay * 10;
		count++;
		if (!frame(canvas.data(), ms)) break;

		prev_disposal = disposal;
		px0 = ix;
		py0 = iy;
		pw = iw;
		ph = ih;
		delay = 0;
		disposal = 0;
		transparent = -1;
	}

	return count;
}
