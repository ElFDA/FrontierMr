// High scores on the MiSTer (SPEC 16.5).
//
// When a NES or SNES game loads in a netplay core and netplay.ini has a
// server, a thread asks the server for the game's description (GET
// /scoredef?key=&md5=). The main thread then names the description's RAM
// addresses to the core's score watch (SCORE_SET, rtl/score_watch.sv), reads
// the slots every 100 ms (SCORE_GET), and ScoreTracker (score_logic.cpp)
// decides when a score is due; the thread posts it (POST /score). SPI only on
// the main thread; the thread touches only its socket and this file's state.
#include "score.h"
#include "score_logic.h"
#include "http_req.h"
#include "member.h"

#include <stdio.h>
#include <time.h>
#include <atomic>
#include <condition_variable>
#include <deque>
#include <mutex>
#include <thread>
#include "../../spi.h"
#include "../../user_io.h"

#define SCORE_SET 0x52
#define SCORE_GET 0x53

static std::thread worker;
static std::mutex mtx;
static std::condition_variable cv;
static bool quit;
static std::string s_host, s_key, s_name, s_md5;
static uint16_t s_port;
static bool def_ready, configured;
static ScoreDef def;
static ScoreTracker *tracker;
static std::deque<int64_t> to_post;
static uint64_t next_poll;

static uint64_t now_ms()
{
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (uint64_t)ts.tv_sec * 1000ULL + ts.tv_nsec / 1000000;
}

static bool stopping()
{
	std::lock_guard<std::mutex> g(mtx);
	return quit;
}

static void run()
{
	std::string body;
	std::string q = "?key=" + http_url_enc(s_key.empty() ? "-" : s_key);
	int code = http_request(s_host, s_port, "GET", "/scoredef" + q + "&md5=" + s_md5, "", nullptr, &body, 8192, stopping);
	if (code != 200)
	{
		if (code != 404 && code != -1) printf("Score: the server answered %d for the description\n", code);
		return;   // 404: no description for this game; -1: no server
	}
	ScoreDef d;
	std::string why;
	if (!score_parse(body, &d, &why)) { printf("Score: the description is not usable (%s)\n", why.c_str()); return; }
	{
		std::lock_guard<std::mutex> g(mtx);
		def = d;
		def_ready = true;
	}
	printf("Score: watching %s\n", d.game.c_str());
	while (true)
	{
		int64_t s;
		{
			std::unique_lock<std::mutex> lk(mtx);
			cv.wait(lk, [] { return quit || !to_post.empty(); });
			if (quit) return;
			s = to_post.front();
			to_post.pop_front();
		}
		std::string form = "md5=" + s_md5 + "&name=" + http_url_enc(s_name) + "&score=" + std::to_string(s);
		// a member's ticket (member.cpp, from memory: the login is the member
		// thread's): the score is theirs alone
		MemberServer ms;
		ms.host = s_host; ms.port = s_port; ms.key = s_key; ms.name = s_name;
		std::string t = member_cached(ms);
		if (!t.empty()) form += "&t=" + t;
		code = http_request(s_host, s_port, "POST", "/score" + q, form, "application/x-www-form-urlencoded", &body, 4096, stopping);
		printf("Score: %s %lld sent (%d)\n", d.game.c_str(), (long long)s, code);
	}
}

void score_stop(void)
{
	{
		std::lock_guard<std::mutex> g(mtx);
		quit = true;
	}
	cv.notify_all();
	if (worker.joinable()) worker.join();
	delete tracker;
	tracker = nullptr;
	def_ready = configured = false;
	to_post.clear();
}

void score_start(const uint8_t md5[16], const std::string &host, uint16_t port, const std::string &key, const std::string &name)
{
	score_stop();
	if (host.empty()) return;
	char hex[33];
	for (int i = 0; i < 16; i++) snprintf(hex + 2 * i, 3, "%02x", md5[i]);
	s_md5 = hex;
	s_host = host;
	s_port = port;
	s_key = key;
	s_name = name;
	quit = false;
	worker = std::thread(run);
}

static void set_slot(int i, bool on, uint32_t addr)
{
	spi_uio_cmd_cont(SCORE_SET);
	spi_w((on ? 0x8000 : 0) | (i & 7));
	spi_w(addr & 0xFFFF);
	spi_w((addr >> 16) & 0xFFFF);   // SNES: address bit 16 (the NES core ignores this word)
	DisableIO();
}

void score_poll(void)
{
	if (!configured)
	{
		ScoreDef d;
		{
			std::lock_guard<std::mutex> g(mtx);
			if (!def_ready) return;
			d = def;
		}
		std::vector<uint32_t> slots = d.slots();
		for (int i = 0; i < 8; i++) set_slot(i, i < (int)slots.size(), i < (int)slots.size() ? slots[i] : 0);
		tracker = new ScoreTracker(d);
		configured = true;
		next_poll = 0;
	}
	uint64_t now = now_ms();
	if (now < next_poll) return;
	next_poll = now + 100;
	std::vector<uint8_t> values(8), counts(8);
	spi_uio_cmd_cont(SCORE_GET);
	for (int i = 0; i < 8; i++)
	{
		uint16_t w = spi_w(0);
		values[i] = w & 0xFF;
		counts[i] = w >> 8;
	}
	DisableIO();
	int64_t s = tracker->poll(now, values, counts);
	if (s > 0)
	{
		{
			std::lock_guard<std::mutex> g(mtx);
			to_post.push_back(s);
		}
		cv.notify_all();
	}
}
