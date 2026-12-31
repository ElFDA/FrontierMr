// udp_harness.cpp — runs the real support/netplay/netplay.cpp (thread, UDP,
// ini parsing, ROM reload handshake) on x86 against a FakeFpga, with the few
// MiSTer functions it calls stubbed out. One process per player:
//
//   udp_harness <host|join> <workdir> <frames>
//
// Prints "RESULT frames=<n> digest=<hash of every input seen>" on success.
// run_udp_test.sh starts a host and a join and compares the digests.

#include <mutex>
#include <map>
#include <deque>
#include <thread>
#include <atomic>
#include <stdio.h>
#include <dirent.h>
#include <sys/stat.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <string>
#include <vector>

#include "../netplay.h"
#include "../rfu.h"
#include "../../../file_io.h"
#include "../../../spi.h"
#include "../../../user_io.h"
#include "../../arcade/mra_loader.h"
#include "fake_fpga.h"
#include "fake_bsx_bios.h"
#include "../../snes/bsx_save.h"

using namespace netplay;

static FakeFpga   *fpga;
static std::string workdir;
static int         reloads = 0;
// NP_SYSTEM=snes: the SNES core (SPEC.md 10); NP_SYSTEM=gb2p: Game Boy 2P (SPEC.md 11);
// NP_SYSTEM=arcade: a jtframe arcade core loaded from an MRA (SPEC.md 12); else NES
static bool        snes = false, gb2p = false, arcade = false, gba = false, neogeo = false, ao486 = false;
static uint64_t    gba_mb[0x1000 / 8];      // GBA: the wireless adapter's mailbox (gba_rfu.sv's side is faked below)
static sw_struct   sw;                      // arcade: the DIP switches as mra_loader keeps them
static std::string dip_sends;               // arcade: what went to the core, in order
// NP_TWO=1 (gb2p): two games, game.gb into both Game Boys, then game2.gb into gb2
static bool        two = false;
static uint32_t    status6 = 0;             // GB2P "Rom for second GB"
static std::string loads;                   // what the reloads sent, in order
static uint32_t    timestamp = 0;           // last UIO_TIMESTAMP
static int         spi_cmd = -1, spi_words = 0;

// --- stubs for the MiSTer functions netplay.cpp uses ------------------------

// arcade: the MRA's set name, and with orig the core's own name (as Main has them)
char *user_io_get_core_name(int orig) { static char n[] = "NES", sn[] = "SNES", g[] = "GAMEBOY2P", a[] = "bublboblr", ao[] = "JTBUBL", ga[] = "GBA", ng[] = "NEOGEO", pc[] = "AO486"; return ao486 ? pc : neogeo ? ng : gba ? ga : arcade ? (orig ? ao : a) : gb2p ? g : snes ? sn : n; }
char *user_io_get_core_path(const char *, int) { static char p[] = "games/NES", sp[] = "games/SNES", g[] = "games/GAMEBOY2P", ga[] = "games/GBA"; return gba ? ga : gb2p ? g : snes ? sp : p; }
char is_arcade() { return arcade; }
static bool menu_mode = false;              // NP_MENU: the join starts in the main menu
char is_menu() { return menu_mode; }
char is_x86() { return ao486; }
// ao486's network card: the window has its own test (test_ne2000); here the
// card is two queues, the frames it sends and the frames it got (SPEC.md 15.4)
static std::mutex card_mtx;
static std::deque<std::vector<uint8_t>> card_out, card_in;
static bool card_room = false;
void ne2000_start() {}
void ne2000_stop() {}
void ne2000_poll() {}
void ne2000_room(bool on) { card_room = on; printf("[harness] card %s the room\n", on ? "in" : "out of"); }
bool ne2000_room_take(uint8_t *buf, size_t cap, size_t *len)
{
	std::lock_guard<std::mutex> g(card_mtx);
	if (card_out.empty()) return false;
	*len = card_out.front().size() < cap ? card_out.front().size() : cap;
	memcpy(buf, card_out.front().data(), *len);
	card_out.pop_front();
	return true;
}
void ne2000_room_give(const uint8_t *f, size_t n) { std::lock_guard<std::mutex> g(card_mtx); card_in.push_back(std::vector<uint8_t>(f, f + n)); }

sw_struct *arcade_sw() { return &sw; }
void arcade_sw_send()
{
	char b[24];
	snprintf(b, sizeof(b), "%s%llx", dip_sends.empty() ? "" : ",", (unsigned long long)sw.dip_cur);
	dip_sends += b;
	netplay_note_dip();                     // as the real one
}

// The RAM folder for server games is a plain folder here (no root needed).
extern "C" int mount(const char *, const char *, const char *, unsigned long, const void *) { return 0; }
extern "C" int umount2(const char *, int) { return 0; }

static bool plain = false;   // NP_PLAIN: the upstream NES/SNES/GB2P core (same name, no OSD option "Netplay")

char *user_io_get_confstr(int index)
{
	static char a[] = "NES", sa[] = "SNES", ga[] = "GAMEBOY2P", b[] = "V,v261030";
	// NP_CORE_VERSION: a hand test against a real MiSTer needs its core's
	// version ("V,v" + BUILD_DATE), or the host refuses it as another build
	static bool ver_set = false;
	if (!ver_set && getenv("NP_CORE_VERSION")) snprintf(b, sizeof(b), "V,v%.6s", getenv("NP_CORE_VERSION"));
	ver_set = true;
	static char aa[] = "JTBUBL", an[] = "O[127:126],Netplay,netplay.ini,Off,Host,Join";
	// as jtframe sends it: "JTBUBL;;DIP;...;O[127:126],Netplay,...;R0,Reset;V,v..."
	// (an empty item after the name, which user_io_get_confstr() returns as NULL)
	static char ad[] = "DIP", ar[] = "R0,Reset";
	if (arcade) return index == 0 ? aa : index == 1 ? nullptr : index == 2 ? ad : index == 3 ? an : index == 4 ? ar : index == 5 ? b : nullptr;
	// GBA as GBA.sv's CONF_STR: the Link Port and Netplay options (SPEC.md 13)
	static char gn[] = "GBA", gl[] = "P2O[44],Link Port,Off,Wireless Adapter", gnp[] = "P2O[46:45],Netplay,netplay.ini,Off,Host,Join";
	if (gba) return index == 0 ? gn : index == 1 ? gl : index == 2 ? gnp : index == 3 ? b : nullptr;
	// Neo Geo as neogeo.sv's CONF_STR (SPEC.md 14.2)
	static char nn[] = "NEOGEO", nl[] = "FS1,*,Load ROM set", nnp[] = "oDE,Netplay,netplay.ini,Off,Host,Join";
	if (neogeo) return index == 0 ? nn : index == 1 ? nl : index == 2 ? nnp : index == 3 ? b : nullptr;
	// ao486 as ao486.sv's CONF_STR with the network card (SPEC.md 15)
	static char pn[] = "AO486", pnet[] = "P2O[66],Network,Off,On", pnp[] = "P2O[70:69],Netplay,netplay.ini,Off,Host,Join";
	if (ao486) return index == 0 ? pn : index == 1 ? pnet : index == 2 ? pnp : index == 3 ? b : nullptr;
	// NES, SNES, Game Boy 2P: the netplay cores' option "Netplay"; NP_PLAIN: the
	// upstream core of the same name, without it
	static char no[] = "O[89:88],Netplay,netplay.ini,Off,Host,Join", so[] = "O[59:58],Netplay,netplay.ini,Off,Host,Join";
	static char go[] = "O[47:46],Netplay,netplay.ini,Off,Host,Join";
	if (plain) return index == 0 ? (gb2p ? ga : snes ? sa : a) : index == 1 ? b : nullptr;
	return index == 0 ? (gb2p ? ga : snes ? sa : a) : index == 1 ? (gb2p ? go : snes ? so : no) : index == 2 ? b : nullptr;
}

static uint32_t osd_netplay = 0;            // NES [89:88], SNES [59:58], GB2P [47:46], arcade [127:126]: 0 = netplay.ini, 2 Host, 3 Join

static bool osd_visible = false;            // NP_OSD_STEPS: the OSD is open while the option changes
static uint32_t ao486_net = 1;              // ao486 OSD Network [66]; NP_AO486_NET_OFF=1: Off at the start
// NP_JOIN_STATUS="[72:70]=1,...": the join's OSD has these settings (the
// host the defaults below); netplay may set the settings to the host's
// which lands here too
static std::map<std::string, uint32_t> status_ovr;
static unsigned status_sets = 0;

static bool setting_opt(const char *opt)
{
	static const char *nes[] = { "[72:70]", "[66:65]", "[64]", "[25]", "[28:27]", "[68:67]", "[69]" };
	static const char *sn[] = { "[15:14]", "[3:1]", "[16]", "[30]", "[22:21]", "[45:44]", "[46]", "[31]" };
	static const char *gb[] = { "[15:14]", "[41:39]", "[44]", "[37]", "[42]", "[43]", "[11]" };
	const char **l = gb2p ? gb : snes ? sn : nes;
	size_t n = gb2p ? 7 : snes ? 8 : 7;
	for (size_t i = 0; i < n; i++) if (!strcmp(opt, l[i])) return true;
	return false;
}

char user_io_osd_is_visible() { return osd_visible; }
uint32_t user_io_status_get(const char *opt, int)
{
	auto ov = status_ovr.find(opt);
	if (ov != status_ovr.end()) return ov->second;
	if (ao486) return !strcmp(opt, "[70:69]") ? osd_netplay : !strcmp(opt, "[66]") ? ao486_net : 0;
	if (!strcmp(opt, gba || neogeo ? "[46:45]" : arcade ? "[127:126]" : gb2p ? "[47:46]" : snes ? "[59:58]" : "[89:88]")) return osd_netplay;
	if (arcade || neogeo) return 0;   // Neo Geo: AES, NTSC, UniBIOS, DIPs off
	if (gb2p) return !strcmp(opt, "[6]") ? status6 : 0;
	// WRAM/ARAM 00FF; NP_SNES_RAM: another value (a hand test against a real MiSTer's OSD)
	if (snes && (!strcmp(opt, "[22:21]") || !strcmp(opt, "[45:44]"))) return getenv("NP_SNES_RAM") ? atoi(getenv("NP_SNES_RAM")) & 3 : 1;
	if (!strcmp(opt, "[66:65]")) return 1;   // RAM Clear $00
	if (!strcmp(opt, "[20]")) return 1;      // cheats off
	return 0;
}

void user_io_status_set(const char *opt, uint32_t value, int)
{
	// the OSD's Netplay option: a pick from the menu or the town sets Host or Join
	if (!strcmp(opt, ao486 ? "[70:69]" : gba || neogeo ? "[46:45]" : arcade ? "[127:126]" : gb2p ? "[47:46]" : snes ? "[59:58]" : "[89:88]"))
	{
		osd_netplay = value;
		printf("[harness] OSD Netplay = %u\n", value);
	}
	else if (!arcade && !gba && !neogeo && !ao486 && setting_opt(opt))
	{
		// NP_JOIN_STUCK: the OSD keeps its value (the host must refuse again)
		if (!getenv("NP_JOIN_STUCK")) status_ovr[opt] = value;
		status_sets++;
		printf("[harness] status_set %s=%u%s\n", opt, value, getenv("NP_JOIN_STUCK") ? " (stuck)" : "");
	}
	else if (gb2p && !strcmp(opt, "[6]")) status6 = value;
	else if (ao486 && !strcmp(opt, "[66]") && value == 1 && !ao486_net) { ao486_net = 1; printf("[harness] ao486 Network turned On by netplay\n"); }
	else { printf("[harness] unexpected status_set %s\n", opt); reloads += 100; }
}

// SPI: only UIO_TIMESTAMP with two words is expected (GB2P, before the reload)
uint16_t spi_uio_cmd_cont(uint16_t cmd) { spi_cmd = cmd; spi_words = 0; timestamp = 0; return 0; }
uint16_t fpga_spi(uint16_t w) { if (spi_cmd == UIO_TIMESTAMP && spi_words < 2) timestamp |= (uint32_t)w << (16 * spi_words); spi_words++; return 0; }
void DisableIO()
{
	// the score watch's commands (score.cpp: SCORE_SET 0x52, SCORE_GET 0x53) are fine
	if (spi_cmd == 0x52 || spi_cmd == 0x53) return;
	if (spi_cmd != UIO_TIMESTAMP || spi_words != 2) { printf("[harness] unexpected SPI command %d (%d words)\n", spi_cmd, spi_words); reloads += 100; }
	else printf("[harness] timestamp %u\n", timestamp);
	spi_cmd = -1;
}

// NP_MATCHMAKER: the first load after the menu's pick is the player's (its
// Main loads the game or the room's file), not a session's reload
static bool go_load_expected = false;

int user_io_file_tx(const char *name, unsigned char index, char opensave, char, char, uint32_t)
{
	if (go_load_expected)
	{
		go_load_expected = false;
		printf("[harness] the pick loads %s index %u opensave %d\n", name, index, opensave);
		if (!opensave) { printf("[harness] the pick loads without its save\n"); reloads += 100; }
		netplay_note_file(name, index, opensave);
		return 1;
	}
	reloads++;
	printf("[harness] reload %s index %u opensave %d\n", name, index, opensave);
	const char *b = strrchr(name, '/');
	if (gb2p) loads += std::string(loads.empty() ? "" : ",") + (b ? b + 1 : name) + ":" + std::to_string(status6) + ":" + std::to_string(opensave);
	if (gb2p && !timestamp) { printf("[harness] reload before the timestamp\n"); reloads += 100; }
	// GB2P with two games: the first load (game 1, both Game Boys) mounts no .sav
	bool sav_expected = !(gb2p && two && status6 == 0);
	if (!opensave && sav_expected) { printf("[harness] reload without opensave: .sav would not load\n"); reloads += 100; }
	netplay_note_file(name, index, opensave);   // like the real one: must be ignored
	return 1;
}

const char *getFullPath(const char *name)
{
	static char buf[1024];
	if (name[0] == '/') return name;           // as the real one: absolute paths stay
	snprintf(buf, sizeof(buf), "%s/%s", workdir.c_str(), name);
	return buf;
}

// the SD card's root (the town starts a server game from _Netplay)
const char *getRootDir() { return workdir.c_str(); }

// as file_io.cpp: saves/<core>/<the game's name>.sav (a BS-X game's save gets the name, SPEC 16.7)
void FileGenerateSavePath(const char *name, char *out_name, int ext_replace)
{
	const char *p = strrchr(name, '/');
	std::string f = p ? p + 1 : name;
	size_t dot = f.rfind('.');
	if (ext_replace && dot != std::string::npos) f.resize(dot);
	std::string dir = workdir + "/saves/" + (snes ? "SNES" : gb2p ? "GAMEBOY2P" : gba ? "GBA" : "NES");
	mkdir((workdir + "/saves").c_str(), 0755);
	mkdir(dir.c_str(), 0755);
	snprintf(out_name, 1024, "%s/%s.sav", dir.c_str(), f.c_str());
}

static std::string osd_log;                 // every OSD message, for the checks
void Info(const char *message, int, int, int, int) { printf("[osd] %s\n", message); fflush(stdout); osd_log += message; osd_log += "\n"; }
static bool log_has(const char *text) { return osd_log.find(text) != std::string::npos; }

void *shmem_map(uint32_t phys, uint32_t)
{
	if (gba) return phys == 0x3C000000 ? (void *)gba_mb : nullptr;
	if (phys != mailbox_phys(neogeo ? SYS_NEOGEO : arcade ? SYS_ARCADE : gb2p ? SYS_GB2P : snes ? SYS_SNES : SYS_NES)) { printf("[harness] wrong mailbox address %08x\n", phys); return nullptr; }
	return fpga->own;
}

// file_io and the SNES header, as far as netplay.cpp uses them
fileTYPE::fileTYPE() {}
fileTYPE::~fileTYPE() {}
int FileExists(const char *name, int) { struct stat st; return !stat(getFullPath(name), &st); }
int FileOpen(fileTYPE *, const char *name, char) { struct stat st; return !stat(getFullPath(name), &st); }
int FileClose(fileTYPE *) { return 1; }
uint8_t *snes_get_header(fileTYPE *) { static uint8_t hdr[512]; return hdr; }   // LoROM, no chip
int shmem_unmap(void *, uint32_t) { return 1; }

// -----------------------------------------------------------------------------

static uint64_t now_ms()
{
	timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (uint64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

static void make_rom(const char *path, int salt = 0)   // same bytes on both sides
{
	FILE *f = fopen(path, "wb");
	uint8_t hdr[16] = {'N', 'E', 'S', 0x1A, 2, 1};
	if (!snes && !gb2p) fwrite(hdr, 16, 1, f);
	for (int i = 0; i < 40960; i++) fputc((i * 7 + salt) & 0xFF, f);
	fclose(f);
}

// Arcade (SPEC.md 12): no ROM file and no reload. The MRA load is what
// mra_loader does: each ROM index's md5, the player's DIP switches, then the
// MRA. NP_DIP=hex: this side's DIP switches (the join's differ by default; the
// host's must be used, and the join's come back when the session is over).
// NP_ROMSALT=n: another ROM set here (the handshake must refuse it).
static int run_arcade(bool host, bool osd, uint32_t want)
{
	fpga = new FakeFpga(host ? 0 : 1, SYS_ARCADE);
	// the player's own MRA (the room MRAs are copies of it)
	mkdir(getFullPath("_Arcade"), 0755);
	std::string mra = getFullPath("_Arcade/Bubble Bobble (Japan, Ver 0.1).mra");
	if (FILE *m = fopen(mra.c_str(), "w"))
	{
		fprintf(m, "<misterromdescription>\n    <name>Bubble Bobble (Japan, Ver 0.1)</name>\n    <rbf>jtbubl</rbf>\n</misterromdescription>\n");
		fclose(m);
	}
	// through a server without NP_AUTOJOIN: the join picks the host's room in
	// _Arcade/_Netplay, which reloads the core and restarts Main (SPEC.md 12.5)
	bool pick = getenv("NP_SERVER") && !host && !getenv("NP_AUTOJOIN");
	// NP_MENU: the join is in the main menu (no core, no MRA): the menu lobby lists the rooms
	bool menu = pick && getenv("NP_MENU");
	// NP_INCORE: the join picks the room in the core's OSD "Join room" (F9):
	// no core reload, nothing sent to the core (SPEC.md 12.5)
	bool incore = pick && getenv("NP_INCORE");
	menu_mode = menu;
	if (!menu) netplay_start();
	uint8_t m0[16], m1[16];
	memset(m0, 0x11 + (getenv("NP_ROMSALT") ? atoi(getenv("NP_ROMSALT")) : 0), 16);
	memset(m1, 0x22, 16);
	uint64_t own = getenv("NP_DIP") ? strtoull(getenv("NP_DIP"), nullptr, 16) : host ? 0xFFFF : 0xF7FF;
	sw.dip_num = 2;
	sw.dip_cur = own;
	sw.dip_saved = own;                        // what the player's .dip file holds
	netplay_note_arcade_rom(0, m0);
	netplay_note_arcade_rom(1, m1);
	arcade_sw_send();                          // mra_loader sends the DIP switches before the end
	if (!menu) netplay_note_arcade(mra.c_str(), 0);
	std::string dir = getFullPath("_Arcade/_Netplay"), room;
	if (pick)
	{
		// NP_DECOY: another host waits with the same game; the join must wait for
		// both rooms and pick the right one (a join without a room is refused then)
		size_t want_rooms = getenv("NP_DECOY") ? 2 : 1;
		for (uint64_t t = now_ms(); room.empty() && now_ms() - t < 10000; usleep(10000))
		{
			netplay_poll();
			std::vector<std::string> all;
			if (DIR *d = opendir(dir.c_str()))
			{
				while (dirent *e = readdir(d))
				{
					std::string n = e->d_name;
					if (n.size() > 4 && n.compare(n.size() - 4, 4, ".mra") == 0) all.push_back(n);
				}
				closedir(d);
			}
			if (all.size() >= want_rooms)
				for (const std::string &n : all) if (n.find("Host - ") != std::string::npos) room = n;
		}
		if (room.empty()) { printf("[harness] no room in _Arcade/_Netplay\n"); return 1; }
		printf("[harness] room file: %s\n", room.c_str());
	}
	if (incore)
	{
		// the OSD entry browses the room folder, and the pick joins without a reload
		const char *rd = netplay_rooms_dir(9);
		if (!rd || strcmp(rd, "_Arcade/_Netplay")) { printf("[harness] Join room browses %s\n", rd ? rd : "(null)"); return 1; }
		if (netplay_rooms_dir(1)) { printf("[harness] another OSD entry taken for rooms\n"); return 1; }
		if (!netplay_take_file((std::string(rd) + "/" + room).c_str(), 9)) { printf("[harness] the room pick went to the core\n"); return 1; }
	}
	else if (pick)
	{
		// loading it: core reload, Main restarts (netplay_stop, netplay_start), the MRA loads
		netplay_stop();
		menu_mode = false;
		netplay_start();
		netplay_note_arcade_rom(0, m0);
		netplay_note_arcade_rom(1, m1);
		arcade_sw_send();
		netplay_note_arcade((dir + "/" + room).c_str(), 0);
	}
	// NP_OSD: netplay.ini says off; the OSD option, set after the MRA is loaded, starts it
	if (osd)
	{
		for (int i = 0; i < 20; i++) { netplay_poll(); usleep(1000); }
		if (getenv("NP_OSD_STEPS"))
		{
			// the player steps through the option with the OSD open: past the
			// other choice first (it must not start a session), then on to theirs
			osd_visible = true;
			osd_netplay = host ? 3 : 2;
			for (uint64_t t = now_ms(); now_ms() - t < 1000; usleep(1000)) { fpga->step(now_ms()); netplay_poll(); }
			osd_netplay = 1;
			for (uint64_t t = now_ms(); now_ms() - t < 200; usleep(1000)) { fpga->step(now_ms()); netplay_poll(); }
		}
		osd_netplay = host ? 2 : 3;
		if (getenv("NP_OSD_STEPS"))
		{
			for (uint64_t t = now_ms(); now_ms() - t < 2000; usleep(1000)) { fpga->step(now_ms()); netplay_poll(); }
			osd_visible = false;
		}
	}

	uint64_t t0 = now_ms();
	uint64_t dip_run = 0;
	bool saved_ok = true;
	// NP_WAIT_MS: how long the session may take (default 60 s; a hand test with
	// a real MiSTer joining needs longer)
	uint64_t wait_ms = getenv("NP_WAIT_MS") ? strtoull(getenv("NP_WAIT_MS"), nullptr, 10) : 60000;
	while (fpga->frame < want && now_ms() - t0 < wait_ms)
	{
		fpga->step(now_ms());
		netplay_poll();
		if (fpga->frame > 10) dip_run = sw.dip_cur;
		if (sw.dip_saved != sw.dip_cur) saved_ok = false;   // the OSD would save the session's as the player's
		usleep(500);
	}
	uint32_t reached = fpga->frame;
	for (uint64_t t = now_ms(); now_ms() - t < 500; usleep(500)) { fpga->step(now_ms()); netplay_poll(); }
	// the session ends here (OSD Off): the player's own DIP switches come back
	osd_netplay = 1;
	for (uint64_t t = now_ms(); now_ms() - t < 300; usleep(1000)) { fpga->step(now_ms()); netplay_poll(); }
	uint64_t dip_after = sw.dip_cur;
	netplay_stop();

	uint64_t digest = 1469598103934665603ULL;
	uint32_t n = 0;
	for (auto &p : fpga->seen)
	{
		if (n++ >= want) break;
		digest = (digest ^ p.first) * 1099511628211ULL;
		digest = (digest ^ p.second) * 1099511628211ULL;
	}
	digest = (digest ^ dip_run) * 1099511628211ULL;   // both must have played with the host's
	bool ok = reached >= want && reloads == 0 && dip_after == own && !fpga->join && saved_ok && sw.dip_saved == own;
	if (!saved_ok || sw.dip_saved != own) printf("[harness] dip_saved wrong: the .dip file would change\n");
	if (dip_after != own) printf("[harness] DIP switches %llx after the session, own %llx\n", (unsigned long long)dip_after, (unsigned long long)own);
	printf("[harness] dip sends %s\n", dip_sends.c_str());
	printf("RESULT frames=%u stalls=%u reloads=%d dip=%llx digest=%016llx\n", reached, fpga->stalls, reloads,
	       (unsigned long long)dip_run, (unsigned long long)digest);
	return ok ? 0 : 1;
}

// Neo Geo (SPEC.md 14, T3n). The loader, as neogeo_romset_tx does it with
// netplay: the hook before, the ROM set into the core, the hook after. The
// core reload (fpga_load_rbf) restarts Main on a MiSTer; here run_neogeo()
// does what the new process would: a fresh core (DDR3 keeps the mailbox),
// netplay_start(), and netplay_poll() loads the ROM set it was for.
static bool        core_reload = false;
static int         core_reloads = 0;
static std::thread stepper;
static std::atomic<bool> stepping { false };
// the path the core was started from (an MGL from the menu's Host or Join
// with NP_MATCHMAKER; Neo Geo's tests: its core)
static std::string rbf_path = "_Console/NeoGeo_netplay.rbf";
const char *get_rbf_path() { return rbf_path.c_str(); }
int fpga_load_rbf(const char *name, const char *, const char *)
{
	printf("[harness] core reload %s\n", name);
	core_reload = true;
	return 0;
}
// the loader sends the program (index 4) and M1 (index 9) through the netplay
// hook. NP_NEO_SPLIT: this side's ROM set has the program in two files, P1 and
// P2 (index 6), as another format does: the identity must be the same.
static void neo_send(int index, uint32_t offset, const std::vector<uint8_t> &d, size_t from, size_t len)
{
	for (size_t i = 0; i < len; i += 4096)
		netplay_neogeo_data(index, offset + (uint32_t)i, d.data() + from + i, (uint32_t)std::min((size_t)4096, len - i));
}
int neogeo_romset_tx(char *name, int cd_en)
{
	if (netplay_neogeo_before(name, cd_en)) return 1;
	auto rd = [&](const char *f) {
		std::vector<uint8_t> d;
		if (FILE *h = fopen(getFullPath((std::string(name) + "/" + f).c_str()), "rb"))
		{
			int c;
			while ((c = fgetc(h)) != EOF) d.push_back((uint8_t)c);
			fclose(h);
		}
		return d;
	};
	std::vector<uint8_t> p = rd("prom"), m = rd("m1rom");
	if (getenv("NP_NEO_SPLIT")) { size_t h = p.size() / 2; neo_send(4, 0, p, 0, h); neo_send(6, 0, p, h, p.size() - h); }
	else neo_send(4, 0, p, 0, p.size());
	neo_send(9, 0, m, 0, m.size());
	printf("[harness] ROM set %s loaded\n", name);
	fpga->loaded = true;
	netplay_neogeo_loaded(name, cd_en, 0x00800000);
	return 1;
}
static void step_start()
{
	stepping = true;
	stepper = std::thread([] { while (stepping) { fpga->step(now_ms()); usleep(300); } });
}
static void step_stop() { stepping = false; if (stepper.joinable()) stepper.join(); }

// NP_NEO_RAN: this side plays the game alone first (OSD Off): the session then
// needs the core loaded again (SPEC.md 14.2). NP_ROMSALT=n: another ROM set
// on the join, NP_BIOSSALT=n: another BIOS (the handshake must refuse them;
// run_udp_test.sh NP_EXPECT checks the reason).
static int run_neogeo(bool host, uint32_t want)
{
	std::string home = getFullPath("games/NeoGeo"), set = home + "/game";
	mkdir(getFullPath("games"), 0755);
	mkdir(home.c_str(), 0755);
	mkdir(set.c_str(), 0755);
	// the salts give the join (only) another ROM set or BIOS
	int salt = !host && getenv("NP_ROMSALT") ? atoi(getenv("NP_ROMSALT")) : 0, bsalt = !host && getenv("NP_BIOSSALT") ? atoi(getenv("NP_BIOSSALT")) : 0;
	make_rom((set + "/prom").c_str(), 1 + salt);
	make_rom((set + "/m1rom").c_str(), 2);
	make_rom((set + "/crom0").c_str(), 3 + (host ? 0 : 9));   // the sprites may differ: not part of the identity
	make_rom((home + "/uni-bios.rom").c_str(), 4 + bsalt);
	make_rom((home + "/sfix.sfix").c_str(), 5);
	make_rom((home + "/000-lo.lo").c_str(), 6);
	char game[] = "games/NeoGeo/game";

	fpga = new FakeFpga(host ? 0 : 1, SYS_NEOGEO);
	step_start();
	netplay_start();
	bool ran_first = getenv("NP_NEO_RAN") && host;
	if (ran_first)
	{
		uint32_t o = osd_netplay;
		osd_netplay = 1;                          // Off: no session, the machine runs
		neogeo_romset_tx(game, 0);
		for (uint64_t t = now_ms(); now_ms() - t < 300; usleep(1000)) netplay_poll();
		if (!fpga->ran) { printf("[harness] the machine did not run\n"); return 1; }
		osd_netplay = o;
	}
	neogeo_romset_tx(game, 0);

	uint64_t t0 = now_ms();
	uint64_t limit = getenv("NP_EXPECT") ? 8000 : 60000;   // a refused one ends early
	while (fpga->frame < want && now_ms() - t0 < limit)
	{
		if (core_reload)
		{
			// what the restarted Main sees: a fresh core, DDR3 as it was
			core_reload = false;
			core_reloads++;
			step_stop();
			FakeFpga *old = fpga;
			fpga = new FakeFpga(host ? 0 : 1, SYS_NEOGEO);
			memcpy(fpga->own, old->own, sizeof(fpga->own));
			fpga->mb.wr(MB_MAGIC, mailbox_magic(SYS_NEOGEO));
			fpga->status();
			delete old;
			step_start();
			netplay_start();
		}
		netplay_poll();
		usleep(500);
	}
	uint32_t reached = fpga->frame;
	// a refused session: wait for the messages to show (1.5 s each)
	for (uint64_t t = now_ms(); now_ms() - t < (getenv("NP_EXPECT") ? 6000 : 500); usleep(500)) netplay_poll();
	netplay_stop();
	step_stop();

	uint64_t digest = 1469598103934665603ULL;
	uint32_t n = 0;
	for (auto &p : fpga->seen)
	{
		if (n++ >= want) break;
		digest = (digest ^ p.first) * 1099511628211ULL;
		digest = (digest ^ p.second) * 1099511628211ULL;
	}
	int want_core = ran_first ? 1 : 0;
	if (core_reloads != want_core) printf("[harness] %d core reloads, expected %d\n", core_reloads, want_core);
	printf("RESULT frames=%u stalls=%u reloads=%d core_reloads=%d digest=%016llx\n", reached, fpga->stalls, reloads, core_reloads, (unsigned long long)digest);
	return (reached >= want && reloads == 0 && core_reloads == want_core) ? 0 : 1;
}

// GBA with the wireless adapter (SPEC.md 13.6, T3w): the core's side of the
// mailbox as gba_rfu.sv does it, one command at a time; the scripts are what a
// game sends (LinkRawWireless): the host opens a room and waits for a client
// and its data; the join searches, connects, sends and waits for the host's.
static uint16_t gba_seq = 0, gba_eseq = 0;
static void gba_sleep(int ms)   // the main thread keeps running netplay_poll() (it shows the messages)
{
	for (uint64_t t = now_ms(); now_ms() - t < (uint64_t)ms; usleep(1000)) netplay_poll();
}
static int gba_cmd(uint8_t cmd, const std::vector<uint32_t> &d, uint32_t *out, uint32_t *err)
{
	volatile uint64_t *mb = gba_mb;
	for (size_t i = 0; i < d.size(); i++) mb[(0x018 >> 3) + i] = d[i];
	gba_seq++;
	uint32_t h = (uint32_t)gba_seq << 16 | (uint32_t)cmd << 8 | (uint32_t)d.size();
	mb[0x010 >> 3] = (uint64_t)h << 32 | h;
	for (uint64_t t = now_ms(); now_ms() - t < 3000; usleep(100))
	{
		netplay_poll();
		uint64_t a = mb[0x200 >> 3];
		uint32_t lo = (uint32_t)a;
		if (lo != (uint32_t)(a >> 32) || (lo >> 16) != gba_seq) continue;
		int n = lo & 0xff;
		if (lo & 0x100) { *err = (uint32_t)mb[0x208 >> 3]; return -1; }
		for (int i = 0; i < n; i++) out[i] = (uint32_t)mb[(0x208 >> 3) + i];
		return n;
	}
	printf("[harness] no answer to command %02x\n", cmd);
	return -2;
}
static int gba_event(uint32_t *out, int ms)   // after Wait: the words the adapter pushes
{
	volatile uint64_t *mb = gba_mb;
	for (uint64_t t = now_ms(); now_ms() - t < (uint64_t)ms; usleep(200))
	{
		netplay_poll();
		uint64_t e = mb[0x500 >> 3];
		uint32_t lo = (uint32_t)e;
		if (lo != (uint32_t)(e >> 32) || (lo >> 16) == gba_eseq || !(lo & 7)) continue;
		gba_eseq = lo >> 16;
		int n = lo & 7;
		for (int i = 0; i < n; i++) out[i] = (uint32_t)mb[(0x508 >> 3) + i];
		return n;
	}
	return 0;
}

// One round of a game's wireless session: the host opens a room and waits for
// a client and its data; the join searches, connects, sends and waits for the
// host's. Each round has its own data.
static bool gba_round(bool host, int round)
{
	uint32_t out[Rfu::MAX_WORDS], err = 0;
	bool ok = true;
	auto expect = [&](bool c, const char *what) { if (!c) { printf("[harness] FAIL round %d: %s\n", round, what); ok = false; } };
	const uint32_t from_join = 0xc0ffee10 + round, from_host = 0x12345670 + round;

	expect(gba_cmd(0x10, {}, out, &err) == 0, "Hello");
	if (host)
	{
		expect(gba_cmd(0x17, {0x003C0420}, out, &err) == 0, "Setup");
		expect(gba_cmd(0x16, {0x11, 0x22, 0x33, 0x44, 0x55, 0x66}, out, &err) == 0, "Broadcast");
		expect(gba_cmd(0x19, {}, out, &err) == 0, "StartHost");
		int n = 0;
		for (uint64_t t = now_ms(); n < 1 && now_ms() - t < 20000; gba_sleep(20)) n = gba_cmd(0x1a, {}, out, &err);
		expect(n == 1, "a client in PollConnections");
		// wait for the client's data (it may already be there)
		int got = 0;
		for (uint64_t t = now_ms(); !got && now_ms() - t < 20000; )
		{
			expect(gba_cmd(0x27, {}, out, &err) == 0, "Wait");
			uint32_t ev[8];
			int k = gba_event(ev, 3000);
			if (k >= 1 && ev[0] == 0x99660028)
			{
				int m = gba_cmd(0x26, {}, out, &err);
				if (m >= 2 && out[0] == 0x400 && out[1] == from_join) got = 1;
			}
		}
		expect(got, "the client's data");
		expect(gba_cmd(0x24, {4, from_host}, out, &err) == 0, "SendData to the client");
	}
	else
	{
		uint32_t id = 0;
		for (uint64_t t = now_ms(); !id && now_ms() - t < 20000; )
		{
			gba_cmd(0x1c, {}, out, &err);
			gba_sleep(300);
			int n = gba_cmd(0x1d, {}, out, &err);
			if (n >= 7 && out[1] == 0x11 && out[6] == 0x66) id = out[0];
			gba_cmd(0x1e, {}, out, &err);
		}
		expect(id != 0, "the host's broadcast");
		expect(gba_cmd(0x1f, {id}, out, &err) == 0, "Connect");
		uint32_t st = 0x01000000;
		for (uint64_t t = now_ms(); st == 0x01000000 && now_ms() - t < 10000; gba_sleep(20))
			if (gba_cmd(0x20, {}, out, &err) == 1) st = out[0];
		expect(st != 0x01000000 && (st >> 16) == 0, "connected as client 0");
		expect(gba_cmd(0x21, {}, out, &err) == 1, "FinishConnection");
		expect(gba_cmd(0x24, {4u << 8, from_join}, out, &err) == 0, "SendData to the host");
		int got = 0;
		for (uint64_t t = now_ms(); !got && now_ms() - t < 20000; gba_sleep(20))
		{
			int m = gba_cmd(0x26, {}, out, &err);
			if (m >= 2 && out[0] == 4 && out[1] == from_host) got = 1;
		}
		expect(got, "the host's data");
	}
	return ok;
}

static void gba_adapter_reset()   // an SD pulse: the game resets its adapter (gba_rfu counts it in the status word)
{
	static uint16_t resets = 0;
	resets++;
	uint32_t st = (uint32_t)resets << 16;
	gba_mb[1] = (uint64_t)st << 32 | st;
	gba_sleep(50);
}

static int run_gba(bool host)
{
	// the core is up: magic and status (as gba_rfu.sv writes them)
	gba_mb[0] = 0x4742415246553031ull;   // "GBARFU01"
	gba_mb[1] = 0;
	netplay_start();
	gba_sleep(200);
	// each side its own game (FireRed and LeafGreen talk): different md5s
	make_rom(getFullPath("game.gba"), host ? 0 : 7);
	netplay_note_file("game.gba", 1, 0);
	bool ok = gba_round(host, 1);

	// NP_GBA_RELOAD=host|join: that side loads its game again after the first
	// round, the other side's game goes back to its menu (resets its adapter),
	// and both play a second round over the same server room
	const char *rl = getenv("NP_GBA_RELOAD");
	if (ok && rl)
	{
		bool me = !strcmp(rl, host ? "host" : "join");
		gba_sleep(me ? 1000 : 1500);
		if (me)
		{
			printf("[harness] loading the game again\n");
			netplay_note_file("game.gba", 1, 0);
		}
		gba_adapter_reset();
		ok = gba_round(host, 2);
	}
	gba_sleep(7000);   // let it go out, and the messages show, before leaving
	netplay_stop();
	printf("RESULT frames=0 stalls=0 reloads=%d dip=0 digest=%s\n", reloads, ok ? "gba-ok" : "gba-fail");
	return ok ? 0 : 1;
}

// ao486's network card in a room (SPEC.md 15.4, T3e): once linked, each side's
// card sends a frame every 20 ms for 4 s, tagged with the side and a number,
// and goes on receiving for 6 s more (through the server one side is linked a
// few seconds after the other); the other side must get most of them, whole,
// and nothing of its own.
// NP_AO486_TAG (hex): this side's mark in its frames (host AA, join BB; a
// third player CC, SPEC.md 15.6); NP_AO486_PLAYERS: how many are in the room.
static std::vector<uint8_t> card_frame(uint8_t tag, uint16_t n)
{
	std::vector<uint8_t> f(64 + n % 1400);
	for (size_t i = 0; i < f.size(); i++) f[i] = (uint8_t)(n * 13 + i * (tag % 7 + 2));
	f[0] = tag;
	f[1] = (uint8_t)(n >> 8); f[2] = (uint8_t)n;
	return f;
}
static bool card_frame_ok(const std::vector<uint8_t> &f)
{
	return f.size() >= 3 && f == card_frame(f[0], (uint16_t)(f[1] << 8 | f[2]));
}
static int run_ao486(bool host)
{
	uint8_t tag = getenv("NP_AO486_TAG") ? (uint8_t)strtoul(getenv("NP_AO486_TAG"), nullptr, 16) : host ? 0xAA : 0xBB;
	int players = getenv("NP_AO486_PLAYERS") ? atoi(getenv("NP_AO486_PLAYERS")) : 2;
	int from_tag[256] = {};
	netplay_start();
	bool linked = false;
	uint64_t t0 = now_ms();
	while (!linked && now_ms() - t0 < 20000)
	{
		netplay_poll();
		usleep(1000);
		linked = card_room && log_has("network linked");
	}
	int sent = 0, got = 0, bad = 0, mine = 0, per_s[6] = {};
	uint64_t t_start = now_ms();
	for (uint64_t t = now_ms(), next = 0; linked && now_ms() - t < 10000; usleep(1000))
	{
		netplay_poll();
		if (now_ms() - t < 4000 && now_ms() >= next)
		{
			next = now_ms() + 20;
			std::lock_guard<std::mutex> g(card_mtx);
			card_out.push_back(card_frame(tag, (uint16_t)sent++));
		}
		std::lock_guard<std::mutex> g(card_mtx);
		while (!card_in.empty())
		{
			std::vector<uint8_t> &f = card_in.front();
			if (f.size() >= 3 && f[0] == tag) mine++;
			else if (!card_frame_ok(f)) bad++;
			else { got++; from_tag[f[0]]++; per_s[(now_ms() - t_start) / 2000 < 5 ? (now_ms() - t_start) / 2000 : 5]++; }
			card_in.pop_front();
		}
	}
	// NP_AO486_REPAIR=host|join (with NP_OSD): that side turns Netplay Off and
	// back, which is a new pairing (through the server: the host opens a new
	// room); both must find each other again and frames flow (SPEC.md 15.4)
	int got2 = 0;
	bool relinked = true;
	if (const char *rp = getenv("NP_AO486_REPAIR"))
	{
		bool me = !strcmp(rp, host ? "host" : "join");
		uint32_t back = osd_netplay;
		size_t links0 = 0;
		for (size_t p = 0; (p = osd_log.find("network linked", p)) != std::string::npos; p++) links0++;
		if (me && getenv("NP_AO486_RELOAD"))
		{
			// the core loaded again: Main's netplay starts over, the host with a
			// new room; the join, alone in the old one, must find it (SPEC.md 15.6)
			netplay_stop();
			for (uint64_t t = now_ms(); now_ms() - t < 500; usleep(1000)) ;
			netplay_start();
		}
		else if (me)
		{
			osd_netplay = 1;                              // Off
			for (uint64_t t = now_ms(); now_ms() - t < 1000; usleep(1000)) netplay_poll();
			osd_netplay = back;
		}
		// through the server the room stays: the side that did not turn its
		// option off keeps its link, the frames show it is together again
		relinked = !me && getenv("NP_SERVER") != nullptr;
		int n2 = 0;
		uint64_t t0 = now_ms(), next = 0, until = t0 + 45000;
		// (in a switch room "linked" means linked with the server: the others
		// may come later, so wait for their frames too, up to 45 s)
		uint64_t t_enough = 0;   // keep sending a while after: the other side may have come later
		for (;;)
		{
			if (!t_enough && got2 >= 40) t_enough = now_ms();
			if (!(now_ms() < until || (got2 < 40 && now_ms() < t0 + 45000) || (t_enough && now_ms() < t_enough + 8000))) break;
			netplay_poll();
			usleep(1000);
			size_t links = 0;
			for (size_t p = 0; (p = osd_log.find("network linked", p)) != std::string::npos; p++) links++;
			if (!relinked && links > links0) { relinked = true; until = now_ms() + 8000; }
			if (now_ms() >= next)
			{
				next = now_ms() + 50;
				std::lock_guard<std::mutex> g(card_mtx);
				card_out.push_back(card_frame(tag, (uint16_t)(10000 + n2++)));
			}
			std::lock_guard<std::mutex> g(card_mtx);
			while (!card_in.empty())
			{
				std::vector<uint8_t> &f = card_in.front();
				uint16_t n = f.size() >= 3 ? (uint16_t)(f[1] << 8 | f[2]) : 0;
				if (f.size() >= 3 && f[0] != tag && n >= 10000 && card_frame_ok(f)) got2++;
				card_in.pop_front();
			}
		}
		printf("[harness] ao486 after %s turned Netplay off and on: linked again %d, got %d\n", rp, relinked, got2);
	}
	for (uint64_t t = now_ms(); now_ms() - t < 500; usleep(1000)) netplay_poll();
	netplay_stop();
	bool each = true;   // most of each other player's frames
	int senders = 0;
	for (int t = 0; t < 256; t++)
		if (from_tag[t]) { senders++; if (from_tag[t] < 150) each = false; }
	bool ok = linked && got >= 150 * (players - 1) && senders == players - 1 && each && bad == 0 && mine == 0 && relinked
	          && (!getenv("NP_AO486_REPAIR") || got2 >= 40);
	printf("[harness] ao486: linked %d, sent %d, got %d from %d players, damaged %d, own %d (per 2 s %d %d %d %d %d)\n", linked, sent, got, senders, bad, mine, per_s[0], per_s[1], per_s[2], per_s[3], per_s[4]);
	printf("RESULT frames=0 stalls=0 reloads=0 dip=0 digest=%s\n", ok ? "ao486-ok" : "ao486-fail");
	return ok ? 0 : 1;
}

// This process's open sockets (/proc/self/fd), so other tests on the same
// ports cannot change the result
static int own_sockets()
{
	int n = 0;
	if (DIR *d = opendir("/proc/self/fd"))
	{
		while (dirent *e = readdir(d))
		{
			char link[64] = {}, path[300];
			snprintf(path, sizeof(path), "/proc/self/fd/%s", e->d_name);
			if (readlink(path, link, sizeof(link) - 1) > 0 && !strncmp(link, "socket:", 7)) n++;
		}
		closedir(d);
	}
	return n;
}

// bsxsave: a BS-X game's save gets netplay.ini's name through Main's file
// hook (netplay_note_file, SPEC 16.7): the BIOS next to the game or in the
// core's folder, the save under saves/SNES, the name changed, nothing with
// bsx=off, without name=, without the save mounted, or for another game.
static int run_bsx_save()
{
	snes = true;
	char tmpl[] = "/tmp/np-bsxhook-XXXXXX";
	if (!mkdtemp(tmpl)) return 1;
	workdir = tmpl;
	int fails = 0;
	auto check = [&](bool ok, const char *what) { printf("%s bsxsave: %s\n", ok ? "PASS" : "FAIL", what); if (!ok) fails++; };
	auto ini = [](const char *text) { FILE *f = fopen(getFullPath("netplay.ini"), "w"); fputs(text, f); fclose(f); };
	auto slurp = [](const std::string &p) {
		std::vector<uint8_t> d;
		if (FILE *f = fopen(p.c_str(), "rb")) { uint8_t b[4096]; size_t n; while ((n = fread(b, 1, sizeof(b), f)) > 0) d.insert(d.end(), b, b + n); fclose(f); }
		return d;
	};
	auto spit = [](const std::string &p, const std::vector<uint8_t> &d) { FILE *f = fopen(p.c_str(), "wb"); if (f) { fwrite(d.data(), 1, d.size(), f); fclose(f); } };
	auto named = [&](const std::string &sav, const char *name) {
		std::vector<uint8_t> d = slurp(sav);
		uint8_t code[BSX_NAME_FIELD];
		bsx_name_code(name, code);
		return d.size() == BSX_SRAM_SIZE && bsx_sram_valid(d.data()) && !memcmp(d.data() + BSX_NAME_AT, code, BSX_NAME_FIELD);
	};
	mkdir(getFullPath("games"), 0755);
	mkdir(getFullPath("games/SNES"), 0755);
	mkdir(getFullPath("games/SNES/Satellaview"), 0755);
	spit(getFullPath("games/SNES/Satellaview/actraiser.bs"), std::vector<uint8_t>(0x100000, 0xFF));
	spit(getFullPath("games/SNES/bsx_bios.rom"), fake_bsx_bios());
	std::string sav = workdir + "/saves/SNES/actraiser.sav";

	ini("[netplay]\nname=Alex\n");
	netplay_note_file("games/SNES/Satellaview/actraiser.bs", 1, 0);
	struct stat st;
	check(stat(sav.c_str(), &st) != 0, "no save made when the core mounts none");
	netplay_note_file("games/SNES/Satellaview/actraiser.bs", 1, 1);
	check(named(sav, "Alex"), "a new record with the name (the BIOS from the core's folder)");
	ini("[netplay]\nname=Kim\n");
	netplay_note_file("games/SNES/Satellaview/actraiser.bs", 1, 1);
	check(named(sav, "Kim"), "the name changed");
	ini("[netplay]\nname=Robin\nbsx=off\n");
	netplay_note_file("games/SNES/Satellaview/actraiser.bs", 1, 1);
	check(named(sav, "Kim"), "bsx=off: left alone");
	ini("[netplay]\n");
	netplay_note_file("games/SNES/Satellaview/actraiser.bs", 1, 1);
	{
		// no name=: the name the server would show, MiSTer-xxxx (cut to the BIOS's 10)
		std::vector<uint8_t> d = slurp(sav);
		uint8_t code[BSX_NAME_FIELD];
		size_t n = bsx_name_code("MiSTer", code);
		check(d.size() == BSX_SRAM_SIZE && bsx_sram_valid(d.data()) && !memcmp(d.data() + BSX_NAME_AT, code, n), "no name=: MiSTer-xxxx");
	}
	ini("[netplay]\nname=Kim\n");
	netplay_note_file("games/SNES/Satellaview/actraiser.bs", 1, 1);
	ini("[netplay]\nname=Robin\n");
	netplay_note_file("games/SNES/Satellaview/actraiser.bs", 2, 1);
	check(named(sav, "Kim"), "another slot: left alone");
	// a BIOS next to the game comes first (as user_io_file_tx takes it): one that Main does not know makes nothing
	unlink(sav.c_str());
	std::vector<uint8_t> other = fake_bsx_bios();
	other[0x45BC] ^= 1;
	spit(getFullPath("games/SNES/Satellaview/bsx_bios.rom"), other);
	netplay_note_file("games/SNES/Satellaview/actraiser.bs", 1, 1);
	check(stat(sav.c_str(), &st) != 0, "the BIOS next to the game is taken (another one: no record)");
	// the BIOS loaded on its own: its own save
	spit(getFullPath("games/SNES/bios.sfc"), fake_bsx_bios());
	netplay_note_file("games/SNES/bios.sfc", 1, 1);
	check(named(workdir + "/saves/SNES/bios.sav", "Robin"), "the BIOS loaded on its own");
	// the progress goes with the player: another BS-X game gets the newest record (netplay/bsx_saves.txt)
	{
		std::vector<uint8_t> b = slurp(workdir + "/saves/SNES/bios.sav");
		b[0x1E] = 0x77;   // (money changed by the BIOS, saved with Autosave)
		uint16_t sum = bsx_sram_sum(b.data());
		b[2] = (uint8_t)~sum; b[3] = (uint8_t)(~sum >> 8); b[4] = (uint8_t)sum; b[5] = (uint8_t)(sum >> 8);
		memcpy(b.data() + BSX_REC_SIZE, b.data(), BSX_REC_SIZE);
		spit(workdir + "/saves/SNES/bios.sav", b);
		netplay_note_file("games/SNES/Satellaview/actraiser.bs", 1, 1);
		std::vector<uint8_t> a = slurp(sav);
		check(named(sav, "Robin") && a.size() == BSX_SRAM_SIZE && a[0x1E] == 0x77, "another BS-X game gets the newest record");
	}
	// another game: no save
	make_rom(getFullPath("games/SNES/other.sfc"));
	netplay_note_file("games/SNES/other.sfc", 1, 1);
	check(stat((workdir + "/saves/SNES/other.sav").c_str(), &st) != 0, "another game: no save");
	if (fails) printf("bsxsave: files in %s\n", tmpl);
	else if (system((std::string("rm -rf ") + tmpl).c_str())) printf("bsxsave: %s left\n", tmpl);
	return fails ? 1 : 0;
}

// NP_PLAIN: the upstream core of the same name. netplay.ini says host, but
// Main must not start: no socket, no netplay message on the OSD.
static int run_plain(const char *ext)
{
	std::string game = std::string("game") + ext;
	make_rom(getFullPath(game.c_str()));
	fpga = new FakeFpga(0, gb2p ? SYS_GB2P : snes ? SYS_SNES : SYS_NES);
	int before = own_sockets();
	netplay_start();
	netplay_note_file(game.c_str(), 1, 0);
	for (uint64_t t = now_ms(); now_ms() - t < 1500; usleep(10000)) netplay_poll();
	int opened = own_sockets() - before;
	bool quiet = osd_log.find("Netplay") == std::string::npos;
	bool ok = opened == 0 && quiet;
	printf("%s plain %s core: %d sockets opened, OSD %s\n", ok ? "PASS" : "FAIL",
	       gb2p ? "GAMEBOY2P" : snes ? "SNES" : "NES", opened, quiet ? "quiet" : osd_log.c_str());
	netplay_stop();
	return ok ? 0 : 1;
}

// NP_MATCHMAKER: the main menu's Netplay > Host and Join. The
// netplay core is in _Netplay/_Cores (Game Boy: in _Netplay, as an older
// install has it); the menu's lobby fills the RAM folders; the
// host picks Host > <system> > game, the join the host's room in Join. Out:
// the MGL picked (its path under the SD card's root).
static bool menu_pick(bool host, std::string *out)
{
	const char *rbf = gb2p ? "GAMEBOY2P_netplay" : snes ? "SNES_netplay" : "NES_netplay";
	mkdir(getFullPath("_Netplay"), 0755);
	std::string cores = getFullPath(gb2p ? "_Netplay" : "_Netplay/_Cores");
	mkdir(cores.c_str(), 0755);
	if (FILE *c = fopen((cores + "/" + rbf + "_20261121.rbf").c_str(), "wb")) fclose(c);
	menu_mode = true;
	std::string want = std::string("_Netplay/_Host/") + (gb2p ? "_Game Boy 2P" : snes ? "_SNES" : "_NES") + "/game.mgl";
	for (uint64_t t = now_ms(); out->empty() && now_ms() - t < 15000; usleep(10000))
	{
		netplay_poll();
		char nt[160];
		if (netplay_menu_notice(nt, sizeof(nt))) printf("[harness] notice: %s\n", nt);   // (part 3; when the room came after the first answer)
		struct stat st;
		if (host && !stat(getFullPath(want.c_str()), &st)) *out = want;
		if (!host)
			if (DIR *d = opendir(getFullPath("_Netplay/_Join")))
			{
				while (dirent *e = readdir(d))
				{
					std::string n = e->d_name;
					if (n.find("Host - ") != std::string::npos && n.size() > 4 && n.compare(n.size() - 4, 4, ".mgl") == 0) *out = "_Netplay/_Join/" + n;
				}
				closedir(d);
			}
	}
	if (out->empty()) { printf("[harness] nothing to pick in Netplay > %s\n", host ? "Host" : "Join"); return false; }
	char text[1024] = {};
	if (FILE *m = fopen(getFullPath(out->c_str()), "rb")) { size_t n = fread(text, 1, sizeof(text) - 1, m); text[n] = 0; fclose(m); }
	printf("[harness] picked %s:\n%s", out->c_str(), text);
	return true;
}

int main(int argc, char **argv)
{
	snes = getenv("NP_SYSTEM") && !strcasecmp(getenv("NP_SYSTEM"), "snes");
	gb2p = getenv("NP_SYSTEM") && !strcasecmp(getenv("NP_SYSTEM"), "gb2p");
	arcade = getenv("NP_SYSTEM") && !strcasecmp(getenv("NP_SYSTEM"), "arcade");
	gba = getenv("NP_SYSTEM") && !strcasecmp(getenv("NP_SYSTEM"), "gba");
	neogeo = getenv("NP_SYSTEM") && !strcasecmp(getenv("NP_SYSTEM"), "neogeo");
	ao486 = getenv("NP_SYSTEM") && !strcasecmp(getenv("NP_SYSTEM"), "ao486");
	two = gb2p && getenv("NP_TWO") != nullptr;
	const char *sysdir = gb2p ? "GAMEBOY2P" : snes ? "SNES" : "NES", *ext = gb2p ? ".gb" : snes ? ".sfc" : ".nes";
	if (argc == 4 && !strcmp(argv[1], "makerom")) { make_rom(argv[2], atoi(argv[3])); return 0; }
	if (argc == 2 && !strcmp(argv[1], "bsxsave")) return run_bsx_save();
	if (argc == 3 && !strcmp(argv[1], "makerom")) { make_rom(argv[2]); return 0; }
	if (argc != 4) { fprintf(stderr, "usage: udp_harness <host|join> <workdir> <frames>\n"); return 2; }
	bool host = !strcmp(argv[1], "host");
	workdir = argv[2];
	if (!host && getenv("NP_JOIN_STATUS"))
	{
		std::string l = getenv("NP_JOIN_STATUS");
		for (size_t at = 0; at < l.size(); )
		{
			size_t comma = l.find(',', at);
			std::string item = l.substr(at, comma == std::string::npos ? std::string::npos : comma - at);
			size_t eq = item.find('=');
			if (eq != std::string::npos) status_ovr[item.substr(0, eq)] = (uint32_t)atoi(item.c_str() + eq + 1);
			at = comma == std::string::npos ? l.size() : comma + 1;
		}
	}
	// NP_OSD=1: netplay.ini says mode=off, the OSD "Netplay" option picks host/join
	bool osd = getenv("NP_OSD") != nullptr;
	if (getenv("NP_AO486_NET_OFF")) ao486_net = 0;
	if (osd && !arcade) osd_netplay = host ? 2 : 3;   // arcade: set after the MRA, below
	uint32_t want = (uint32_t)atoi(argv[3]);

	// NP_SERVER=host:port key: a netplay-server lobby. The host loads a game the
	// server hands out (games/NES/_Netplay/Server games); the join picks the
	// host's room in games/NES/_Netplay/Rooms with mode=off in netplay.ini, or
	// with NP_AUTOJOIN loads the same game in Join mode (oldest room with it).
	// NP_DIRECT=no: no hole punching, everything through the server.
	const char *server = getenv("NP_SERVER");
	const char *key = getenv("NP_KEY");
	bool autojoin = getenv("NP_AUTOJOIN") != nullptr;
	FILE *f = fopen(getFullPath("netplay.ini"), "w");
	const char *mode = osd ? "off" : host ? "host" : (server && !autojoin) ? "off" : "join";
	fprintf(f, "; test\n[netplay]\nmode = %s ; comment\npeer=%s\nport=47845\ndelay=3\n",
	        mode, host || server ? "" : "127.0.0.1");
	if (server)
		fprintf(f, "server=%s\nkey=%s\nname=%s\ndirect=%s\n", server, key ? key : "",
		        getenv("NP_NAME") ? getenv("NP_NAME") : host ? "P\xc3\xa4r/../Host" : "Join\tor",
		        getenv("NP_DIRECT") ? getenv("NP_DIRECT") : "yes");
	fclose(f);

	plain = getenv("NP_PLAIN") != nullptr;
	if (plain) return run_plain(ext);
	if (arcade) return run_arcade(host, osd, want);
	if (gba) return run_gba(host);
	if (ao486) return run_ao486(host);
	if (neogeo) return run_neogeo(host, want);

	std::string game = std::string("game") + ext;
	if (server)
	{
		// no games/<core> folder here: netplay_start() must create it (a core
		// never used before)
		game = std::string("games/") + sysdir + "/_Netplay/Server games/game" + ext;
		// NP_SAV: the same battery save on both sides, under the game's name. A
		// join from Rooms must look for it there too, or the host refuses it.
		if (getenv("NP_SAV"))
		{
			std::string sv = getFullPath("saves");
			mkdir(sv.c_str(), 0755);
			sv += std::string("/") + sysdir;
			mkdir(sv.c_str(), 0755);
			// two games: the .sav is gb2's game's, whichever file a join loads
			FILE *s = fopen((sv + (two ? "/game2.sav" : "/game.sav")).c_str(), "wb");
			for (int i = 0; i < 8192; i++) fputc((i * 13) & 0xFF, s);
			fclose(s);
		}
	}
	else make_rom(getFullPath(game.c_str()));
	std::string game2 = std::string("game2") + ext;
	if (two && server) game2 = std::string("games/") + sysdir + "/_Netplay/Server games/game2" + ext;
	else if (two) make_rom(getFullPath(game2.c_str()), 1);

	fpga = new FakeFpga(host ? 0 : 1, gb2p ? SYS_GB2P : snes ? SYS_SNES : SYS_NES);
	if (gb2p)
	{
		// a boot ROM Main remembers (GAMEBOY2P.f4) loads before netplay_start()
		// NP_BOOTSALT=n: another boot ROM here (the handshake must refuse it)
		make_rom(getFullPath("cgb_boot.bin"), getenv("NP_BOOTSALT") ? atoi(getenv("NP_BOOTSALT")) : 4);
		netplay_note_file("cgb_boot.bin", 4, 0);
	}
	bool mm = server && getenv("NP_MATCHMAKER");
	if (mm)
	{
		// the pick loads the core: Main starts again with the MGL as its path
		std::string mgl;
		if (!menu_pick(host, &mgl)) return 1;
		netplay_stop();
		menu_mode = false;
		rbf_path = getFullPath(mgl.c_str());
		go_load_expected = true;
	}
	netplay_start();
	if (server && !mm)                         // wait for the download
	{
		uint64_t t = now_ms();
		struct stat st;
		auto missing = [&] { return stat(getFullPath(game.c_str()), &st) || (two && stat(getFullPath(game2.c_str()), &st)); };
		while (missing() && now_ms() - t < 10000) { netplay_poll(); usleep(10000); }
		if (missing()) { printf("[harness] no game from the server\n"); return 1; }
		netplay_poll();
	}
	if (server && !host && !autojoin && !mm)   // pick the host's room
	{
		std::string rooms = std::string(getFullPath((std::string("games/") + sysdir + "/_Netplay/Rooms").c_str()));
		std::string pick;
		for (uint64_t t = now_ms(); pick.empty() && now_ms() - t < 15000; usleep(10000))
		{
			netplay_poll();
			// Rooms/<name> - <game>/<game>.nes
			if (DIR *d = opendir(rooms.c_str()))
			{
				while (dirent *e = readdir(d))
				{
					if (e->d_name[0] == '.') continue;
					std::string sub = rooms + "/" + e->d_name;
					if (DIR *g = opendir(sub.c_str()))
					{
						while (dirent *x = readdir(g))
						{
							size_t l = strlen(x->d_name), el = strlen(ext);
							if (l > el && !strcmp(x->d_name + l - el, ext)) pick = std::string(e->d_name) + "/" + x->d_name;
						}
						closedir(g);
					}
				}
				closedir(d);
			}
		}
		if (pick.empty()) { printf("[harness] no room in the lobby\n"); return 1; }
		// two games: wait until both files are in the room's folder
		for (uint64_t t = now_ms(); two && now_ms() - t < 5000; usleep(10000))
		{
			netplay_poll();
			std::string dir = rooms + "/" + pick.substr(0, pick.rfind('/'));
			int n = 0;
			if (DIR *g = opendir(dir.c_str())) { while (dirent *x = readdir(g)) if (x->d_name[0] != '.') n++; closedir(g); }
			if (n >= 2) break;
		}
		printf("[harness] room file: %s\n", pick.c_str());
		game = std::string("games/") + sysdir + "/_Netplay/Rooms/" + pick;
	}
	if (gb2p)
	{
		// boot ROMs: core load (boot1.rom, index 0x40) and the OSD's DMG boot (5)
		make_rom(getFullPath("boot1.rom"), 5);
		make_rom(getFullPath("dmg_boot.bin"), 6);
		netplay_note_file("boot1.rom", 0x40, 0);
		netplay_note_file("dmg_boot.bin", 5, 0);
	}
	netplay_note_file("palette.pal", 3, 0);    // a custom palette must not start a session
	if (gb2p) status6 = 0;
	// the index byte Main sends: slot 1, extension number in bits 7:6 (GB2P "GBCGB BIN": .gb = 1)
	if (!mm) netplay_note_file(game.c_str(), gb2p ? 0x41 : 1, 1);   // (the pick's Main loads it)
	// two games: game 2 into gb2; a join from a room loads only one file of it
	bool from_room = server && !host && !autojoin;
	if (two && !from_room)
	{
		status6 = 1;
		netplay_note_file(game2.c_str(), 0x41, 1);
	}
	uint32_t status6_user = status6;

	uint64_t t0 = now_ms();
	uint64_t wait_ms = getenv("NP_WAIT_MS") ? strtoull(getenv("NP_WAIT_MS"), nullptr, 10) : 60000;   // NP_WAIT_MS: a hand test
	while (fpga->frame < want && now_ms() - t0 < wait_ms)
	{
		fpga->step(now_ms());
		netplay_poll();
		usleep(500);
	}
	// Keep going a moment: stopping sends BYE, and the other side may still be
	// a frame or two short of the target.
	uint32_t reached = fpga->frame;
	for (uint64_t t = now_ms(); now_ms() - t < 500; usleep(500)) { fpga->step(now_ms()); netplay_poll(); }
	netplay_stop();

	uint64_t digest = 1469598103934665603ULL;
	uint32_t n = 0;
	for (auto &p : fpga->seen)
	{
		if (n++ >= want) break;                // the same frames on both sides
		digest = (digest ^ p.first) * 1099511628211ULL;
		digest = (digest ^ p.second) * 1099511628211ULL;
	}
	int want_reloads = two ? 2 : 1;
	bool gb_ok = true;
	if (gb2p)
	{
		// the reloads: game 1 with [6]=0, game 2 with [6]=1 and the .sav, [6] restored
		std::string expect = two ? "game.gb:0:0,game2.gb:1:1" : "game.gb:0:1";
		if (loads != expect) { printf("[harness] reloads %s, expected %s\n", loads.c_str(), expect.c_str()); gb_ok = false; }
		if (status6 != status6_user) { printf("[harness] [6] not restored\n"); gb_ok = false; }
		if (fpga->join != !host) { printf("[harness] CTRL[2] %d on the %s\n", fpga->join, host ? "host" : "join"); gb_ok = false; }
		// the timestamp joins the digest: both sides must send the host's
		digest = (digest ^ timestamp) * 1099511628211ULL;
	}
	if (mm && go_load_expected) { printf("[harness] the pick never loaded the game\n"); gb_ok = false; }
	printf("RESULT frames=%u stalls=%u reloads=%d timestamp=%u digest=%016llx\n", reached, fpga->stalls, reloads, timestamp, (unsigned long long)digest);
	return (reached >= want && reloads == want_reloads && gb_ok) ? 0 : 1;
}
