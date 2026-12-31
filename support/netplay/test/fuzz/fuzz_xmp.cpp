// fuzz_xmp: a music module from the server, as bsx_radio.cpp play_module()
// takes it: libxmp tests, loads and plays it, and the tracker's rows are read
// from its patterns and tracks (with the radio's own checks).
#include <cstddef>
#include <cstdint>
#include <vector>
#define LIBXMP_STATIC
#include "../../../../lib/libxmp/include/xmp.h"

extern "C" int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size)
{
	struct xmp_test_info ti;
	xmp_test_module_from_memory(data, (long)size, &ti);
	xmp_context c = xmp_create_context();
	if (!c) return 0;
	if (xmp_load_module_from_memory(c, data, (long)size) == 0)
	{
		if (xmp_start_player(c, 44100, 0) == 0)
		{
			struct xmp_module_info mi;
			xmp_get_module_info(c, &mi);
			const struct xmp_module *m = mi.mod;
			int ch = m->chn < 1 ? 1 : m->chn > 32 ? 32 : m->chn;
			unsigned sink = 0;
			for (int f = 0; f < 64; f++)
			{
				if (xmp_play_frame(c) != 0) break;
				struct xmp_frame_info fi;
				xmp_get_frame_info(c, &fi);
				if (fi.pattern >= 0 && fi.pattern < m->pat && fi.row >= 0 && fi.row < m->xxp[fi.pattern]->rows)
					for (int k = 0; k < ch && k < m->chn; k++)
					{
						int tr = m->xxp[fi.pattern]->index[k];
						if (tr < 0 || tr >= m->trk || fi.row >= m->xxt[tr]->rows) continue;
						const struct xmp_event &e = m->xxt[tr]->event[fi.row];
						sink += e.note + e.ins + e.vol + e.fxt + e.fxp;
					}
				const int16_t *s = (const int16_t *)fi.buffer;
				for (int i = 0; i < fi.buffer_size / 2; i++) sink += (unsigned)s[i];
			}
			(void)sink;
			xmp_end_player(c);
		}
		xmp_release_module(c);
	}
	xmp_free_context(c);
	return 0;
}
