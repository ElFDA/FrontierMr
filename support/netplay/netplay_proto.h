// netplay_proto.h — NES, SNES, Game Boy 2P, arcade and Neo Geo netplay: wire format and mailbox layout (SPEC.md 4, 7, 10, 11, 12, 14)
//
// Pure data handling with no I/O, so it builds and is unit tested on x86.

#ifndef NETPLAY_PROTO_H
#define NETPLAY_PROTO_H

#include <stdint.h>
#include <stddef.h>

namespace netplay {

// ---------------------------------------------------------------------------
// The systems. NES keeps protocol version 1 byte for byte (Mesen speaks it);
// SNES is version 2: a system byte in HELLO and 16-bit input samples. Game Boy
// 2P is version 3: version 2 plus a second ROM, the boot ROMs and the RTC time
// in HELLO (SPEC.md 11.5). Arcade (jtframe cores) is version 4: version 3
// plus the DIP switches (SPEC.md 12.4). Neo Geo speaks version 4 too, with its
// own system byte (SPEC.md 14).

enum System : uint8_t { SYS_NES = 0, SYS_SNES = 1, SYS_GB2P = 2, SYS_ARCADE = 3, SYS_GBA = 4,   // SYS_GBA: wireless adapter, not lockstep (SPEC.md 13)
                        SYS_NEOGEO = 5, SYS_AO486 = 6 };   // SYS_AO486: the network card in a room, not lockstep (SPEC.md 15.4)

// ---------------------------------------------------------------------------
// DDR3 mailbox, shared with rtl/netplay.sv of each core

constexpr uint32_t MB_PHYS       = 0x3C000000;   // NES, Game Boy 2P (SPEC.md 11.3) and arcade (12.3)
constexpr uint32_t MB_PHYS_SNES  = 0x3FC00000;   // SNES (SPEC.md 10.3) and Neo Geo (14.3)
constexpr uint32_t MB_SIZE       = 0x4000;

constexpr uint32_t MB_MAGIC      = 0x0000;
constexpr uint32_t MB_STATUS     = 0x0008;
constexpr uint32_t MB_CTRL       = 0x0010;
constexpr uint32_t MB_LOCAL      = 0x1000;
constexpr uint32_t MB_CRC        = 0x1800;
constexpr uint32_t MB_INPUT      = 0x2000;
constexpr uint32_t MB_RING       = 256;

constexpr uint64_t MAGIC_VALUE   = 0x313030504E53454EULL;   // "NESNP001"
constexpr uint64_t MAGIC_SNES    = 0x3130504E53454E53ULL;   // "SNESNP01"
constexpr uint64_t MAGIC_GB2P    = 0x3130504E50324247ULL;   // "GB2PNP01"
constexpr uint64_t MAGIC_ARCADE  = 0x3130504E44435241ULL;   // "ARCDNP01"
constexpr uint64_t MAGIC_NEOGEO  = 0x3130504E47454F4EULL;   // "NEOGNP01"

inline uint32_t mailbox_phys(System s) { return s == SYS_SNES || s == SYS_NEOGEO ? MB_PHYS_SNES : MB_PHYS; }
inline uint64_t mailbox_magic(System s)
{
	return s == SYS_SNES ? MAGIC_SNES : s == SYS_GB2P ? MAGIC_GB2P : s == SYS_ARCADE ? MAGIC_ARCADE
	     : s == SYS_NEOGEO ? MAGIC_NEOGEO : MAGIC_VALUE;
}

enum FpgaState : uint8_t { FS_IDLE = 0, FS_ARMED = 1, FS_PRIME = 2, FS_RUN = 3, FS_ERROR = 4 };
enum FpgaError : uint8_t { FE_UNDERRUN = 1, FE_CTRL_DROP = 2, FE_RELOAD = 4 };

struct Status
{
	uint32_t frame;
	uint8_t  state;
	uint8_t  error;
	uint16_t stalls;
	bool     ran;      // Neo Geo: the machine has run since the FPGA was loaded (SPEC.md 14.2)
};

inline uint32_t ring_off(uint32_t base, uint32_t frame) { return base + (frame & (MB_RING - 1)) * 8; }

// CTRL is only believed by the FPGA with CTRL_MAGIC in its upper half: DDR3
// is not cleared between cores, and a stray word must never arm netplay.
constexpr uint32_t CTRL_MAGIC    = 0x4C525443;   // "CTRL"

// join: Game Boy 2P only, CTRL[2] = this MiSTer plays gb2 (rumble, SPEC.md 11.3)
// heartbeat: Neo Geo only, CTRL[31:16], changed all the time while enabled: the
// core arms only on a moving one and ends a session when it stands (SPEC.md 14.3)
inline uint64_t ctrl_word(bool enable, bool run, uint8_t session, bool join = false, uint16_t heartbeat = 0)
{
	if (!enable) return 0;
	return (uint64_t)CTRL_MAGIC << 32 | (uint64_t)heartbeat << 16 | (uint64_t)session << 8 | (join ? 4u : 0u) | (run ? 2u : 0u) | 1u;
}

// INPUT[f]: both 32-bit halves carry the frame tag and session, so a torn
// 64-bit store is never mistaken for a valid entry.
//   NES, GB2P: {f[15:0], sess[7:0], joy[7:0]}     SNES, arcade: {f[11:0], sess[7:0], joy[11:0]}
inline bool joy12(System s) { return s == SYS_SNES || s == SYS_ARCADE || s == SYS_NEOGEO; }
inline uint32_t entry_tag(System s, uint32_t frame, uint8_t session)
{
	return joy12(s) ? (frame & 0xFFF) << 20 | (uint32_t)session << 12
	                     : (frame & 0xFFFF) << 16 | (uint32_t)session << 8;
}
inline uint32_t joy_mask(System s) { return joy12(s) ? 0xFFF : 0xFF; }

inline uint64_t input_word(System s, uint32_t frame, uint8_t session, uint16_t p1, uint16_t p2)
{
	uint32_t tag = entry_tag(s, frame, session);
	return (uint64_t)(tag | (p2 & joy_mask(s))) << 32 | (tag | (p1 & joy_mask(s)));
}
inline uint64_t input_word(uint32_t frame, uint8_t session, uint8_t p1, uint8_t p2)
{
	return input_word(SYS_NES, frame, session, p1, p2);
}

// Words that can never decode as valid: tags in the two halves differ.
constexpr uint64_t INVALID_WORD  = 0xFFFF000000000000ULL;

bool decode_local(System s, uint64_t w, uint32_t frame, uint8_t session, uint16_t *joy);
bool decode_local(uint64_t w, uint32_t frame, uint8_t session, uint8_t *joy);   // NES
bool decode_crc(uint64_t w, uint32_t frame, uint32_t *crc);
Status decode_status(uint64_t w);

// ---------------------------------------------------------------------------
// OSD settings that change emulation, packed for the handshake (SPEC.md 8)

struct Settings
{
	uint8_t sys_type;      // status [72:70]
	uint8_t ram_clear;     // status [66:65]
	uint8_t ppu_reset;     // status [64]
	uint8_t extra_spr;     // status [25]
	uint8_t mask_edges;    // status [28:27]
	uint8_t overscan;      // status [68:67]
	uint8_t cheats_off;    // status [20], 1 = off. Not checked: the core forces cheats off while netplay is active,
	                       // and the option is hidden (left at On) when the game has no cheat file
	uint8_t debug_dots;    // status [69], changes the picture
};

uint32_t pack_settings(const Settings &s);

// The Game Boy 2P core's settings that change emulation (SPEC.md 11.5)
struct GbSettings
{
	uint8_t system;        // status [15:14] System: 0 Auto, 1 Gameboy, 2 Gameboy Color, 3 MegaDuck
	uint8_t mapper;        // status [41:39] Mapper: 0 Auto, 1 WisdomTree, 2 Mani161, 3 MBC1, 4 MBC3
	uint8_t extra_spr;     // status [44]
	uint8_t gba_mode;      // status [37] GBC/GBA mode
	uint8_t fast_boot;     // status [42]
	uint8_t audio_mode;    // status [43] Accurate / No Pops
	uint8_t dupe_save;     // status [11] Dupe Save to GB 2
	uint8_t ext1, ext2;    // extension number of game 1 and 2 (index byte bits 7:6: GBC 0, GB 1, BIN 2):
	                       // with System Auto the extension picks GBC or DMG mode
};

uint32_t pack_settings(const GbSettings &s);

// The SNES core's settings that change emulation (SPEC.md 10.4)
struct SnesSettings
{
	uint8_t region;        // status [15:14] Video Region: 0 Auto, 1 NTSC, 2 PAL
	uint8_t header;        // status [3:1] ROM Header
	uint8_t blend_off;     // status [16] Pseudo Transparency (changes the picture)
	uint8_t aclk;          // status [30] Audio Clock
	uint8_t wram;          // status [22:21] Initial WRAM: 0 9966, 1 00FF, 2 55, 3 FF
	uint8_t aram;          // status [45:44] Initial ARAM, same values
	uint8_t gsu_slowrom;   // status [46] SuperFX FastROM, 1 = No
	uint8_t sufami_swap;   // status [31]
};

uint32_t pack_settings(const SnesSettings &s);

// The Neo Geo core's settings that change emulation (SPEC.md 14)
struct NeoSettings
{
	uint8_t sys_type;      // status [1] System Type: 0 Console (AES), 1 Arcade (MVS)
	uint8_t video;         // status [3] Video Mode: 0 NTSC, 1 PAL
	uint8_t bios_orig;     // status [22] BIOS: 0 UniBIOS, 1 Original
	uint8_t dips;          // status [9:7] DIP switches (MVS)
};

uint32_t pack_settings(const NeoSettings &s);

// The other way (the join takes the host's settings): the fields a
// packed value holds; for Game Boy 2P the extensions too (not settable).
void unpack_settings(uint32_t v, Settings *s);
void unpack_settings(uint32_t v, SnesSettings *s);
void unpack_settings(uint32_t v, GbSettings *s);

// settings_takeable: the join can take the host's packed settings (theirs) in
// place of its own (ours): they differ, and only in what the OSD sets (NES and
// SNES: all of it; Game Boy 2P: not the games' extensions). Neo Geo and arcade
// never (the ROM set and the DIP switches go their own ways).
bool settings_takeable(System sys, uint32_t ours, uint32_t theirs);

// Why a session cannot start, or 0 if it can. Same codes go into HELLO_ACK.
enum Reject : uint8_t
{
	REJ_OK = 0,
	REJ_PROTOCOL,      // different protocol version
	REJ_CORE,          // different core build
	REJ_ROM,           // different ROM
	REJ_SAV,           // different battery save
	REJ_SETTINGS,      // different OSD settings
	REJ_RAM_CLEAR,     // RAM Clear must be $00 or $FF
	REJ_CHEATS,        // no longer sent (kept so the values stay the same)
	REJ_SYSTEM,        // Dendy, Vs. System, FDS and NSF are not supported in v1
	REJ_DELAY,         // delay outside 2..15
	REJ_BUSY,          // host already has a peer
	REJ_CHIP,          // SNES: MSU-1, BS-X, a real-time clock or the SPC player
	REJ_OTHER_SYSTEM,  // the peer runs another console
	REJ_NVRAM,         // arcade: a game with NVRAM (SPEC.md 12.4)
	REJ_BIOS,          // Neo Geo: a different BIOS (SPEC.md 14)
};

const char *reject_text(uint8_t r);
// The same, in the words of the system (arcade: a ROM set, not a file)
const char *reject_text(System s, uint8_t r);

// Checks one side can take part at all (independent of the peer).
uint8_t check_local(const Settings &s, uint8_t rom_region, uint8_t delay);
// SNES: rom_ok 0 = supported, 1 = refused chip (REJ_CHIP)
uint8_t check_local(const SnesSettings &s, uint8_t rom_ok, uint8_t delay);
// Game Boy 2P: rom_ok 0 = supported, 1 = MegaDuck (REJ_SYSTEM)
uint8_t check_local(const GbSettings &s, uint8_t rom_ok, uint8_t delay);
// Arcade: rom_ok 0 = supported, 1 = the game has NVRAM (REJ_NVRAM)
uint8_t check_local_arcade(uint8_t rom_ok, uint8_t delay);
// Neo Geo: rom_ok 0 = a cartridge, 1 = a CD (REJ_SYSTEM)
uint8_t check_local_neogeo(uint8_t rom_ok, uint8_t delay);

// rom_region from the iNES header: 0 NTSC, 1 PAL, 2 Dendy/multi, 3 Vs. or not iNES.
uint8_t rom_region_from_header(const uint8_t *hdr, size_t len, const char *ext);

// Recording file for record/replay: the ini's file= if set, otherwise one file
// per game, "netplay/<ROM file name>.npr" (relative to /media/fat).
void recording_path(char *out, size_t cap, const char *file, const char *rom);

// ---------------------------------------------------------------------------
// UDP packets (all little endian)

constexpr uint32_t PKT_MAGIC     = 0x31504E4E;   // "NNP1"
constexpr uint8_t  PROTO_VERSION = 1;            // NES
constexpr uint8_t  PROTO_VERSION_SNES = 2;       // SNES: HELLO carries the system, inputs are u16
constexpr uint8_t  PROTO_VERSION_GB2P = 3;       // Game Boy 2P: version 2 + rom2_md5, boot_md5, rtc_time
constexpr uint8_t  PROTO_VERSION_ARCADE = 4;     // arcade: version 3 + dip
constexpr uint8_t  PROTO_VERSION_MAX = PROTO_VERSION_ARCADE;
inline uint8_t proto_version(System s)
{
	return s == SYS_SNES ? PROTO_VERSION_SNES : s == SYS_GB2P ? PROTO_VERSION_GB2P
	     : s == SYS_ARCADE || s == SYS_NEOGEO ? PROTO_VERSION_ARCADE : PROTO_VERSION;
}
// 16-bit input samples on the wire (all but NES; arcade uses 12 bits)
inline bool wide_input(System s) { return s != SYS_NES; }
constexpr int      MAX_HISTORY   = 16;            // inputs per INPUT packet
constexpr int      MAX_PACKET    = 128;

enum PacketType : uint8_t { P_HELLO = 1, P_HELLO_ACK = 2, P_START = 3, P_INPUT = 4, P_CRC = 5, P_BYE = 6 };

struct Hello
{
	uint8_t  version;
	uint8_t  system;       // version >= 2 only (otherwise SYS_NES)
	uint8_t  core_build[16];
	uint8_t  rom_md5[16];
	uint8_t  sav_md5[16];
	uint8_t  rom2_md5[16]; // version >= 3 only: gb2's ROM (the same as rom_md5 for one game)
	uint8_t  boot_md5[16]; // version >= 3 only: the loaded boot ROMs, zeros for none
	uint32_t rtc_time;     // version >= 3 only: the cart RTC's start time (the host's counts)
	uint64_t dip;          // version >= 4 only: the DIP switches (the host's count)
	uint32_t settings;
	uint8_t  delay;
	uint8_t  accept;       // ACK only
	uint8_t  reason;       // ACK only
};

struct InputRun
{
	uint32_t first_frame;
	uint8_t  count;
	uint16_t joy[MAX_HISTORY];   // u8 on the wire for NES, u16 for the others
};

struct CrcReport
{
	uint32_t frame;
	uint32_t crc;
};

struct Packet
{
	uint8_t type;
	uint8_t session;
	union
	{
		Hello     hello;      // HELLO, HELLO_ACK
		InputRun  input;      // INPUT
		CrcReport crc;        // CRC
		uint8_t   reason;     // BYE
	};
};

// Returns the encoded length, or 0 if the packet does not fit.
// wide: 16-bit input samples (SNES, Game Boy 2P); NES packets are unchanged.
size_t encode(const Packet &p, uint8_t *buf, size_t cap, bool wide = false);

// Returns false for anything malformed; never reads past len.
bool decode(const uint8_t *buf, size_t len, Packet *p, bool wide = false);

} // namespace netplay

#endif
