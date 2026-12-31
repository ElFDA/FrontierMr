// T3x (SPEC 16.6): Main's fetch of the server's Satellaview broadcast
// (support/snes/bsx_net.cpp). bsx_parse against good and broken bodies; with
// NP_BSX_SERVER (a netplay-server binary) also against the real server: the
// files Main holds are the ones the server exports (-export-bsx), an unchanged
// broadcast answers 304, a wrong key gets nothing, and stopping is quick; a
// broadcast of more than 4 MiB arrives whole (max=).
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>
#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <atomic>
#include <mutex>
#include <chrono>
#include <fstream>
#include <functional>
#include <sstream>
#include <thread>
#include "../../snes/bsx_net.h"

static int checks, failed;
static void check(bool ok, const char *what)
{
	checks++;
	if (!ok) { failed++; printf("FAIL %s\n", what); }
}

static void put16(std::string &b, unsigned v) { b += (char)(v & 0xFF); b += (char)(v >> 8); }
static void put32(std::string &b, uint32_t v) { put16(b, v & 0xFFFF); put16(b, v >> 16); }

static std::string body(uint32_t version, const std::vector<std::pair<uint32_t, std::string>> &files)
{
	std::string b = "BSX1";
	put32(b, version);
	put16(b, files.size());
	for (auto &f : files)
	{
		put16(b, f.first >> 16);
		put16(b, f.first & 0xFFFF);
		put32(b, f.second.size());
		b += f.second;
	}
	return b;
}

static void test_parse()
{
	uint32_t v = 0;
	BsxFiles files;
	std::string good = body(77, {{bsx_file_key(0x124, 0), "map"}, {bsx_file_key(0x130, 1), std::string("\0\1", 2)}});
	check(bsx_parse(good, &v, &files) && v == 77 && files.size() == 2, "parse: a good body");
	check(files[bsx_file_key(0x130, 1)] == std::vector<uint8_t>({0, 1}), "parse: file bytes");

	BsxFiles keep = files;
	uint32_t kv = v;
	auto bad = [&](const std::string &b, const char *what) {
		check(!bsx_parse(b, &v, &files) && v == kv && files == keep, what);
	};
	bad(good.substr(0, good.size() - 1), "parse: cut short");
	bad(good + "x", "parse: bytes after the last file");
	bad("BSX2" + good.substr(4), "parse: wrong magic");
	bad(body(0, {{1, "a"}}), "parse: version 0");
	bad(body(5, {{1, ""}}), "parse: an empty file");
	std::string many = good;
	many[8] = 3;   // three files announced, two there
	bad(many, "parse: fewer files than announced");
	bad("BSX1", "parse: no header");
}

static std::string read_file(const std::string &path)
{
	std::ifstream f(path, std::ios::binary);
	std::stringstream s;
	s << f.rdbuf();
	return s.str();
}

static bool wait_for(const std::function<bool()> &cond, int ms)
{
	for (int t = 0; t < ms; t += 20)
	{
		if (cond()) return true;
		std::this_thread::sleep_for(std::chrono::milliseconds(20));
	}
	return cond();
}

static int run_server(const char *bin, const std::string &ini, const char *extra_flag, const char *extra_arg)
{
	pid_t pid = fork();
	if (pid == 0)
	{
		if (!freopen("/dev/null", "w", stdout) || !freopen("/dev/null", "w", stderr)) _exit(126);
		if (extra_flag) execl(bin, bin, "-config", ini.c_str(), extra_flag, extra_arg, (char *)nullptr);
		else execl(bin, bin, "-config", ini.c_str(), (char *)nullptr);
		_exit(127);
	}
	return pid;
}

// until the server takes connections on its port: the .NET server takes a second or two to
// start, more on a busy machine (a fixed 400 ms lost that race)
static bool server_up(uint16_t port)
{
	return wait_for([&] {
		int c = socket(AF_INET, SOCK_STREAM, 0);
		if (c < 0) return false;
		sockaddr_in a{};
		a.sin_family = AF_INET;
		a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
		a.sin_port = htons(port);
		bool up = !connect(c, (sockaddr *)&a, sizeof(a));
		close(c);
		return up;
	}, 15000);
}

static void test_server(const char *bin)
{
	char tmpl[] = "/tmp/test_bsx_net.XXXXXX";
	std::string dir = mkdtemp(tmpl);
	std::string ini = dir + "/netplay-server.ini";
	std::ofstream(ini) << "port=47871\nkey=test key\nbsx=on\nbsx_welcome=Hello from T3\nbsx_tz=Asia/Tokyo\n";   // (a new ini has Satellaview off)

	// the server's own export is what Main must end up holding
	int st = 0;
	waitpid(run_server(bin, ini, "-export-bsx", (dir + "/exp").c_str()), &st, 0);
	if (!WIFEXITED(st) || WEXITSTATUS(st))
	{
		printf("SKIP server part: %s has no -export-bsx (a server without the Satellaview broadcast)\n", bin);
		return;
	}
	pid_t srv = run_server(bin, ini, nullptr, nullptr);
	check(server_up(47871), "server: up");

	{
		BsxNet net("127.0.0.1", 47871, "test key", 150);
		check(wait_for([&] { return net.version() != 0; }, 5000), "server: a broadcast arrives");
		int found = 0;
		for (uint16_t lci : {0x121, 0x122, 0x123, 0x124})
		{
			char name[64];
			snprintf(name, sizeof(name), "/exp/BSX%04X-0.bin", lci);
			std::string want = read_file(dir + name);
			std::vector<uint8_t> got;
			bool ok = net.file(lci, 0, got) && !want.empty() && std::string(got.begin(), got.end()) == want;
			check(ok, "server: a file as the server exports it");
			found += ok;
		}
		std::vector<uint8_t> none;
		check(!net.file(0x121, 1, none) && !net.file(0x200, 0, none), "server: no file that was not sent");
		std::string msg = read_file(dir + "/exp/BSX0121-0.bin");
		check(msg.find("Hello from T3") != std::string::npos, "server: the welcome text from the ini");
		// the broadcast's clock (bsx_tz=Asia/Tokyo): this machine's time, Tokyo's offset
		long long skew = 0;
		int off = 0;
		unsigned serial = 0;
		bool known = wait_for([&] { return net.clock(&skew, &off, &serial); }, 5000);
		char what[120];
		snprintf(what, sizeof(what), "server: the broadcast's clock (%lld ms, %d s, serial %u)", skew, off, serial);
		check(known && llabs(skew) < 2000 && off == 9 * 3600 && serial == 1, what);
		uint32_t v = net.version();
		check(wait_for([&] { return net.answers() >= 4; }, 5000) && net.version() == v, "server: unchanged broadcast (304), same version");
		printf("[bsx_net] version %u, %d files, %u answers\n", v, found, net.answers());

		auto t0 = std::chrono::steady_clock::now();
		{
			BsxNet slow("127.0.0.1", 47871, "test key", 60000);
			std::this_thread::sleep_for(std::chrono::milliseconds(300));
		}
		long ms = (long)std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0).count();
		check(ms < 1500, "server: stopping does not wait for the interval");
	}
	{
		BsxNet wrong("127.0.0.1", 47871, "not the key", 150);
		std::this_thread::sleep_for(std::chrono::milliseconds(800));
		check(wrong.version() == 0 && wrong.answers() == 0, "server: a wrong key gets no broadcast");
	}
	kill(srv, SIGTERM);
	waitpid(srv, nullptr, 0);
	{
		BsxNet gone("127.0.0.1", 47871, "test key", 150);
		std::this_thread::sleep_for(std::chrono::milliseconds(500));
		check(gone.version() == 0, "server: none when the server is gone");
	}
	std::string rm = "rm -rf '" + dir + "'";
	if (system(rm.c_str())) {}
}

// The real server with a SatData of 5.2 MB (more than an older Main reads):
// Main holds every file, none left out.
static void test_server_big(const char *bin)
{
	char tmpl[] = "/tmp/test_bsx_net_big.XXXXXX";
	std::string dir = mkdtemp(tmpl);
	std::string ini = dir + "/netplay-server.ini";
	std::ofstream(ini) << "port=18760\nkey=test key\nbsx=on\n";
	std::string sat = dir + "/bsx/SatData";
	mkdir((dir + "/bsx").c_str(), 0755);
	mkdir(sat.c_str(), 0755);
	std::ofstream(sat + "/BSX0124-0.bin", std::ios::binary) << "map";
	int count = 1;
	struct { const char *lci; int packets; } chans[] = {{"0128", 32}, {"0137", 32}, {"0138", 32}, {"026D", 32}, {"0360", 16}, {"0270", 16}};
	for (auto &c : chans)
		for (int n = 0; n < c.packets; n++, count++)
			std::ofstream(sat + "/BSX" + c.lci + "-" + std::to_string(n) + ".bin", std::ios::binary) << std::string(32778, (char)n);
	pid_t srv = run_server(bin, ini, nullptr, nullptr);
	check(server_up(18760), "server big: up");
	{
		BsxNet net("127.0.0.1", 18760, "test key", 150);
		check(wait_for([&] { return net.version() != 0; }, 10000), "server big: a broadcast of 5.2 MB arrives");
		int held = 0;
		std::vector<uint8_t> got;
		for (uint16_t lci : {0x124, 0x128, 0x137, 0x138, 0x26D, 0x360, 0x270})
			for (int n = 0; n < 32; n++) held += net.file(lci, n, got);
		char what[80];
		snprintf(what, sizeof(what), "server big: every file held (%d of %d)", held, count);
		check(held == count, what);
	}
	kill(srv, SIGTERM);
	waitpid(srv, nullptr, 0);
	std::string rm = "rm -rf '" + dir + "'";
	if (system(rm.c_str())) {}
}

// The matchmaker's room index: only well-formed lines count.
static void test_room_index()
{
	std::string text =
		"0141 a1b2c3d4 SNES 00112233445566778899aabbccddeeff F-Zero_(USA).sfc\n"
		"0142 c9d0e1f2 NES ffeeddccbbaa99887766554433221100 Kung_Fu.nes\n"
		"0000 x1 SNES 00112233445566778899aabbccddeeff zero_lci.sfc\n"
		"4000 x2 SNES 00112233445566778899aabbccddeeff big_lci.sfc\n"
		"0143 x3 SNES 0011zz33445566778899aabbccddeeff bad_md5.sfc\n"
		"0144 x4 SNES 00112233445566778899aabbccddeeff ../up.sfc\n"
		"0145 x;5 SNES 00112233445566778899aabbccddeeff semicolon_id.sfc\n"
		"0146 x6 SNES 00112233445566778899aabbccddeeff\n"
		"garbage line\n";
	BsxRooms r = bsx_room_index(text);
	check(r.size() == 2, "room index: two good lines");
	check(r.count(0x141) && r[0x141].id == "a1b2c3d4" && r[0x141].core == "SNES" && r[0x141].game == "F-Zero_(USA).sfc", "room index: SNES room");
	check(r.count(0x142) && r[0x142].core == "NES", "room index: NES room");
	check(bsx_room_index("").empty(), "room index: empty");
}

// The fast channels: want() fetches GET /bsx/ch for a channel
// in $3000-$3EFF only, file(lci, 0) has it then and fetched() counts it; a
// channel the server lacks (404) is not asked again at once; a new broadcast
// forgets the fetched ones. A fast channel is asked with the player's name
// (and member ticket), as the live ones: a server that needs a member card
// refuses a request without, and the arena counts a player in from its parts
// (bsx_duel.go). It asks with more=1: the server sends the channels after it
// in its group with it (a program's parts, asked for one after the other),
// and they are held as fetched, so one request serves them all.
// Against a small HTTP server in this test.
static void test_fast()
{
	int ls = socket(AF_INET, SOCK_STREAM, 0);
	int one = 1;
	setsockopt(ls, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
	sockaddr_in a{};
	a.sin_family = AF_INET;
	a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
	a.sin_port = htons(47872);
	if (bind(ls, (sockaddr *)&a, sizeof(a)) || listen(ls, 8))
	{
		printf("SKIP fast part: no port 47872\n");
		close(ls);
		return;
	}
	std::atomic<int> ch_asks{0}, missing_asks{0}, live_asks{0};
	std::string vote_line;
	std::mutex vote_mtx;
	std::atomic<uint32_t> version{5};
	std::atomic<bool> stop{false};
	std::thread srv([&] {
		while (!stop)
		{
			fd_set fs;
			FD_ZERO(&fs);
			FD_SET(ls, &fs);
			timeval tv{0, 50000};
			if (select(ls + 1, &fs, nullptr, nullptr, &tv) <= 0) continue;
			int c = accept(ls, nullptr, nullptr);
			if (c < 0) continue;
			char req[2048];
			ssize_t n = recv(c, req, sizeof(req) - 1, 0);
			req[n > 0 ? n : 0] = 0;
			std::string r(req), line = r.substr(0, r.find('\r'));
			std::string b;
			int code = 200;
			if (line.find("POST /bsx/vote?") == 0)
			{
				std::lock_guard<std::mutex> g(vote_mtx);
				vote_line = line;
				b = "ok\n";
			}
			else if (line.find("GET /bsx/ch?") == 0 && line.find("lci=16192&") != std::string::npos)
			{
				live_asks++;
				char st[16];
				snprintf(st, sizeof(st), "LIVE%d", live_asks.load());
				b = body(1, {{bsx_file_key(0x3F40, 0), st}});
				if (line.find("name=Alex%20B ") == std::string::npos) b.clear(), code = 400;
			}
			else if (line.find("GET /bsx/ch?") == 0)
			{
				ch_asks++;
				if (line.find("lci=12288&more=1&name=Alex%20B ") != std::string::npos) b = body(1, {{bsx_file_key(0x3000, 0), "PICTURE"}});
				else if (line.find("lci=12304&more=1&") != std::string::npos)   // $3010 and the two after it in one answer
					b = body(1, {{bsx_file_key(0x3010, 0), "PART0"}, {bsx_file_key(0x3011, 0), "PART1"}, {bsx_file_key(0x3012, 0), "PART2"}, {bsx_file_key(0x0200, 0), "NOT FAST"}});
				else { code = 404; missing_asks++; }
			}
			else if (line.find("GET /bsx?") == 0)
			{
				char want[32];
				snprintf(want, sizeof(want), "&v=%u ", version.load());
				if (line.find(want) != std::string::npos) code = 304;
				else b = body(version, {{bsx_file_key(0x124, 0), "map"}});
			}
			else code = 404;
			char head[160];
			snprintf(head, sizeof(head), "HTTP/1.1 %d X\r\nContent-Length: %zu\r\nConnection: close\r\n\r\n", code, b.size());
			std::string out = head + b;
			if (send(c, out.data(), out.size(), 0) < 0) {}
			close(c);
		}
	});
	{
		BsxNet net("127.0.0.1", 47872, "k", 200, "Alex B");
		check(wait_for([&] { return net.version() == 5; }, 3000), "fast: the broadcast arrives");
		std::vector<uint8_t> got;
		check(!net.file(0x3000, 0, got), "fast: not held before it is wanted");
		net.want(0x200);    // not a fast channel: not asked
		net.want(0x3000);
		net.want(0x3000);   // asked once
		check(wait_for([&] { return net.fetched() == 1; }, 3000), "fast: fetched");
		check(net.file(0x3000, 0, got) && std::string(got.begin(), got.end()) == "PICTURE", "fast: file() has it");
		check(!net.file(0x3000, 1, got), "fast: only packet 0");
		net.want(0x3001);
		check(wait_for([&] { return missing_asks == 1; }, 3000), "fast: a missing channel is asked");
		net.want(0x3001);
		std::this_thread::sleep_for(std::chrono::milliseconds(300));
		check(missing_asks == 1 && ch_asks == 2 && net.fetched() == 1, "fast: a missing channel is not asked again at once, nothing else asked");
		// a group: the first asked, the rest with it, not asked again
		int asks = ch_asks;
		net.want(0x3010);
		check(wait_for([&] { return net.fetched() == 4; }, 3000), "fast: a group's channels with its first");
		net.want(0x3011);
		net.want(0x3012);
		std::this_thread::sleep_for(std::chrono::milliseconds(300));
		check(ch_asks == asks + 1 && net.file(0x3011, 0, got) && std::string(got.begin(), got.end()) == "PART1" &&
		      net.file(0x3012, 0, got) && std::string(got.begin(), got.end()) == "PART2" && !net.file(0x0200, 0, got),
		      "fast: the rest of the group held, one request for all (not a broadcast's channel)");
		version = 6;
		check(wait_for([&] { return net.version() == 6; }, 3000) && !net.file(0x3000, 0, got), "fast: a new broadcast forgets the channels");
		printf("[bsx_net] fast: %d channel requests\n", ch_asks.load());
		// the live channel: fetched again while it is read, with the name; not after
		std::vector<uint8_t> lv;
		check(!net.file(0x3F40, 0, lv), "live: nothing at first");
		check(wait_for([&] { return net.live_fetched() >= 1; }, 3000), "live: fetched");
		for (int i = 0; i < 6; i++) { net.file(0x3F40, 0, lv); std::this_thread::sleep_for(std::chrono::milliseconds(100)); }
		check(net.live_fetched() >= 2 && net.file(0x3F40, 0, lv) && std::string(lv.begin(), lv.end()).find("LIVE") == 0, "live: fetched again while read");
		unsigned n = net.live_fetched();
		std::this_thread::sleep_for(std::chrono::milliseconds(3600));
		unsigned n2 = net.live_fetched();
		std::this_thread::sleep_for(std::chrono::milliseconds(700));
		check(net.live_fetched() == n2 && n2 >= n, "live: not fetched when nobody reads it");
		printf("[bsx_net] live: %u fetches\n", net.live_fetched());
		// a poll's answer: POST /bsx/vote with the channel and the name; others not sent
		net.vote(0x3000);
		net.vote(0x2012);
		check(wait_for([&] { return net.voted() == 1; }, 3000), "vote: the server took the answer");
		{
			std::lock_guard<std::mutex> g(vote_mtx);
			check(vote_line.find("POST /bsx/vote?key=k&ch=8210&name=Alex%20B ") == 0, "vote: the channel and the name");
			printf("[bsx_net] vote: %s\n", vote_line.c_str());
		}
	}
	stop = true;
	srv.join();
	close(ls);
}

// A broadcast of more than 4 MiB (a week of broadcasts: 1 MB programs of 32
// packets of 32 KB): Main says how much it reads (max=, BODY_MAX) and holds
// all of it; one larger than BODY_MAX is not taken.
static void test_big()
{
	int ls = socket(AF_INET, SOCK_STREAM, 0);
	int one = 1;
	setsockopt(ls, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
	sockaddr_in a{};
	a.sin_family = AF_INET;
	a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
	a.sin_port = htons(18751);
	if (bind(ls, (sockaddr *)&a, sizeof(a)) || listen(ls, 8))
	{
		printf("SKIP big part: no port 18751\n");
		close(ls);
		return;
	}
	std::vector<std::pair<uint32_t, std::string>> files = {{bsx_file_key(0x124, 0), "map"}};
	for (uint16_t lci : {0x128, 0x137, 0x138, 0x26D, 0x26E, 0x360})
		for (int n = 0; n < (lci == 0x360 ? 16 : 32); n++) files.push_back({bsx_file_key(lci, n), std::string(32778, (char)n)});
	const std::string week = body(9, files);                         // 5.8 MB
	const std::string huge = body(10, {{bsx_file_key(0x124, 0), std::string(BsxNet::BODY_MAX + 8192, 'x')}});
	std::string line_seen;
	std::mutex m;
	std::atomic<bool> stop{false};
	std::thread srv([&] {
		while (!stop)
		{
			fd_set fs;
			FD_ZERO(&fs);
			FD_SET(ls, &fs);
			timeval tv{0, 50000};
			if (select(ls + 1, &fs, nullptr, nullptr, &tv) <= 0) continue;
			int c = accept(ls, nullptr, nullptr);
			if (c < 0) continue;
			char req[2048];
			ssize_t n = recv(c, req, sizeof(req) - 1, 0);
			req[n > 0 ? n : 0] = 0;
			std::string line = std::string(req).substr(0, std::string(req).find('\r'));
			{
				std::lock_guard<std::mutex> g(m);
				line_seen = line;
			}
			const std::string &b = line.find("key=huge") != std::string::npos ? huge : week;
			std::string out = "HTTP/1.0 200 OK\r\nContent-Length: " + std::to_string(b.size()) + "\r\n\r\n" + b;
			for (size_t at = 0; at < out.size(); )
			{
				ssize_t k = send(c, out.data() + at, out.size() - at, MSG_NOSIGNAL);
				if (k <= 0) break;
				at += (size_t)k;
			}
			close(c);
		}
	});
	{
		BsxNet net("127.0.0.1", 18751, "big", 60000);
		check(wait_for([&] { return net.version() == 9; }, 10000), "big: a broadcast of 5.8 MB arrives");
		std::vector<uint8_t> got;
		check(net.file(0x26E, 31, got) && got.size() == 32778 && got[0] == 31, "big: its last program's last packet");
		check(net.file(0x124, 0, got) && got.size() == 3, "big: its channel map");
		std::lock_guard<std::mutex> g(m);
		check(line_seen.find("&max=" + std::to_string(BsxNet::BODY_MAX) + "&v=") != std::string::npos, "big: Main says how much it reads (max=)");
	}
	{
		BsxNet net("127.0.0.1", 18751, "huge", 60000);
		std::this_thread::sleep_for(std::chrono::milliseconds(1500));
		check(net.version() == 0, "big: one larger than BODY_MAX is not taken");
	}
	stop = true;
	srv.join();
	close(ls);
}

// the clock's answer and the RTC's time from it
static void test_clock()
{
	long long ms = 0;
	int off = 0;
	check(bsx_clock_parse("NPCK1\t1795710219088\t3600\tEurope/Stockholm\n", &ms, &off) && ms == 1795710219088LL && off == 3600, "clock: parsed");
	const char *bad[] = { "NPCK2\t1795710219088\t3600\tX\n", "NPCK1\t12\t0\tX\n", "NPCK1\t1795710219088\t60000\tX\n", "NPCK1\tx\t0\tX\n", "" };
	for (const char *b : bad) check(!bsx_clock_parse(b, &ms, &off), "clock: one refused");
	struct tm tm;
	bsx_clock_tm(1795710219, 1500, 9 * 3600, &tm);   // 2026-11-26 16:23:39 UTC, 2 s on, Tokyo: Friday 01:23:41
	check(tm.tm_year == 126 && tm.tm_mon == 10 && tm.tm_mday == 27 && tm.tm_hour == 1 && tm.tm_min == 23 && tm.tm_sec == 41 && tm.tm_wday == 5,
	      "clock: Tokyo's time");
	bsx_clock_tm(1795710219, -1500, -5 * 3600, &tm);
	check(tm.tm_mday == 26 && tm.tm_hour == 11 && tm.tm_sec == 37, "clock: behind, west of UTC");
}

int main()
{
	test_parse();
	test_clock();
	test_room_index();
	test_fast();
	const char *srv = getenv("NP_BSX_SERVER");
	struct stat sb;
	test_big();
	if (srv && !stat(srv, &sb)) { test_server(srv); test_server_big(srv); }
	else printf("SKIP server part: NP_BSX_SERVER not set or missing\n");
	printf("%s test_bsx_net: %d checks, %d failed\n", failed ? "FAIL" : "PASS", checks, failed);
	return failed ? 1 : 0;
}
