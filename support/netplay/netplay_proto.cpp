// netplay_proto.cpp — see netplay_proto.h

#include <stdio.h>
#include <string.h>
#include <strings.h>
#include "netplay_proto.h"

namespace netplay {

// ---------------------------------------------------------------------------
// Mailbox

bool decode_local(System s, uint64_t w, uint32_t frame, uint8_t session, uint16_t *joy)
{
	uint32_t hi = (uint32_t)(w >> 32), lo = (uint32_t)w;
	uint32_t tag = entry_tag(s, frame, session), m = joy_mask(s);
	if ((hi & ~m) != tag || (lo & ~m) != tag) return false;
	if ((hi & m) != (lo & m)) return false;
	*joy = (uint16_t)(lo & m);
	return true;
}

bool decode_local(uint64_t w, uint32_t frame, uint8_t session, uint8_t *joy)
{
	uint16_t j;
	if (!decode_local(SYS_NES, w, frame, session, &j)) return false;
	*joy = (uint8_t)j;
	return true;
}

bool decode_crc(uint64_t w, uint32_t frame, uint32_t *crc)
{
	uint32_t hi = (uint32_t)(w >> 32), lo = (uint32_t)w;
	uint32_t tag = frame & 0xFFFF;
	if ((hi >> 16) != tag || (lo >> 16) != tag) return false;
	*crc = (hi & 0xFFFF) << 16 | (lo & 0xFFFF);
	return true;
}

Status decode_status(uint64_t w)
{
	Status s;
	s.frame  = (uint32_t)(w >> 32);
	s.state  = (uint8_t)((w >> 24) & 0x07);
	s.error  = (uint8_t)(w >> 16);
	s.stalls = (uint16_t)w;
	s.ran    = (w >> 27) & 1;
	return s;
}

// ---------------------------------------------------------------------------
// Settings

uint32_t pack_settings(const Settings &s)
{
	return (uint32_t)(s.sys_type & 7)
	     | (uint32_t)(s.ram_clear & 3) << 3
	     | (uint32_t)(s.ppu_reset & 1) << 5
	     | (uint32_t)(s.extra_spr & 1) << 6
	     | (uint32_t)(s.mask_edges & 3) << 7
	     | (uint32_t)(s.overscan & 3) << 9
	     | (uint32_t)(s.debug_dots & 1) << 12;
}

uint32_t pack_settings(const GbSettings &s)
{
	return (uint32_t)(s.system & 3)
	     | (uint32_t)(s.mapper & 7) << 2
	     | (uint32_t)(s.extra_spr & 1) << 5
	     | (uint32_t)(s.gba_mode & 1) << 6
	     | (uint32_t)(s.fast_boot & 1) << 7
	     | (uint32_t)(s.audio_mode & 1) << 8
	     | (uint32_t)(s.dupe_save & 1) << 9
	     | (uint32_t)(s.ext1 & 3) << 10
	     | (uint32_t)(s.ext2 & 3) << 12;
}

uint32_t pack_settings(const SnesSettings &s)
{
	return (uint32_t)(s.region & 3)
	     | (uint32_t)(s.header & 7) << 2
	     | (uint32_t)(s.blend_off & 1) << 5
	     | (uint32_t)(s.aclk & 1) << 6
	     | (uint32_t)(s.wram & 3) << 7
	     | (uint32_t)(s.aram & 3) << 9
	     | (uint32_t)(s.gsu_slowrom & 1) << 11
	     | (uint32_t)(s.sufami_swap & 1) << 12;
}

uint32_t pack_settings(const NeoSettings &s)
{
	return (uint32_t)(s.sys_type & 1)
	     | (uint32_t)(s.video & 1) << 1
	     | (uint32_t)(s.bios_orig & 1) << 2
	     | (uint32_t)(s.dips & 7) << 3;
}

void unpack_settings(uint32_t v, Settings *s)
{
	*s = Settings();
	s->sys_type   = v & 7;
	s->ram_clear  = (v >> 3) & 3;
	s->ppu_reset  = (v >> 5) & 1;
	s->extra_spr  = (v >> 6) & 1;
	s->mask_edges = (v >> 7) & 3;
	s->overscan   = (v >> 9) & 3;
	s->debug_dots = (v >> 12) & 1;
}

void unpack_settings(uint32_t v, SnesSettings *s)
{
	*s = SnesSettings();
	s->region      = v & 3;
	s->header      = (v >> 2) & 7;
	s->blend_off   = (v >> 5) & 1;
	s->aclk        = (v >> 6) & 1;
	s->wram        = (v >> 7) & 3;
	s->aram        = (v >> 9) & 3;
	s->gsu_slowrom = (v >> 11) & 1;
	s->sufami_swap = (v >> 12) & 1;
}

void unpack_settings(uint32_t v, GbSettings *s)
{
	*s = GbSettings();
	s->system     = v & 3;
	s->mapper     = (v >> 2) & 7;
	s->extra_spr  = (v >> 5) & 1;
	s->gba_mode   = (v >> 6) & 1;
	s->fast_boot  = (v >> 7) & 1;
	s->audio_mode = (v >> 8) & 1;
	s->dupe_save  = (v >> 9) & 1;
	s->ext1       = (v >> 10) & 3;
	s->ext2       = (v >> 12) & 3;
}

bool settings_takeable(System sys, uint32_t ours, uint32_t theirs)
{
	uint32_t d = ours ^ theirs;
	switch (sys)
	{
	case SYS_NES:  return d && !(d & ~0x1FFFu);   // (13 bits, pack_settings(Settings))
	case SYS_SNES: return d && !(d & ~0x1FFFu);
	case SYS_GB2P: return d && !(d & ~0x3FFu);    // bits 10-13: the games' extensions
	default:       return false;
	}
}

const char *reject_text(uint8_t r)
{
	switch (r)
	{
	case REJ_OK:        return "OK";
	case REJ_PROTOCOL:  return "Different netplay version";
	case REJ_CORE:      return "Different core build";
	case REJ_ROM:       return "Different ROM file";
	case REJ_SAV:       return "Different save (.sav) file";
	case REJ_SETTINGS:  return "Different core settings";
	case REJ_RAM_CLEAR: return "Set RAM Clear to $00 or $FF";
	case REJ_CHEATS:    return "Turn cheats off";
	case REJ_SYSTEM:    return "This system type is not supported";
	case REJ_DELAY:     return "Delay must be 2-15";
	case REJ_BUSY:      return "Host is busy";
	case REJ_CHIP:      return "Game chip not supported in netplay";
	case REJ_OTHER_SYSTEM: return "The other player runs another console";
	case REJ_NVRAM:     return "Games with NVRAM are not supported yet";
	case REJ_BIOS:      return "Different BIOS files";
	default:          return "Rejected";
	}
}

const char *reject_text(System s, uint8_t r)
{
	if (s == SYS_ARCADE && r == REJ_ROM)  return "Different ROM set (MRA or zip)";
	if (s == SYS_ARCADE && r == REJ_CORE) return "Different core version (update both)";
	if (s == SYS_NEOGEO && r == REJ_ROM)  return "Different ROM set";
	if (s == SYS_NEOGEO && r == REJ_CORE) return "Different core version (update both)";
	if (s == SYS_NEOGEO && r == REJ_SYSTEM) return "Neo Geo CD is not supported";
	if (s == SYS_NEOGEO && r == REJ_SETTINGS) return "Different System Type, Video Mode, BIOS or DIP setting";
	return reject_text(r);
}

uint8_t check_local(const Settings &s, uint8_t rom_region, uint8_t delay)
{
	if (delay < 2 || delay > 15) return REJ_DELAY;
	if (s.ram_clear != 1 && s.ram_clear != 2) return REJ_RAM_CLEAR;
	// System Type: 0 Auto, 1 NTSC, 2 PAL, 3 Dendy, 4 Vs.
	if (s.sys_type == 3 || s.sys_type >= 4) return REJ_SYSTEM;
	if (s.sys_type == 0 && rom_region >= 2) return REJ_SYSTEM;
	return REJ_OK;
}

uint8_t check_local(const SnesSettings &, uint8_t rom_ok, uint8_t delay)
{
	if (delay < 2 || delay > 15) return REJ_DELAY;
	// Initial WRAM / ARAM (9966, 00FF, 55, FF): every pattern is a fixed function
	// of the address, so any of them is fine; both sides must match (settings).
	if (rom_ok) return REJ_CHIP;
	return REJ_OK;
}

uint8_t check_local(const GbSettings &s, uint8_t rom_ok, uint8_t delay)
{
	if (delay < 2 || delay > 15) return REJ_DELAY;
	if (s.system == 3 || rom_ok) return REJ_SYSTEM;     // MegaDuck (SPEC.md 11, out of scope)
	return REJ_OK;
}

uint8_t check_local_arcade(uint8_t rom_ok, uint8_t delay)
{
	if (delay < 2 || delay > 15) return REJ_DELAY;
	if (rom_ok) return REJ_NVRAM;
	return REJ_OK;
}

uint8_t check_local_neogeo(uint8_t rom_ok, uint8_t delay)
{
	if (delay < 2 || delay > 15) return REJ_DELAY;
	if (rom_ok) return REJ_SYSTEM;
	return REJ_OK;
}

uint8_t rom_region_from_header(const uint8_t *hdr, size_t len, const char *ext)
{
	if (ext && (!strcasecmp(ext, "fds") || !strcasecmp(ext, "nsf"))) return 3;
	if (len < 16 || memcmp(hdr, "NES\x1A", 4)) return 3;

	bool nes2 = (hdr[7] & 0x0C) == 0x08;
	uint8_t console = hdr[7] & 0x03;            // 1 = Vs. System, 2 = PlayChoice
	if (console == 1) return 3;
	if (!nes2) return 0;                        // iNES 1.0: core assumes NTSC
	switch (hdr[12] & 0x03)
	{
	case 0:  return 0;                          // NTSC
	case 1:  return 1;                          // PAL
	case 2:  return 0;                          // multi-region: the core's Auto runs it as NTSC (NES.sv)
	default: return 2;                          // Dendy
	}
}

void recording_path(char *out, size_t cap, const char *file, const char *rom)
{
	if (file && *file) { snprintf(out, cap, "%s", file); return; }
	const char *base = rom ? strrchr(rom, '/') : nullptr;
	base = base ? base + 1 : (rom ? rom : "");
	const char *dot = strrchr(base, '.');
	int len = dot && dot != base ? (int)(dot - base) : (int)strlen(base);
	if (!len) { snprintf(out, cap, "netplay/rec.npr"); return; }
	snprintf(out, cap, "netplay/%.*s.npr", len, base);
}

// ---------------------------------------------------------------------------
// Packets

namespace {

struct Writer
{
	uint8_t *p; size_t cap, n; bool ok;
	void u8(uint8_t v)   { if (n + 1 > cap) { ok = false; return; } p[n++] = v; }
	void u16(uint16_t v) { u8((uint8_t)v); u8((uint8_t)(v >> 8)); }
	void u32(uint32_t v) { u16((uint16_t)v); u16((uint16_t)(v >> 16)); }
	void u64(uint64_t v) { u32((uint32_t)v); u32((uint32_t)(v >> 32)); }
	void raw(const uint8_t *s, size_t l) { for (size_t i = 0; i < l; i++) u8(s[i]); }
};

struct Reader
{
	const uint8_t *p; size_t len, n; bool ok;
	uint8_t u8()   { if (n + 1 > len) { ok = false; return 0; } return p[n++]; }
	uint16_t u16() { uint16_t a = u8(); return (uint16_t)(a | u8() << 8); }
	uint32_t u32() { uint32_t a = u16(); return a | (uint32_t)u16() << 16; }
	uint64_t u64() { uint64_t a = u32(); return a | (uint64_t)u32() << 32; }
	void raw(uint8_t *d, size_t l) { for (size_t i = 0; i < l; i++) d[i] = u8(); }
};

} // namespace

size_t encode(const Packet &p, uint8_t *buf, size_t cap, bool wide)
{
	Writer w{buf, cap, 0, true};
	w.u32(PKT_MAGIC);
	w.u8(p.type);
	w.u8(p.session);

	switch (p.type)
	{
	case P_HELLO:
	case P_HELLO_ACK:
		w.u8(p.hello.version);
		if (p.hello.version >= 2) w.u8(p.hello.system);
		w.raw(p.hello.core_build, 16);
		w.raw(p.hello.rom_md5, 16);
		w.raw(p.hello.sav_md5, 16);
		if (p.hello.version >= 3)
		{
			w.raw(p.hello.rom2_md5, 16);
			w.raw(p.hello.boot_md5, 16);
			w.u32(p.hello.rtc_time);
			if (p.hello.version >= 4) w.u64(p.hello.dip);
		}
		w.u32(p.hello.settings);
		w.u8(p.hello.delay);
		if (p.type == P_HELLO_ACK)
		{
			w.u8(p.hello.accept);
			w.u8(p.hello.reason);
		}
		break;

	case P_START:
		break;

	case P_INPUT:
		if (p.input.count == 0 || p.input.count > MAX_HISTORY) return 0;
		w.u32(p.input.first_frame);
		w.u8(p.input.count);
		for (int i = 0; i < p.input.count; i++)
		{
			if (wide) w.u16(p.input.joy[i]);
			else w.u8((uint8_t)p.input.joy[i]);
		}
		break;

	case P_CRC:
		w.u32(p.crc.frame);
		w.u32(p.crc.crc);
		break;

	case P_BYE:
		w.u8(p.reason);
		break;

	default:
		return 0;
	}

	return w.ok ? w.n : 0;
}

bool decode(const uint8_t *buf, size_t len, Packet *p, bool wide)
{
	Reader r{buf, len, 0, true};
	memset(p, 0, sizeof(*p));
	if (r.u32() != PKT_MAGIC || !r.ok) return false;
	p->type = r.u8();
	p->session = r.u8();

	switch (p->type)
	{
	case P_HELLO:
	case P_HELLO_ACK:
		p->hello.version = r.u8();
		p->hello.system = p->hello.version >= 2 ? r.u8() : (uint8_t)SYS_NES;
		r.raw(p->hello.core_build, 16);
		r.raw(p->hello.rom_md5, 16);
		r.raw(p->hello.sav_md5, 16);
		if (p->hello.version >= 3)
		{
			r.raw(p->hello.rom2_md5, 16);
			r.raw(p->hello.boot_md5, 16);
			p->hello.rtc_time = r.u32();
			if (p->hello.version >= 4) p->hello.dip = r.u64();
		}
		p->hello.settings = r.u32();
		p->hello.delay = r.u8();
		if (p->type == P_HELLO_ACK)
		{
			p->hello.accept = r.u8();
			p->hello.reason = r.u8();
		}
		break;

	case P_START:
		break;

	case P_INPUT:
		p->input.first_frame = r.u32();
		p->input.count = r.u8();
		if (!r.ok || p->input.count == 0 || p->input.count > MAX_HISTORY) return false;
		for (int i = 0; i < p->input.count; i++) p->input.joy[i] = wide ? r.u16() : r.u8();
		break;

	case P_CRC:
		p->crc.frame = r.u32();
		p->crc.crc = r.u32();
		break;

	case P_BYE:
		p->reason = r.u8();
		break;

	default:
		return false;
	}

	// trailing bytes mean a different layout: reject rather than guess
	return r.ok && r.n == len;
}

} // namespace netplay
