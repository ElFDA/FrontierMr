// fake_fpga.h — rtl/netplay.sv modelled at the DDR3 mailbox level (test only)

#ifndef FAKE_FPGA_H
#define FAKE_FPGA_H

#include <stdint.h>
#include <vector>
#include <utility>
#include <functional>
#include "../netplay_proto.h"
#include "../netplay_session.h"

namespace netplay {

// FakeFpga: rtl/netplay.sv at the mailbox level, plus a "game" whose state
// folds in every input it is given.

struct FakeFpga
{
	uint8_t own[MB_SIZE] = {};
	uint8_t *mem = own;
	Mailbox mb { own };

	int      id;
	System   sys = SYS_NES;
	uint32_t frame_ms = 16;
	uint8_t  state = FS_IDLE, error = 0, sess = 0;
	bool     join = false;                  // Game Boy 2P: CTRL[2] latched when armed
	uint32_t frame = 0;
	uint16_t stalls = 0;
	bool     have0 = false, have1 = false;
	uint16_t a1 = 0, a2 = 0, b1 = 0, b2 = 0, cur1 = 0, cur2 = 0;
	uint64_t next_tick = 0;
	uint32_t game = 0x12345678;
	int      corrupt_crc_at = -1;
	bool     stalled = false;
	std::vector<std::pair<uint16_t, uint16_t>> seen; // inputs per frame
	std::vector<uint16_t> posted;                    // LOCAL[] per frame
	std::function<uint16_t(uint64_t)> pad;

	// Neo Geo (rtl/netplay/neogeo_netplay.sv, SPEC.md 14.3): arms only on a
	// heartbeat that moves, ends on one that stands for 350 ms, takes the
	// session from CTRL while armed, and says when the machine has run
	bool     loaded = false;                // a ROM set is in: the machine runs unless held
	bool     ran = false;
	bool     hb_seen = false;
	uint16_t hb_last = 0;
	uint64_t hb_t = 0;

	explicit FakeFpga(int i, System s = SYS_NES) : id(i), sys(s)
	{
		mb.wr(MB_MAGIC, mailbox_magic(sys));
		uint16_t m = (uint16_t)joy_mask(sys);
		pad = [i, m](uint64_t now) { return (uint16_t)(((now / (37 + 11 * i)) * (i ? 0x5B5 : 0x3D3)) & m); };
	}

	void status() { mb.wr(MB_STATUS, (uint64_t)frame << 32 | (uint64_t)(ran ? 1 : 0) << 27 | (uint64_t)state << 24 | (uint64_t)error << 16 | stalls); }

	bool fetch(uint32_t f, uint16_t *p1, uint16_t *p2)
	{
		uint64_t w = mb.rd(ring_off(MB_INPUT, f));
		uint32_t hi = (uint32_t)(w >> 32), lo = (uint32_t)w;
		uint32_t tag = entry_tag(sys, f, sess), m = joy_mask(sys);
		if ((hi & ~m) != tag || (lo & ~m) != tag) return false;
		*p1 = (uint16_t)(lo & m); *p2 = (uint16_t)(hi & m);
		return true;
	}

	void post_local(uint32_t f, uint16_t j)
	{
		if (posted.size() == f) posted.push_back(j);
		uint32_t half = entry_tag(sys, f, sess) | (j & joy_mask(sys));
		mb.wr(ring_off(MB_LOCAL, f), (uint64_t)half << 32 | half);
	}

	void post_crc(uint32_t f, uint32_t c)
	{
		uint64_t w = (uint64_t)((f & 0xFFFF) << 16 | (c >> 16)) << 32 | ((f & 0xFFFF) << 16 | (c & 0xFFFF));
		mb.wr(ring_off(MB_CRC, f), w);
	}

	void apply(uint16_t p1, uint16_t p2)
	{
		cur1 = p1; cur2 = p2;
		game = game * 31 + (uint32_t)(p1 | p2 << 16) + 1;
		seen.push_back({p1, p2});
	}

	void step(uint64_t now)
	{
		uint64_t ctrl = mb.rd(MB_CTRL);
		bool ok = (uint32_t)(ctrl >> 32) == CTRL_MAGIC;   // as rtl/netplay.sv
		bool en = ok && (ctrl & 1), run = ok && (ctrl & 2);
		if (sys == SYS_NEOGEO)
		{
			uint16_t hb = (uint16_t)(ctrl >> 16);
			bool moved = ok && hb_seen && hb != hb_last;
			hb_seen = ok;
			hb_last = hb;
			if (moved) hb_t = now;
			if (state == FS_IDLE && !moved) en = false;          // a CTRL word nobody changes is left over
			if (state != FS_IDLE && now - hb_t > 350) en = false; // the heartbeat stopped
			if (state == FS_ARMED && en) sess = (uint8_t)(ctrl >> 8);
			if (loaded && (state == FS_IDLE || state == FS_RUN) && !ran) { ran = true; status(); }   // the machine runs
		}

		switch (state)
		{
		case FS_IDLE:
			if (en) { state = FS_ARMED; sess = (uint8_t)(ctrl >> 8); join = (ctrl >> 2) & 1; frame = 0; error = 0; stalls = 0; have0 = have1 = false; hb_t = now; status(); }
			break;
		case FS_ARMED:
			if (!en) { state = FS_IDLE; status(); }
			else if (run) { state = FS_PRIME; status(); }
			break;
		case FS_PRIME:
			if (!en) { state = FS_IDLE; status(); break; }
			if (!have0) have0 = fetch(0, &a1, &a2);
			if (have0 && !have1) have1 = fetch(1, &b1, &b2);
			if (have0 && have1)
			{
				state = FS_RUN; frame = 0;
				apply(a1, a2);
				a1 = b1; a2 = b2; have1 = false;
				post_local(0, pad(now));
				next_tick = now + frame_ms;
				status();
			}
			break;
		case FS_RUN:
			if (!en) { state = FS_IDLE; error |= FE_CTRL_DROP; status(); break; }
			if (!have0) have0 = fetch(frame + 1, &a1, &a2);
			else if (!have1) have1 = fetch(frame + 2, &b1, &b2);
			if (now >= next_tick)
			{
				if (!have0)
				{
					// NES: the core pauses in vblank and resumes a whole frame later.
					// SNES: the core freezes at the tick until the input is there;
					// modelled the same way here (only the time lost differs).
					if (!stalled) { stalls++; stalled = true; }
					next_tick = now + frame_ms;
					break;
				}
				stalled = false;
				uint32_t c = game ^ (corrupt_crc_at == (int)frame ? 1u : 0u);
				post_crc(frame, c);
				frame++;
				apply(a1, a2);
				have0 = have1; a1 = b1; a2 = b2; have1 = false;
				post_local(frame, pad(now));
				next_tick += frame_ms;
				status();
			}
			break;
		default:
			if (!en) { state = FS_IDLE; status(); }
			break;
		}
	}
};

} // namespace netplay

#endif
