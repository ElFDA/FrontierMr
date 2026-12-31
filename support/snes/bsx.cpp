// Satellaview: Main feeds the SNES core's receiver (rtl/chip/BSX/BSX_BS.vhd).
//
// When a BS-X game (a .bs file, or bsx_bios.rom itself) is loaded, Main turns
// the core's feed on: every channel except the time is then served from the
// same BSXhhhh-N.bin packet files Snes9x and bsnes-plus read. Where they
// come from (netplay.ini bsx=):
//   server (the default with server=): the netplay server's broadcast
//     (bsx_net.cpp); a SatData folder until the server has answered
//   sd: a SatData folder with a channel map (BSX0124-0.bin), first found of
//     <folder of the loaded file>/SatData and games/SNES/SatData
//   off: none
// With none of them the core keeps its small built-in broadcast.
// Which frames go where is decided by BsxFeed (bsx_feed.cpp); this file only
// talks to the core: the state over hps_ext (BSX_GET/BSX_SET), the frames as
// downloads with index 5 during play (as the MSU audio).
#include <stdio.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <string>
#include "../../file_io.h"
#include "../../user_io.h"
#include "../../spi.h"
#include "../../hardware.h"
#include "snes.h"
#include "bsx_feed.h"
#include "bsx_net.h"
#include "bsx_radio.h"
#include "bsx_program.h"
#include "../netplay/netplay.h"
#include "../../menu.h"

#define BSX_GET 0x50
#define BSX_SET 0x51
#define BSX_INDEX 5

static BsxFeed *feed;
static BsxNet *net;
static BsxProgramGet *prog;    // a program of the broadcast list being fetched (bsx_program.cpp)
static std::string prog_id;    // its id
static std::string prog_game;  // its folder (the room index's game, _ for spaces)
// a program booked (picked before its time, in a building or Home's "Receive
// Program"): fetched when the broadcast's clock comes to its start
// and as long as the BS-X runs
static std::string booked_id, booked_game;
static long long booked_at;    // its start (unix ms, the server's clock)
static std::string net_host, net_key;   // the server the broadcast comes from
static uint16_t net_port;
static unsigned long prog_shown;        // when its progress was last shown
static BsxRadio *radio;        // the server's radio through the MSU-1 (bsx_radio.cpp)
static bool from_net;          // the feed reads the server's broadcast
static uint16_t last_ch;       // stream 1's channel at the last poll (the matchmaker)
static std::string satdir;
static uint64_t next_poll;

// debug log (/tmp/bsx.log, line buffered) when /media/fat/bsx_debug exists:
// channel changes, the packets of download channels, the feed's state and
// the broadcast versions
static FILE *dbg()
{
	static FILE *f;
	static int on = -1;
	if (on < 0) on = access("/media/fat/bsx_debug", F_OK) == 0;
	if (on && !f) {
		f = fopen("/tmp/bsx.log", "a");
		if (f) setvbuf(f, nullptr, _IOLBF, 0);
	}
	return f;
}
#define DBG(...) do { if (FILE *f_ = dbg()) { fprintf(f_, "%llu ", (unsigned long long)(now_us() / 1000)); fprintf(f_, __VA_ARGS__); fputc('\n', f_); } } while (0)

static uint64_t now_us()
{
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (uint64_t)ts.tv_sec * 1000000ULL + ts.tv_nsec / 1000;
}

static bool read_file(const std::string &path, std::vector<uint8_t> &out)
{
	fileTYPE f = {};
	if (!FileOpen(&f, path.c_str(), 1)) return false;
	out.resize(f.size);
	bool ok = !f.size || FileReadAdv(&f, out.data(), f.size) == (int)f.size;
	FileClose(&f);
	return ok;
}

// zelda_turbo: while the Zelda world plays (stream 1 on its live channel), the
// core's CPU Speed (status bit 4) is Turbo: the game, its other players and the
// packets together are more than the SNES's own CPU does in a frame (with
// soldiers about, every second frame had no time for the others). As the player
// had it when Zelda is left; changed in the OSD meanwhile, it stays so.
static void zelda_turbo(bool on)
{
	static bool is = false;
	static uint32_t before;
	if (on == is) return;
	is = on;
	if (on) before = user_io_status_get("[4]");
	else if (!user_io_status_get("[4]")) return;   // (turned off in the OSD)
	user_io_status_set("[4]", on ? 1 : before);
	printf("BS-X: the Zelda world %s: CPU Speed %s\n", on ? "starts" : "is left", on || before ? "Turbo" : "Normal");
}

static void set_feed(int on)
{
	spi_uio_cmd_cont(BSX_SET);
	spi_w(on ? 1 : 0);
	DisableIO();
}

static bool is_bsx(const char *name)
{
	const char *ext = strrchr(name, '.');
	if (ext && !strcasecmp(ext, ".bs")) return true;
	// bsx_bios.rom loaded on its own: its header says so (snes.cpp does the same)
	fileTYPE f = {};
	if (!FileOpen(&f, name, 1)) return false;
	char hdr[21] = {};
	uint32_t at = 0x7FC0 + ((f.size & 0x3FF) == 0x200 ? 0x200 : 0);
	bool yes = f.size > at + 21 && FileSeek(&f, at, SEEK_SET) && FileReadAdv(&f, hdr, 21) == 21 &&
	           !memcmp(hdr, "Satellaview BS-X     ", 21);
	FileClose(&f);
	return yes;
}

static unsigned long radio_asked;   // GetTimer of the core's last sector request
static bool radio_quiet;            // the radio plays: the town's own music is off (quiet_town)

// quiet_town: the town status (channel $0123, packet 0) with the town's
// music set to sound effects only (byte 7 bits 5-4 = 1) and the town id
// changed (byte 1), so the BIOS reads it again; back as it was when the radio
// stops (the server's id again). The directory id (byte 2) stays.
// Bits 3-0, which the BIOS does not read, say so to the Zelda pack: bit 3 set,
// bits 1-0 the server's music (radio.s radio_town: Kakariko keeps its song).
static void quiet_town(std::vector<uint8_t> &out)
{
	const size_t at = 10;               // the packet's header
	if (out.size() < at + 8) return;
	out[at + 1] ^= 0x80;
	out[at + 7] = (out[at + 7] & 0xC0) | 0x18 | ((out[at + 7] >> 4) & 3);
}

bool snes_bsx_radio_on() { return radio != nullptr; }

bool snes_bsx_radio_tune(uint32_t track)
{
	if (!radio || !BsxRadio::is_radio(track)) {
		if (radio) radio->stop();
		return false;
	}
	radio->tune(track & 0xFF);
	radio_asked = GetTimer(0);
	return true;
}

void snes_bsx_radio_sector(uint8_t *buf)
{
	radio_asked = GetTimer(0);
	if (radio) radio->sector(buf);
	else memset(buf, 0, 1024);
}

void snes_bsx_init(const char *name)
{
	DBG("init %s", name ? name : "-");
	zelda_turbo(false);
	// a game loaded while a program was being fetched: that one is not started
	// (what it has fetched stays for next time)
	booked_id.clear();   // (a booking is for the BS-X that runs)
	delete prog;
	prog = nullptr;
	delete feed;
	feed = nullptr;
	delete net;
	net = nullptr;
	delete radio;
	radio = nullptr;
	from_net = false;
	last_ch = 0;
	satdir.clear();
	if (!name || !is_bsx(name)) {
		set_feed(0);
		return;
	}

	std::string host, key, player;
	uint16_t port = 0;
	int src = netplay_bsx_source(&host, &port, &key, &player);
	if (!src) {
		printf("BS-X: bsx=off in netplay.ini, the core's own broadcast\n");
		set_feed(0);
		return;
	}
	if (src == 2) {
		printf("BS-X: asking the server %s:%u for its broadcast\n", host.c_str(), port);
		net = new BsxNet(host, port, key, 30000, player);
		radio = new BsxRadio(host, port, key);
		net_host = host;
		net_port = port;
		net_key = key;
	}

	std::string dirs[2];
	const char *slash = strrchr(name, '/');
	dirs[0] = (slash ? std::string(name, slash - name) : std::string(".")) + "/SatData";
	dirs[1] = std::string(HomeDir()) + "/SatData";
	for (auto &d : dirs) {
		if (FileExists((d + "/BSX0124-0.bin").c_str(), 0)) {
			satdir = d;
			break;
		}
	}
	if (satdir.empty()) {
		printf("BS-X: no SatData (BSX0124-0.bin in %s or %s), the core's own broadcast%s\n",
		       dirs[0].c_str(), dirs[1].c_str(), net ? " until the server answers" : "");
		set_feed(0);
		return;
	}

	std::string dir = satdir;
	feed = new BsxFeed([dir](uint16_t lci, int n, std::vector<uint8_t> &out) {
		char file[32];
		snprintf(file, sizeof(file), "/BSX%04X-%d.bin", lci, n);
		return read_file(dir + file, out);
	});
	next_poll = 0;
	printf("BS-X: broadcast from %s\n", satdir.c_str());
	set_feed(1);
}

// The matchmaker: the BIOS tuned the channel of a room's file
// ("download" in the rooms list). Only rooms in the server's index and in this
// core's lobby (_Netplay/Rooms) are joined; the room file loads as if picked
// in the OSD, and netplay joins. Returns true when a game load was started
// (bsx state is gone then: snes_bsx_init ran for the new game).
static bool matchmaker(uint16_t ch)
{
	std::vector<uint8_t> idx;
	if (!net || !ch || !net->file(BSX_LCI_ROOMS, 0, idx)) return false;
	BsxRooms rooms = bsx_room_index(std::string(idx.begin(), idx.end()));
	auto it = rooms.find(ch);
	if (it == rooms.end()) return false;
	const BsxRoom &r = it->second;
	char msg[160];
	bool snes = !strcasecmp(r.core.c_str(), "SNES");
	std::string path;
	if (r.id == "play")
	{
		// a program of the broadcast list (SPEC 16.8): fetched into Programs on
		// the SD card on its own thread; snes_bsx_poll loads it when it is there
		if (!snes || net_host.empty()) return false;
		if (prog && prog_id == r.md5 && prog->state() == BsxProgramGet::RUNNING) return false;   // (picked again: it goes on)
		delete prog;
		prog_id = r.md5;
		prog_game = r.game;
		prog = new BsxProgramGet(net_host, net_port, net_key, r.md5, getFullPath(HomeDir()), netplay_bsx_keep());
		prog_shown = 0;
		printf("BS-X: getting the program %s (%s)\n", r.md5.c_str(), r.game.c_str());
		Info("Getting the program...", 2000);
		return false;
	}
	if (r.id == "game")
	{
		// a server game: in this core from its lobby, or another core started for it
		if (snes)
		{
			if (!netplay_server_game(r.md5, &path))
			{
				Info("The game is not here yet:\ntry again in a moment.", 3000);
				return false;
			}
			printf("BS-X: hosting the server game %s\n", path.c_str());
			Info("You host it:\nothers join from the rooms list.", 3000);
			netplay_set_host();
			user_io_file_tx(path.c_str(), 1, 0, 0, 0);
			return true;
		}
		snprintf(msg, sizeof(msg), "Starting the %s core...", r.core.c_str());
		Info(msg, 2000);
		if (netplay_start_core(r.core, "game", r.md5)) return true;
		snprintf(msg, sizeof(msg), "No %s netplay core\nin Netplay > Cores.", r.core.c_str());
		Info(msg, 4000);
		return false;
	}
	if (!snes)
	{
		// a room of another core: that core started, and it joins
		snprintf(msg, sizeof(msg), "Starting the %s core to join...", r.core.c_str());
		Info(msg, 2000);
		if (netplay_start_core(r.core, "room", r.id)) return true;
		snprintf(msg, sizeof(msg), "That room is a %s game:\njoin it from the %s netplay core.", r.core.c_str(), r.core.c_str());
		Info(msg, 4000);
		return false;
	}
	if (!netplay_room_file(r.id, &path))
	{
		Info("That room is gone.", 3000);
		return false;
	}
	printf("BS-X: joining room %s (%s)\n", r.id.c_str(), path.c_str());
	snprintf(msg, sizeof(msg), "Joining the room...");
	Info(msg, 2000);
	user_io_file_tx(path.c_str(), 1, 0, 0, 0);
	return true;
}

// bsx_program_poll: a program being fetched: its progress now and then, and
// once its start is there its game loaded (netplay off: one player); the
// program goes on fetching while it plays (bsx_program_play: snes.cpp takes
// its .msu and tracks from it). True when that load was started.
static bool bsx_program_poll()
{
	if (!prog) return false;
	char msg[200];
	switch (prog->state())
	{
	case BsxProgramGet::RUNNING:
		if (!prog_shown || CheckTimer(prog_shown))
		{
			uint64_t d = prog->head_done() >> 20, t = prog->need() >> 20;
			std::string title = prog->title().substr(0, 28);
			if (prog->need()) snprintf(msg, sizeof(msg), "Getting %s\n%llu of %llu MB", title.c_str(), (unsigned long long)d, (unsigned long long)t);
			else snprintf(msg, sizeof(msg), "Getting the program...");
			Info(msg, 1500);
			prog_shown = GetTimer(1000);
		}
		return false;
	case BsxProgramGet::FAILED:
		printf("BS-X: the program: %s\n", prog->message().c_str());
		if (prog->on_at() > 0)
		{
			// off the air now, on later: booked, started then
			booked_id = prog_id;
			booked_game = prog_game;
			booked_at = prog->on_at();
			std::string name = booked_game;
			for (auto &c : name) if (c == '_') c = ' ';
			std::string m = prog->message();   // "That program is off the air now:\non Thu 23:52."
			size_t k = m.find(":\n");
			std::string msg = "Booked: " + name.substr(0, 28) + "\n" + (k == std::string::npos ? std::string() : m.substr(k + 2) + "\n") +
			                  "It starts by itself then\n(keep the BS-X on).";
			printf("BS-X: booked %s for %lld\n", booked_id.c_str(), booked_at);
			Info(msg.c_str(), 6000);
			break;
		}
		Info(prog->message().c_str(), 5000);
		break;
	case BsxProgramGet::READY:
	case BsxProgramGet::DONE:
	{
		std::string path = prog->game_path();
		printf("BS-X: the program's start is here (%llu of %llu MB), loading %s\n", (unsigned long long)(prog->done() >> 20),
		       (unsigned long long)(prog->total() >> 20), path.c_str());
		bsx_program_play(prog);   // (it goes on: snes_msu_init finds it for this game)
		prog = nullptr;
		netplay_set_off();
		// with its save, as a game picked in the OSD: a .bs gets the BIOS's
		// record with the player's name (SPEC 16.7: the BIOS never asks), a
		// game with battery RAM keeps it
		user_io_file_tx(path.c_str(), 1, 1, 0, 0);   // (snes_bsx_init: the BS-X state is gone now)
		return true;
	}
	}
	delete prog;
	prog = nullptr;
	return false;
}

bool snes_bsx_rtc(time_t now, struct tm *tm)
{
	long long skew;
	int off;
	unsigned serial;
	if (!net || !net->clock(&skew, &off, &serial)) return false;
	bsx_clock_tm(now, skew, off, tm);
	return true;
}

// the booked program's time: its fetch starts (the server's clock when known)
static void bsx_booked_poll()
{
	if (booked_id.empty() || prog || net_host.empty()) return;
	long long now = (long long)time(nullptr) * 1000, skew;
	int off;
	unsigned serial;
	if (net && net->clock(&skew, &off, &serial)) now += skew;
	if (now < booked_at) return;
	printf("BS-X: the booked program %s is on: getting it\n", booked_id.c_str());
	prog_id = booked_id;
	prog_game = booked_game;
	prog = new BsxProgramGet(net_host, net_port, net_key, booked_id, getFullPath(HomeDir()), netplay_bsx_keep());
	prog_shown = 0;
	booked_id.clear();
	Info("The booked program is on:\ngetting it...", 3000);
}

void snes_bsx_poll()
{
	bsx_booked_poll();
	// the broadcast's clock known or moved: the core's RTC at once (else the
	// next minute's)
	{
		static unsigned clock_seen;
		long long skew;
		int off;
		unsigned serial;
		if (net && net->clock(&skew, &off, &serial) && serial != clock_seen)
		{
			clock_seen = serial;
			user_io_send_rtc(3);
		}
	}
	if (bsx_program_poll()) return;   // (its game is loading: the BS-X state is gone)
	// the town's music off while the radio plays (asked within 2 s, sound coming:
// a station off the air gives the town its music back)
	{
		bool q = radio && radio->station() && !CheckTimer(radio_asked + 2000) && radio->live();
		if (q != radio_quiet) {
			radio_quiet = q;
			printf("BS-X radio: the town's music %s\n", q ? "off" : "on");
			if (feed) feed->kick(0);
		}
	}
	// the MSU-1 stopped asking (the viewer's X, another track): the stream ends
	if (radio && radio->station() && CheckTimer(radio_asked + 10000)) {
		printf("BS-X radio: off (%u sectors short)\n", radio->short_sectors());
		radio->stop();
	}
	// the server's first broadcast: from now on the feed reads it
	if (net && !from_net && net->version()) {
		delete feed;
		BsxNet *n = net;
		feed = new BsxFeed([n](uint16_t lci, int i, std::vector<uint8_t> &out) {
			// the music player's channel $3F50: Main's own, the
			// radio's place, song and sound now, made each time it is read
			if (lci == 0x3F50) {
				if (i || !radio) return false;
				BsxRadio::Now now;
				radio->now(&now);
				out = BsxRadio::packet(radio->station(), now);
				return true;
			}
			// $3F51-$3F60: the tracker's rows, channels 4 at a time (Main's own)
			if (lci >= 0x3F51 && lci < 0x3F51 + BsxRadio::ROWS_GROUPS) {
				if (i || !radio) return false;
				BsxRadio::Now now;
				radio->now(&now);
				out = radio->rows_packet(lci - 0x3F51, now);
				return true;
			}
			if (n->file(lci, i, out)) {
				if (lci == 0x0123 && i == 0 && radio_quiet) quiet_town(out);
				return true;
			}
			if (i == 0) n->want(lci);   // a program's fast channel: fetched now (BsxNet ignores others)
			return false;
		});
		from_net = true;
		next_poll = 0;
		printf("BS-X: broadcast from the server\n");
		set_feed(1);
	}
	if (!feed) return;
	if (net) {
		static uint32_t last_v;
		if (net->version() != last_v) { last_v = net->version(); DBG("broadcast version %u", last_v); }
		static unsigned last_fetched;
		if (from_net && net->fetched() != last_fetched)
		{
			last_fetched = net->fetched();
			DBG("fast channel fetched (%u so far)", last_fetched);
			feed->kick(1);
		}
	}
	uint64_t now = now_us();
	if (now < next_poll) return;
	next_poll = now + 2000;

	spi_uio_cmd_cont(BSX_GET);
	uint16_t w1 = spi_w(0), w2 = spi_w(0), w3 = spi_w(0), w4 = spi_w(0);
	DisableIO();

	BsxCoreState st;
	st.ch[0] = w1 & 0x3FFF; st.gen[0] = w2 >> 8; st.free[0] = w2 & 0xFF;
	st.ch[1] = w3 & 0x3FFF; st.gen[1] = w4 >> 8; st.free[1] = w4 & 0xFF;
	{
		static uint16_t lch[2] = {0xFFFF, 0xFFFF};
		static uint8_t lgen[2];
		for (int s = 0; s < 2; s++)
			if (st.ch[s] != lch[s] || st.gen[s] != lgen[s]) {
				DBG("stream %d channel %04X gen %u free %u", s + 1, st.ch[s], st.gen[s], st.free[s]);
				lch[s] = st.ch[s];
				lgen[s] = st.gen[s];
			}
	}
	zelda_turbo(from_net && st.ch[0] == BsxFeed::LIVE_CH);
	if (!(w1 & 0x8000)) { DBG("feed was off (core reset?): on again"); set_feed(1); }   // the core was reloaded under us: on again
	// a poll's or quiz's answer: the program tuned stream 2 to its channel
	// (each tune counts: the generation changes)
	{
		static uint8_t vote_gen;
		static bool vote_seen;
		static unsigned missed;
		if (net && BsxNet::vote_channel(st.ch[1]) && (!vote_seen || st.gen[1] != vote_gen))
		{
			DBG("answer channel %04X", st.ch[1]);
			net->vote(st.ch[1]);
		}
		// tunes between two looks (the main loop was held up longer than a
		// program keeps a channel): an answer among them never reached the
		// server, so the log says so instead of losing it silently (a real-time
		// program tunes every two frames; the 8-bit generation cannot count
		// past 255 missed; a core reset starts it anew, not counted)
		uint8_t step = st.gen[1] - vote_gen;
		if (net && vote_seen && step > 1 && (w1 & 0x8000))
		{
			missed += step - 1;
			printf("BS-X: stream 2 was tuned %u times between two looks: an answer among them may be lost (%u so far)\n", step - 1u, missed);
		}
		vote_seen = true;
		vote_gen = st.gen[1];
	}
	if (from_net && st.ch[0] != last_ch)
	{
		last_ch = st.ch[0];
		if (matchmaker(last_ch)) return;   // a game load started: nothing here is valid any more
	}

	// the broadcast's pace: PACE frames a second per stream. Filled as fast as
	// the BIOS read (or at 1000 a second), a downloaded program often never
	// started on the MiSTer: the BIOS hung in its sound handshake before it
	// ($FE to the APU, waiting for $BBAA at $80:BC99) and showed no
	// "Receiving" animation; at 200 a second it starts every time (2026-11-22)
	static const double PACE = 200;
	static uint64_t paced_at;
	static double budget[2];
	double add = paced_at ? (double)(now - paced_at) * PACE / 1000000.0 : 0;
	paced_at = now;
	for (int s = 0; s < 2; s++) {
		budget[s] += add;
		if (budget[s] > 16) budget[s] = 16;
		int allow = (int)budget[s];
		// a running program's fast channels: either stream on $3000-$3FFE
		// gets frames as fast as it reads (the pace only matters before a
		// program starts, and the BIOS's own channels are below $3000; the
		// Zelda BIOS reads its live channel $3F4F on stream 1 and sends on
		// stream 2). $3000-$3EFF: pictures fetched from the server
		// (BsxNet::want), $3F00-$3FFE: fixed tests and live channels
		bool fast = st.ch[s] >= 0x3000 && st.ch[s] <= 0x3FFE;
		if (fast) allow = BsxFeed::SLOTS;
		if (allow <= 0) continue;
		std::vector<uint8_t> b = feed->poll(st, s, now, allow);
		if (b.size() >= 2 && !fast) budget[s] -= (double)((b.size() - 2) / 23);
		if (b.size() < 2) continue;
		// byte 0 stream, byte 1 generation: the first 16-bit word {generation, stream} (SNES.sv)
		if (st.ch[s] >= 0x0125) {
			unsigned n = (unsigned)(b.size() - 2) / 23;
			DBG("stream %d channel %04X file %d: %u frames (status %02X..%02X), free %u", s + 1, st.ch[s],
			    feed->file_index(s), n, b[2], b[2 + (n - 1) * 23], st.free[s]);
		}
		if (b.size() & 1) b.push_back(0xFF);   // a part of a frame at the end is dropped by the core
		user_io_set_index(BSX_INDEX);
		user_io_set_download(1);
		user_io_file_tx_data(b.data(), b.size());
		user_io_set_download(0);
	}
}
