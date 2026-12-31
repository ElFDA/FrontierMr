// T3x (SPEC 16.8): Main's fetch of a broadcast list program
// (support/snes/bsx_program.cpp). The manifest and the folder name; with
// NP_BSX_SERVER (a netplay-server binary) against the real server: a program
// fetched whole into Programs/<title>/ in writes of a megabyte, fetched again
// only when a file changed, a cut download going on from its .part with
// Range, an unknown program, a wrong key, off the air, and stopping quickly;
// streamed: its game READY once the
// game file and the .msu's first 16 MB are there, a track the core asks for
// fetched before the rest of the .msu, the .msu in a DDR3 stand-in as it
// comes (zeros where it is not yet, the core's 8 MB gap at 0x22000000 left
// alone), and from the card the second time; a broadcast (not kept): nothing
// on the card, the game file in RAM, a track streamed into memory with seeks,
// its cap, its start and loop point kept.
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>
#include <chrono>
#include <fstream>
#include <functional>
#include <sstream>
#include <string>
#include <thread>
#include <vector>
#include "../../snes/bsx_program.h"
#include "../http_req.h"

static int checks, failed;
#define CHECK(c, ...) do { checks++; if (!(c)) { failed++; printf("FAIL: "); printf(__VA_ARGS__); printf("\n"); } } while (0)

static std::string read_file(const std::string &path)
{
	std::ifstream f(path, std::ios::binary);
	std::stringstream s;
	s << f.rdbuf();
	return s.str();
}

static void write_file(const std::string &path, const std::string &data)
{
	std::ofstream f(path, std::ios::binary);
	f << data;
}

static std::string noise(size_t n, unsigned seed)
{
	std::string s(n, 0);
	for (size_t i = 0; i < n; i++) { seed = seed * 1103515245 + 12345; s[i] = (char)(seed >> 16); }
	return s;
}

static void test_manifest()
{
	BsxProgramManifest m;
	std::string good = "NPP1\ntitle\tBS Zelda: week 1\nfile\tZelda 1.smc\t4194816\t400200-6b1a\n"
	                   "file\tZelda 1.msu\t10\ta-1\nfile\tZelda 1-1.pcm\t20\tb-2\n";
	CHECK(bsx_program_manifest(good, &m) && m.title == "BS Zelda: week 1" && m.files.size() == 3 &&
	      m.files[0].name == "Zelda 1.smc" && m.files[0].size == 4194816 && m.files[0].tag == "400200-6b1a", "manifest: good");
	CHECK(bsx_program_manifest("NPP1\r\nfile\tA.BS\t5\tx\r\n", &m) && m.files.size() == 1 && m.title.empty(), "manifest: CRLF, no title");
	const char *bad[] = {
		"NPP2\nfile\ta.bs\t1\tx\n",                         // not ours
		"NPP1\ntitle\tnothing\n",                             // no files
		"NPP1\nfile\ta.msu\t1\tx\n",                          // the game first
		"NPP1\nfile\ta.bs\t1\tx\nfile\tb.txt\t1\tx\n",        // only .msu and .pcm after it
		"NPP1\nfile\t../a.bs\t1\tx\n",                        // a path
		"NPP1\nfile\tdir/a.bs\t1\tx\n",
		"NPP1\nfile\t.hidden.bs\t1\tx\n",
		"NPP1\nfile\ta:b.bs\t1\tx\n",                         // FAT refuses it
		"NPP1\nfile\ta.bs\t-1\tx\n",                          // the size
		"NPP1\nfile\ta.bs\t1\tx y\n",                         // the tag
		"NPP1\nfile\ta.bs\t1\n",                              // a field short
		"",
	};
	for (const char *b : bad) CHECK(!bsx_program_manifest(b, &m), "manifest: refused %s", b);
	std::string many = "NPP1\nfile\ta.bs\t1\tx\n";
	for (int i = 0; i < 300; i++) many += "file\ta-" + std::to_string(i) + ".pcm\t1\tx\n";
	CHECK(!bsx_program_manifest(many, &m), "manifest: more than 256 files");

	CHECK(bsx_program_folder("BS Zelda: week 1") == "BS Zelda  week 1", "folder: %s", bsx_program_folder("BS Zelda: week 1").c_str());
	CHECK(bsx_program_folder(" a/b\\c*?.. ") == "a b c", "folder: %s", bsx_program_folder(" a/b\\c*?.. ").c_str());
	CHECK(bsx_program_folder("") == "Program" && bsx_program_folder("...") == "Program", "folder: empty");
	std::string long_title(70, 'x');
	long_title.replace(59, 2, "\xc3\xa5");   // a letter of two bytes across the 60th
	std::string f = bsx_program_folder(long_title);
	CHECK(f.size() == 59, "folder: cut at a whole letter (%zu)", f.size());
}

static pid_t run_server(const char *bin, const std::string &ini)
{
	pid_t pid = fork();
	if (pid == 0)
	{
		if (!freopen("/dev/null", "w", stdout) || !freopen("/dev/null", "w", stderr)) _exit(126);
		execl(bin, bin, "-config", ini.c_str(), (char *)nullptr);
		_exit(127);
	}
	return pid;
}

static BsxProgramGet::State wait_done(BsxProgramGet &g, int ms)
{
	for (int t = 0; t < ms && (g.state() == BsxProgramGet::RUNNING || g.state() == BsxProgramGet::READY); t += 20)
		std::this_thread::sleep_for(std::chrono::milliseconds(20));
	return g.state();
}

static bool wait_for(const std::function<bool()> &c, int ms)
{
	for (int t = 0; t < ms && !c(); t += 10) std::this_thread::sleep_for(std::chrono::milliseconds(10));
	return c();
}

static std::string md5_of(const std::string &path)
{
	std::string cmd = "md5sum '" + path + "'";
	FILE *p = popen(cmd.c_str(), "r");
	char buf[64] = {};
	if (p) { if (!fgets(buf, 33, p)) buf[0] = 0; pclose(p); }
	return std::string(buf, strnlen(buf, 32));
}

// a streamed program: a .msu larger than the start, two tracks
static void test_stream(const std::string &dir, const std::string &games, uint16_t port)
{
	const uint64_t MSU = 40u << 20;
	std::string prog = dir + "/bsx/programs/Stream";
	mkdir(prog.c_str(), 0755);
	std::vector<std::pair<std::string, std::string>> files = {
		{ "Stream.sfc", noise(200000, 11) }, { "Stream.msu", noise(MSU, 12) },
		{ "Stream-1.pcm", noise(3u << 20, 13) }, { "Stream-2.pcm", noise(600000, 14) } };
	for (auto &f : files) write_file(prog + "/" + f.first, f.second);
	std::string id = md5_of(prog + "/Stream.sfc"), local = games + "/Programs/Stream";
	auto never = [] { return false; };
	CHECK(wait_for([&] { return http_request("127.0.0.1", port, "GET", "/bsx/program?key=test%20key&id=" + id, "", nullptr, nullptr, 1 << 16, never) == 200; }, 5000),
	      "stream: the server has it");
	CHECK(BsxProgramGet::ddr_offset(0x20600000, 5) == 5 && BsxProgramGet::ddr_offset(0x21F00000, 0xFFFFF) == 0xFFFFF &&
	      BsxProgramGet::ddr_offset(0x21F00000, 0x100000) == 0x900000 && BsxProgramGet::ddr_offset(0x22800000, 0x100000) == 0x100000,
	      "stream: the DDR3 gap at 0x22000000");

	// the DDR3 stand-in: the .msu from 24 MB below the gap, the gap after it
	const uint32_t phys = 0x22000000u - (24u << 20);
	auto ddr_ok = [&](const std::vector<uint8_t> &m, uint64_t upto, std::string *why) {
		const std::string &d = files[1].second;
		for (uint64_t o = 0; o < MSU; o++)
		{
			uint8_t want = o < upto ? (uint8_t)d[o] : 0;
			if (m[BsxProgramGet::ddr_offset(phys, o)] != want) { *why = "at " + std::to_string(o); return false; }
		}
		for (uint64_t o = 24u << 20; o < (24u << 20) + 0x800000u; o++)
			if (m[o] != 0xAA) { *why = "the gap written at " + std::to_string(o); return false; }
		return true;
	};
	BsxProgramGet::test_rate = 8u << 20;
	{
		BsxProgramGet g("127.0.0.1", port, "test key", id, games);
		CHECK(wait_for([&] { return g.state() != BsxProgramGet::RUNNING; }, 20000) && g.state() == BsxProgramGet::READY,
		      "stream: READY (%d %s)", (int)g.state(), g.message().c_str());
		CHECK(g.need() == 200000 + BsxProgramGet::HEAD && g.head_done() == g.need() && g.done() < g.total() && g.game_path() == local + "/Stream.sfc" &&
		      read_file(local + "/Stream.sfc") == files[0].second, "stream: the game and 16 MB first (%llu of %llu, all %llu)",
		      (unsigned long long)g.head_done(), (unsigned long long)g.need(), (unsigned long long)g.total());
		uint8_t b[1024];
		uint64_t size = 0;
		CHECK(g.has_msu() && g.msu_size() == MSU && g.track(1, &size) && size == (3u << 20) && g.track(2, nullptr) && !g.track(3, nullptr),
		      "stream: its .msu and tracks 1 and 2");
		CHECK(g.track_read(1, 0, b, sizeof(b)) == 0 && !g.track_ready(1), "stream: track 1 not there yet");

		std::vector<uint8_t> mem((size_t)MSU + 0x800000u, 0xAA);
		g.attach_ddr(mem.data(), phys);
		// the .msu coming straight into DDR3 now: only the track's turn stops it
		CHECK(wait_for([&] { return g.ddr_filled() > BsxProgramGet::HEAD + (4u << 20); }, 10000), "stream: the .msu into DDR3 as it comes");
		g.track_want(2);
		bool ready2 = wait_for([&] { return g.track_ready(2); }, 5000);
		CHECK(ready2 && g.ddr_filled() < MSU, "stream: track 2 before the rest of the .msu (%llu MB in DDR3)",
		      (unsigned long long)(g.ddr_filled() >> 20));
		CHECK(g.track_read(2, 0, b, sizeof(b)) == sizeof(b) && memcmp(b, files[3].second.data(), sizeof(b)) == 0, "stream: track 2's start");
		CHECK(g.track_read(2, 600000 - 100, b, sizeof(b)) == sizeof(b) && memcmp(b, files[3].second.data() + 600000 - 100, 100) == 0 &&
		      b[100] == 0 && b[1023] == 0, "stream: track 2's end, zeros after it");
		// what is not there yet is zeros (once the place is cleared)
		uint64_t at = 0;
		bool zeros = wait_for([&] { at = g.ddr_filled(); return mem[BsxProgramGet::ddr_offset(phys, MSU - 1)] == 0 || at >= MSU; }, 10000);
		CHECK(zeros && (at >= MSU || mem[BsxProgramGet::ddr_offset(phys, MSU - 1)] == 0), "stream: zeros past what is there");
		CHECK(wait_done(g, 30000) == BsxProgramGet::DONE && wait_for([&] { return g.ddr_filled() == MSU; }, 10000), "stream: done (%s)", g.message().c_str());
		std::string why;
		CHECK(ddr_ok(mem, MSU, &why), "stream: DDR3 has the .msu, the gap left alone (%s)", why.c_str());
		bool same = true;
		for (auto &f : files) same &= read_file(local + "/" + f.first) == f.second;
		CHECK(same && g.fetched() == 4, "stream: the files are the server's (%u fetched)", g.fetched());
		CHECK(g.flushes() <= 4 + 44, "stream: %u writes for 44 MB", g.flushes());
	}
	// the second time: from the card, DDR3 too
	BsxProgramGet::test_rate = 0;
	{
		BsxProgramGet g("127.0.0.1", port, "test key", id, games);
		CHECK(wait_for([&] { return g.state() != BsxProgramGet::RUNNING; }, 10000) && g.fetched() == 0, "again: READY with nothing fetched");
		std::vector<uint8_t> mem((size_t)MSU + 0x800000u, 0xAA);
		g.attach_ddr(mem.data(), phys);
		CHECK(g.track_ready(1) && wait_for([&] { return g.ddr_filled() == MSU; }, 10000), "again: tracks there, DDR3 from the card");
		std::string why;
		CHECK(ddr_ok(mem, MSU, &why), "again: DDR3 has the .msu (%s)", why.c_str());
	}
}

static size_t files_in(const std::string &dir)
{
	std::string cmd = "find '" + dir + "' -type f 2>/dev/null | wc -l";
	FILE *p = popen(cmd.c_str(), "r");
	char buf[32] = {};
	if (p) { if (!fgets(buf, sizeof(buf), p)) buf[0] = 0; pclose(p); }
	return (size_t)atoi(buf);
}

// a broadcast (bsx_keep= off): nothing on the card, the game
// file in RAM (another program's folder there gone), the .msu into DDR3, a
// track streamed into memory: a seek fetched from there, memory kept to its
// cap but the track's start and its loop point kept; played again, the game
// file from RAM, the rest from the server
static void test_broadcast(const std::string &dir, uint16_t port)
{
	const uint64_t MSU = 20u << 20, TRACK = 12u << 20, LOOP = 8 + (5u << 20);
	std::string prog = dir + "/bsx/programs/Broad";
	mkdir(prog.c_str(), 0755);
	std::string pcm = noise(TRACK, 22);
	pcm.replace(0, 4, "MSU1");
	uint32_t loop = (uint32_t)((LOOP - 8) / 4);
	for (int k = 0; k < 4; k++) pcm[4 + k] = (char)(loop >> (8 * k));
	std::vector<std::pair<std::string, std::string>> files = {
		{ "Broad.sfc", noise(150000, 21) }, { "Broad.msu", noise(MSU, 23) }, { "Broad-1.pcm", pcm } };
	for (auto &f : files) write_file(prog + "/" + f.first, f.second);
	std::string id = md5_of(prog + "/Broad.sfc"), games = dir + "/games2", ram = dir + "/ram";
	mkdir(games.c_str(), 0755);
	mkdir(ram.c_str(), 0755);
	mkdir((ram + "/0123456789abcdef0123456789abcdef").c_str(), 0755);
	write_file(ram + "/0123456789abcdef0123456789abcdef/Old.sfc", "an older program's game");
	auto never = [] { return false; };
	CHECK(wait_for([&] { return http_request("127.0.0.1", port, "GET", "/bsx/program?key=test%20key&id=" + id, "", nullptr, nullptr, 1 << 16, never) == 200; }, 5000),
	      "broadcast: the server has it");
	const uint32_t phys = 0x20600000u;
	BsxProgramGet::test_rate = 0;
	BsxProgramGet::test_cache = 4u << 20;
	{
		BsxProgramGet g("127.0.0.1", port, "test key", id, games, false, ram);
		CHECK(wait_for([&] { return g.state() != BsxProgramGet::RUNNING; }, 20000) && g.state() == BsxProgramGet::READY && !g.kept(),
		      "broadcast: READY (%d %s)", (int)g.state(), g.message().c_str());
		CHECK(g.game_path() == ram + "/" + id + "/Broad.sfc" && read_file(g.game_path()) == files[0].second && g.head_done() == g.need() &&
		      g.need() == 150000 + BsxProgramGet::HEAD, "broadcast: the game file in RAM, the .msu's start (%s)", g.game_path().c_str());
		struct stat st;
		CHECK(stat((ram + "/0123456789abcdef0123456789abcdef").c_str(), &st) != 0, "broadcast: the older program's folder in RAM gone");
		std::vector<uint8_t> mem((size_t)MSU, 0xAA);
		g.attach_ddr(mem.data(), phys);
		CHECK(wait_for([&] { return g.state() == BsxProgramGet::DONE; }, 20000) && g.ddr_filled() == MSU &&
		      memcmp(mem.data(), files[1].second.data(), (size_t)MSU) == 0, "broadcast: the .msu in DDR3 (%llu)", (unsigned long long)g.ddr_filled());

		// the track: its start, then played on to near its end
		uint8_t b[2048];
		CHECK(!g.track_ready(1) && g.track_read(1, 0, b, sizeof(b)) == 0, "broadcast: the track not there before it is asked for");
		g.track_want(1);
		CHECK(wait_for([&] { return g.track_ready(1); }, 5000) && g.track_read(1, 0, b, sizeof(b)) == sizeof(b) &&
		      memcmp(b, pcm.data(), sizeof(b)) == 0, "broadcast: the track's start streamed");
		bool played = true;
		for (uint64_t at = 0; at + sizeof(b) <= TRACK && played; at += 256u << 10)
		{
			played = wait_for([&] { return g.track_read(1, at, b, sizeof(b)) == sizeof(b); }, 5000) && memcmp(b, pcm.data() + at, sizeof(b)) == 0;
			if (!played) printf("  at %llu\n", (unsigned long long)at);
		}
		CHECK(played, "broadcast: played through");
		CHECK(wait_for([&] { return g.cached() <= (8u << 20); }, 3000), "broadcast: memory to its cap as it played (%llu)", (unsigned long long)g.cached());
		// the loop point and the start still there: no new request for them
		unsigned r0 = g.ranges();
		CHECK(g.track_read(1, LOOP, b, sizeof(b)) == sizeof(b) && memcmp(b, pcm.data() + LOOP, sizeof(b)) == 0 &&
		      g.track_read(1, 0, b, 16) == 16 && g.ranges() == r0, "broadcast: its loop point and start kept");
		// a seek back to what went: fetched from there
		const uint64_t back = 3u << 20;
		CHECK(g.track_read(1, back, b, sizeof(b)) == 0, "broadcast: what was played is gone");
		CHECK(wait_for([&] { return g.track_read(1, back, b, sizeof(b)) == sizeof(b); }, 5000) && memcmp(b, pcm.data() + back, sizeof(b)) == 0 &&
		      g.ranges() > r0, "broadcast: a seek fetched from there (%u requests)", g.ranges());
		CHECK(g.track_read(1, TRACK - 100, b, sizeof(b)) == 0 || (memcmp(b, pcm.data() + TRACK - 100, 100) == 0 && b[100] == 0),
		      "broadcast: zeros past the end");
	}
	CHECK(files_in(games) == 0, "broadcast: nothing on the card (%zu files)", files_in(games));
	// again: the game file from RAM, the start from the server again
	{
		BsxProgramGet g("127.0.0.1", port, "test key", id, games, false, ram);
		CHECK(wait_for([&] { return g.state() != BsxProgramGet::RUNNING; }, 20000) && g.state() == BsxProgramGet::READY && g.fetched() == 0,
		      "broadcast again: the game file from RAM (%u fetched, %s)", g.fetched(), g.message().c_str());
	}
	BsxProgramGet::test_cache = 0;
}

static void test_server(const char *bin)
{
	char tmpl[] = "/tmp/test_bsx_program.XXXXXX";
	std::string dir = mkdtemp(tmpl);
	const uint16_t port = 47879;
	write_file(dir + "/netplay-server.ini", "port=47879\nkey=test key\nbsx=on\n");
	std::string prog = dir + "/bsx/programs/Test Game";
	mkdir((dir + "/bsx").c_str(), 0755);
	mkdir((dir + "/bsx/programs").c_str(), 0755);
	mkdir(prog.c_str(), 0755);
	std::vector<std::pair<std::string, std::string>> files = {
		{ "Test Game.smc", noise(300000, 1) }, { "Test Game.msu", noise(1 << 20, 2) },
		{ "Test Game-1.pcm", noise(2 << 20, 3) }, { "Test Game-2.pcm", noise(500000, 4) } };
	for (auto &f : files) write_file(prog + "/" + f.first, f.second);
	write_file(dir + "/bsx/programs.json", "{\"Test Game\":{\"title\":\"Test: Game\"}}");
	std::string id = md5_of(prog + "/Test Game.smc");
	pid_t srv = run_server(bin, dir + "/netplay-server.ini");
	auto never = [] { return false; };
	bool up = false;
	for (int i = 0; i < 100 && !up; i++)
	{
		up = http_request("127.0.0.1", port, "GET", "/bsx/program?key=test%20key&id=" + id, "", nullptr, nullptr, 1 << 16, never) == 200;
		if (!up) std::this_thread::sleep_for(std::chrono::milliseconds(100));
	}
	CHECK(up && id.size() == 32, "server: up with the program (%s)", id.c_str());

	std::string games = dir + "/games", local = games + "/Programs/Test  Game";
	mkdir(games.c_str(), 0755);
	{
		BsxProgramGet g("127.0.0.1", port, "test key", id, games);
		CHECK(wait_done(g, 30000) == BsxProgramGet::DONE, "fetch: done (%s)", g.message().c_str());
		CHECK(g.fetched() == 4 && g.done() == g.total() && g.total() == 300000 + (1 << 20) + (2 << 20) + 500000,
		      "fetch: 4 files, %llu of %llu", (unsigned long long)g.done(), (unsigned long long)g.total());
		CHECK(g.game_path() == local + "/Test Game.smc" && g.title() == "Test: Game", "fetch: %s, %s", g.game_path().c_str(), g.title().c_str());
		bool same = true;
		for (auto &f : files) same &= read_file(local + "/" + f.first) == f.second;
		CHECK(same, "fetch: the files are the server's");
		CHECK(read_file(local + "/.netplay-tags").find("Test Game-2.pcm\t") != std::string::npos, "fetch: the tags kept");
		// a megabyte at a time (8 KB writes to a card mounted sync were 0.45 MB/s)
		CHECK(g.flushes() <= 8, "fetch: %u writes for about 4 MB", g.flushes());
	}
	{
		BsxProgramGet g("127.0.0.1", port, "test key", id, games);
		CHECK(wait_done(g, 10000) == BsxProgramGet::DONE && g.fetched() == 0 && g.done() == g.total(), "again: nothing fetched (%u)", g.fetched());
	}
	// a changed file on the server: only that one again
	files[3].second = noise(400000, 5);
	write_file(prog + "/" + files[3].first, files[3].second);
	{
		struct timespec ts[2] = { { 0, UTIME_NOW }, { time(nullptr) + 5, 0 } };
		utimensat(AT_FDCWD, (prog + "/" + files[3].first).c_str(), ts, 0);
		BsxProgramGet g("127.0.0.1", port, "test key", id, games);
		CHECK(wait_done(g, 10000) == BsxProgramGet::DONE && g.fetched() == 1 && read_file(local + "/Test Game-2.pcm") == files[3].second,
		      "changed: one file fetched (%u)", g.fetched());
	}
	// a cut download: its .part goes on with Range
	{
		std::string tags = read_file(local + "/.netplay-tags"), tag;
		size_t at = tags.find("Test Game-1.pcm\t");
		if (at != std::string::npos) tag = tags.substr(at + 16, tags.find('\n', at) - at - 16);
		unlink((local + "/Test Game-1.pcm").c_str());
		write_file(local + "/Test Game-1.pcm.part", files[2].second.substr(0, 700000));
		std::string rest;
		std::istringstream in(tags);
		for (std::string l; std::getline(in, l); )
			if (l.rfind("Test Game-1.pcm\t", 0) != 0) rest += l + "\n";
		write_file(local + "/.netplay-tags", rest + "Test Game-1.pcm.part\t" + tag + "\n");
		BsxProgramGet g("127.0.0.1", port, "test key", id, games);
		CHECK(wait_done(g, 10000) == BsxProgramGet::DONE && g.fetched() == 1 && g.resumed() == 1 &&
		      read_file(local + "/Test Game-1.pcm") == files[2].second, "resume: went on from the .part (%u %u %s)",
		      g.fetched(), g.resumed(), g.message().c_str());
		struct stat st;
		CHECK(stat((local + "/Test Game-1.pcm.part").c_str(), &st) != 0, "resume: no .part left");
	}
	{
		BsxProgramGet g("127.0.0.1", port, "test key", "00112233445566778899aabbccddeeff", games);
		CHECK(wait_done(g, 10000) == BsxProgramGet::FAILED && g.message().find("not") != std::string::npos, "unknown: %s", g.message().c_str());
	}
	{
		BsxProgramGet g("127.0.0.1", port, "wrong key", id, games);
		CHECK(wait_done(g, 10000) == BsxProgramGet::FAILED && g.message().find("key=") != std::string::npos, "wrong key: %s", g.message().c_str());
	}
	// stopping in the middle is quick, and leaves what it had
	unlink((local + "/Test Game-1.pcm").c_str());
	write_file(local + "/.netplay-tags", "");
	{
		auto t0 = std::chrono::steady_clock::now();
		{
			BsxProgramGet g("127.0.0.1", port, "test key", id, games);
			std::this_thread::sleep_for(std::chrono::milliseconds(20));
		}
		long ms = (long)std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0).count();
		CHECK(ms < 3000, "stop: %ld ms", ms);
	}
	test_stream(dir, games, port);
	test_broadcast(dir, port);

	// off the air: a time that is not now (an hour, 12 hours away; every day but
	// yesterday: the days are read, and 12 hours from now is today or tomorrow
	// whatever the time, which "all but today" was not before noon)
	kill(srv, SIGTERM);
	waitpid(srv, nullptr, 0);
	time_t now = time(nullptr);
	struct tm lt;
	localtime_r(&now, &lt);
	int yesterday = (lt.tm_wday + 5) % 7, from = ((lt.tm_hour + 12) % 24) * 60;
	char meta[200];
	snprintf(meta, sizeof(meta), "{\"Test Game\":{\"hours\":[{\"days\":%d,\"from\":%d,\"to\":%d}]}}", 0x7F & ~(1 << yesterday), from, from + 60);
	write_file(dir + "/bsx/programs.json", meta);
	srv = run_server(bin, dir + "/netplay-server.ini");
	up = false;
	for (int i = 0; i < 100 && !up; i++)
	{
		up = http_request("127.0.0.1", port, "GET", "/bsx/program?key=test%20key&id=" + id, "", nullptr, nullptr, 1 << 16, never) > 0;
		if (!up) std::this_thread::sleep_for(std::chrono::milliseconds(100));
	}
	{
		BsxProgramGet g("127.0.0.1", port, "test key", id, games);
		CHECK(wait_done(g, 10000) == BsxProgramGet::FAILED && g.message().find("off the air") != std::string::npos, "off the air: %s", g.message().c_str());
		// its next start (bsx.cpp books it): 12 hours from now, not in the message
		long long now_ms = (long long)time(nullptr) * 1000, at = g.on_at();
		CHECK(at > now_ms + 11 * 3600 * 1000LL && at < now_ms + 13 * 3600 * 1000LL && g.message().find('(') == std::string::npos,
		      "off the air: its start %lld (now %lld), %s", at, now_ms, g.message().c_str());
	}
	kill(srv, SIGTERM);
	waitpid(srv, nullptr, 0);
	std::string rm = "rm -rf '" + dir + "'";
	if (system(rm.c_str())) {}
}

int main()
{
	http_tls_setup("", "", 0, "");
	test_manifest();
	const char *srv = getenv("NP_BSX_SERVER");
	struct stat st;
	if (srv && *srv && stat(srv, &st) == 0) test_server(srv);
	else printf("SKIP server part: NP_BSX_SERVER not set or missing\n");
	printf("%s test_bsx_program: %d checks, %d failed\n", failed ? "FAIL" : "PASS", checks, failed);
	return failed ? 1 : 0;
}
