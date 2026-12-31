// Satellaview broadcast from the netplay server: see bsx_net.h.
#include "bsx_net.h"
#include "../netplay/http_req.h"
#include "../netplay/member.h"

#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <netdb.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>
#include <chrono>

BsxRooms bsx_room_index(const std::string &text)
{
	BsxRooms out;
	size_t pos = 0;
	while (pos < text.size() && out.size() < 255)
	{
		size_t end = text.find('\n', pos);
		if (end == std::string::npos) end = text.size();
		std::string line = text.substr(pos, end - pos);
		pos = end + 1;
		char lci_s[8], id[40], core[16], md5[40], game[256];
		if (line.size() > 400 || sscanf(line.c_str(), "%7s %39s %15s %39s %255s", lci_s, id, core, md5, game) != 5) continue;
		char *e = nullptr;
		unsigned long lci = strtoul(lci_s, &e, 16);
		if (*e || !lci || lci > 0x3FFF) continue;
		bool ok = strlen(md5) == 32;
		for (const char *p = md5; ok && *p; p++) ok = isxdigit((unsigned char)*p);
		for (const char *p = id; ok && *p; p++) ok = isalnum((unsigned char)*p);
		for (const char *p = core; ok && *p; p++) ok = isalnum((unsigned char)*p);
		if (!ok || strchr(game, '/') || !strcmp(game, "..")) continue;
		out[(uint16_t)lci] = BsxRoom{id, core, md5, game};
	}
	return out;
}

static uint32_t le32(const uint8_t *p) { return p[0] | p[1] << 8 | p[2] << 16 | (uint32_t)p[3] << 24; }
static uint16_t le16(const uint8_t *p) { return (uint16_t)(p[0] | p[1] << 8); }

bool bsx_parse(const std::string &body, uint32_t *version, BsxFiles *out)
{
	const uint8_t *p = (const uint8_t *)body.data();
	size_t len = body.size();
	if (len < 10 || memcmp(p, "BSX1", 4)) return false;
	uint32_t v = le32(p + 4);
	unsigned count = le16(p + 8);
	size_t at = 10;
	BsxFiles files;
	for (unsigned i = 0; i < count; i++)
	{
		if (len - at < 8) return false;
		uint16_t lci = le16(p + at), n = le16(p + at + 2);
		uint32_t flen = le32(p + at + 4);
		at += 8;
		if (flen == 0 || flen > len - at) return false;
		files[bsx_file_key(lci, n)].assign(p + at, p + at + flen);
		at += flen;
	}
	if (at != len || !v) return false;
	*version = v;
	out->swap(files);
	return true;
}

bool bsx_rt_offer_parse(const std::vector<uint8_t> &f, BsxRtOffer *out)
{
	if (f.size() != 32 || memcmp(f.data(), "NPR1", 4)) return false;
	BsxRtOffer o;
	o.port = le16(&f[4]);
	o.live = le16(&f[6]);
	o.first = le16(&f[8]);
	o.last = le16(&f[10]);
	memcpy(o.token, &f[12], 16);
	o.taken = le32(&f[28]);
	if (!BsxNet::live(o.live) || !BsxNet::vote_channel(o.first) || !BsxNet::vote_channel(o.last) || o.first > o.last) return false;
	*out = o;
	return true;
}

const uint16_t BsxNet::FAST_FIRST, BsxNet::FAST_LAST;
const size_t BsxNet::FAST_HELD;
const unsigned BsxNet::FAST_RETRY_MS;
const uint16_t BsxNet::VOTE_FIRST, BsxNet::VOTE_LAST;
const size_t BsxNet::VOTES_QUEUED;
const uint16_t BsxNet::LIVE_FIRST, BsxNet::LIVE_LAST;
const unsigned BsxNet::LIVE_MS, BsxNet::LIVE_IDLE_MS;
const unsigned BsxNet::RT_HELLO_MS, BsxNet::RT_HELLO_FOR_MS, BsxNet::RT_HELLO_SLOW_MS;
const unsigned BsxNet::RT_GAP_MS, BsxNet::RT_RESEND_MS, BsxNet::RT_KEEPALIVE_MS, BsxNet::RT_FALLBACK_MS;
const unsigned BsxNet::RT_HTTP_RETRY_MS;
const size_t BsxNet::RT_WORDS_HELD, BsxNet::RT_WORDS_PER_U;

BsxNet::BsxNet(const std::string &host, uint16_t port, const std::string &key, unsigned interval_ms, const std::string &name)
	: host(host), path_key("/bsx?key=" + http_url_enc(key.empty() ? "-" : key)),
	  path_ch("/bsx/ch?key=" + http_url_enc(key.empty() ? "-" : key)),
	  path_clock("/bsx/clock?key=" + http_url_enc(key.empty() ? "-" : key)), name(name), key(key.empty() ? "-" : key), port(port), interval_ms(interval_ms)
{
	if (pipe2(rt_pipe, O_NONBLOCK | O_CLOEXEC)) rt_pipe[0] = rt_pipe[1] = -1;
	thr = std::thread([this] { run(); });
	rt_thr = std::thread([this] { rt_run(); });
}

// who: the player in a request: the name, and the member card's ticket
// (member.cpp, SPEC.md 7, Members: the server then knows it is them; from
// memory: the member thread logs in)
std::string BsxNet::who()
{
	MemberServer ms;
	ms.host = host; ms.port = port; ms.key = key; ms.name = name;
	std::string t = member_cached(ms);
	return "&name=" + http_url_enc(name) + (t.empty() ? "" : "&t=" + t);
}

BsxNet::~BsxNet()
{
	{
		std::lock_guard<std::mutex> g(mtx);
		quit = true;
	}
	cv.notify_all();
	rt_wake();
	if (thr.joinable()) thr.join();
	if (rt_thr.joinable()) rt_thr.join();
	for (int fd : rt_pipe) if (fd >= 0) close(fd);
}

uint32_t BsxNet::version()
{
	std::lock_guard<std::mutex> g(mtx);
	return ver;
}

unsigned BsxNet::answers()
{
	std::lock_guard<std::mutex> g(mtx);
	return n_answers;
}

bool BsxNet::file(uint16_t lci, int n, std::vector<uint8_t> &out)
{
	if (live(lci))
	{
		bool wake;
		{
			std::lock_guard<std::mutex> g(mtx);
			wake = live_lci != lci;
			live_lci = lci;
			live_asked = std::chrono::steady_clock::now();
			auto it = live_data.find(lci);
			if (n == 0 && it != live_data.end())
			{
				out = it->second;
				return true;
			}
		}
		if (wake) cv.notify_all();
		return false;
	}
	std::lock_guard<std::mutex> g(mtx);
	auto it = files.find(bsx_file_key(lci, n));
	if (it != files.end())
	{
		out = it->second;
		return true;
	}
	if (n == 0 && fast(lci))
	{
		auto c = chans.find(lci);
		if (c != chans.end())
		{
			out = c->second;
			return true;
		}
	}
	return false;
}

void BsxNet::want(uint16_t lci)
{
	if (!fast(lci)) return;
	{
		std::lock_guard<std::mutex> g(mtx);
		if (chans.count(lci)) return;
		for (uint16_t w : wanted) if (w == lci) return;
		auto r = refused.find(lci);
		if (r != refused.end() && std::chrono::steady_clock::now() < r->second) return;
		wanted.push_back(lci);
	}
	cv.notify_all();
}

void BsxNet::vote(uint16_t ch)
{
	if (!vote_channel(ch)) return;
	{
		std::lock_guard<std::mutex> g(mtx);
		if (rt_have && ch >= rt_offer.first && ch <= rt_offer.last)
		{
			// a word of the real-time channel: its own list, its own way up (rt_run)
			if (rt_words.size() >= RT_WORDS_HELD)
			{
				rt_dropped++;
				printf("BS-X: a word on channel %04X dropped: %zu wait already (%u dropped so far)\n", ch, rt_words.size(), rt_dropped);
				return;
			}
			rt_words.push_back({rt_id++, ch});
			rt_wake();
		}
		else
		{
			if (votes.size() >= VOTES_QUEUED)
			{
				votes_dropped++;
				printf("BS-X: the answer on channel %04X dropped: %zu wait already (%u dropped so far)\n", ch, votes.size(), votes_dropped);
				return;
			}
			votes.push_back(ch);
		}
	}
	cv.notify_all();
}

BsxNet::RtState BsxNet::rt_state()
{
	std::lock_guard<std::mutex> g(mtx);
	return rt_st;
}

unsigned BsxNet::rt_pushes()
{
	std::lock_guard<std::mutex> g(mtx);
	return rt_n_pushes;
}

unsigned BsxNet::rt_ups()
{
	std::lock_guard<std::mutex> g(mtx);
	return rt_n_ups;
}

unsigned BsxNet::rt_words_waiting()
{
	std::lock_guard<std::mutex> g(mtx);
	return (unsigned)rt_words.size();
}

// rt_wake: the real-time thread looks at once (a word, an offer, the end)
void BsxNet::rt_wake()
{
	if (rt_pipe[1] >= 0 && write(rt_pipe[1], "w", 1) < 0) {}   // (full: it is awake already)
}

// rt_taken (under mtx): the server has every word of the session to seq: off
// the list (sequences wrap as the server's u32 does)
void BsxNet::rt_taken(uint32_t seq)
{
	while (!rt_words.empty() && (int32_t)(rt_words.front().first - rt_base - seq) <= 0) rt_words.pop_front();
}

// rt_by_http (under mtx): the real-time words go over HTTP while its UDP is
// not up (or after a G, as plain answers)
bool BsxNet::rt_by_http()
{
	return rt_have && rt_st != RT_ON && !rt_words.empty();
}

// rt_take_offer (under mtx, the HTTP thread): a live channel's answer offered
// it real-time. The same token again: only what it says is taken comes off the
// list. Another one (a first offer, or the server forgot the last) is a new
// session: the oldest word waiting is the one after what it has taken.
void BsxNet::rt_take_offer(const BsxRtOffer &o)
{
	if (rt_have && !rt_gone && rt_offer.live == o.live && !memcmp(rt_offer.token, o.token, sizeof(o.token)))
	{
		rt_taken(o.taken);
		return;
	}
	rt_offer = o;
	rt_have = true;
	rt_gone = false;
	rt_st = RT_TRYING;
	rt_live_seq = 0;
	rt_base = (rt_words.empty() ? rt_id : rt_words.front().first) - 1 - o.taken;
	printf("BS-X: the server has the live channel %04X real-time (answers %04X-%04X): trying UDP\n", o.live, o.first, o.last);
	rt_wake();
}

unsigned BsxNet::live_fetched()
{
	std::lock_guard<std::mutex> g(mtx);
	return n_live;
}

unsigned BsxNet::voted()
{
	std::lock_guard<std::mutex> g(mtx);
	return n_voted;
}

unsigned BsxNet::fetched()
{
	std::lock_guard<std::mutex> g(mtx);
	return n_fetched;
}

// fetch: one fast channel from the server (on the thread), with the player's
// name and member ticket as the live channels: a server that needs a member
// card refuses a request without, and the arena counts a player in from the
// first of its parts, so the others see them while their program still loads.
// more=1: the server sends the channels after it in its group with it (a
// program's parts, which it asks for one after the other), all held here, so
// one connection serves them instead of one each
void BsxNet::fetch(uint16_t lci)
{
	std::string body;
	int code = get(path_ch + "&lci=" + std::to_string(lci) + "&more=1" + who(), &body);
	uint32_t v = 0;
	BsxFiles got;
	std::lock_guard<std::mutex> g(mtx);
	if (code == 200 && bsx_parse(body, &v, &got) && got.count(bsx_file_key(lci, 0)))
	{
		auto hold = [&](uint16_t c, std::vector<uint8_t> &d) {
			if (!chans.count(c)) chan_order.push_back(c);
			chans[c].swap(d);
			refused.erase(c);
			n_fetched++;
		};
		hold(lci, got[bsx_file_key(lci, 0)]);
		for (auto &f : got)
		{
			uint16_t c = f.first >> 16;
			if ((f.first & 0xFFFF) == 0 && c != lci && fast(c)) hold(c, f.second);
		}
		while (chan_order.size() > FAST_HELD)
		{
			chans.erase(chan_order.front());
			chan_order.pop_front();
		}
	}
	else
	{
		printf("BS-X: the server has no channel %04X (%d)\n", lci, code);
		refused[lci] = std::chrono::steady_clock::now() + std::chrono::milliseconds(FAST_RETRY_MS);
	}
}

bool BsxNet::stopping()
{
	std::lock_guard<std::mutex> g(mtx);
	return quit;
}

// HTTP GET through http_req.cpp: the status code, -1 if the server did not answer.
int BsxNet::get(const std::string &path, std::string *body)
{
	return http_request(host, port, "GET", path, "", nullptr, body, BODY_MAX, [this] { return stopping(); });
}

const unsigned BsxNet::CLOCK_MS;

bool bsx_clock_parse(const std::string &body, long long *ms, int *utc_off)
{
	char tag[8] = {};
	long long t = 0;
	int off = 0;
	if (body.size() > 200 || sscanf(body.c_str(), "%7[^\t]\t%lld\t%d", tag, &t, &off) != 3 || strcmp(tag, "NPCK1") != 0) return false;
	if (t < 1577836800000LL || t > 32503680000000LL || off < -15 * 3600 || off > 15 * 3600) return false;
	*ms = t;
	*utc_off = off;
	return true;
}

void bsx_clock_tm(time_t now, long long skew_ms, int utc_off, struct tm *tm)
{
	long long s = (long long)now + (skew_ms >= 0 ? (skew_ms + 500) / 1000 : -((-skew_ms + 500) / 1000)) + utc_off;
	time_t t = (time_t)s;
	gmtime_r(&t, tm);
}

// ask_clock: /bsx/clock, the skew from half the request's time
void BsxNet::ask_clock()
{
	auto wall = [] { return (long long)std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::system_clock::now().time_since_epoch()).count(); };
	std::string body;
	long long t0 = wall();
	int code = get(path_clock, &body);
	long long t1 = wall(), ms = 0;
	int off = 0;
	if (code != 200 || !bsx_clock_parse(body, &ms, &off)) return;
	long long skew = ms - (t0 + t1) / 2;
	std::lock_guard<std::mutex> g(mtx);
	if (!clock_known || off != clock_off || llabs(skew - clock_skew) > 1000)
	{
		clock_serial++;
		printf("BS-X: the broadcast's clock: %+lld ms from this one, UTC%+d min\n", skew, off / 60);
	}
	clock_known = true;
	clock_skew = skew;
	clock_off = off;
}

bool BsxNet::clock(long long *skew_ms, int *utc_off, unsigned *serial)
{
	std::lock_guard<std::mutex> g(mtx);
	if (!clock_known) return false;
	*skew_ms = clock_skew;
	*utc_off = clock_off;
	*serial = clock_serial;
	return true;
}

void BsxNet::run()
{
	// the member card's ticket before the first request: after a core load the
	// login runs anew, and a request without it got the name with a "~" from
	// the server, a second player in town for a while (2026-11-25)
	if (member_wanted())
	{
		MemberServer ms;
		ms.host = host; ms.port = port; ms.key = key; ms.name = name;
		member_ticket(ms, [this] { return stopping(); });
	}
	int last = 0;   // the last outcome logged: 200/304 ok, else the failure
	auto next_poll = std::chrono::steady_clock::now();
	auto next_clock = next_poll;
	auto next_live = next_poll;
	while (!stopping())
	{
		// the fast channels a program asked for, before anything else
		for (;;)
		{
			uint16_t lci;
			{
				std::lock_guard<std::mutex> g(mtx);
				if (wanted.empty() || quit) break;
				lci = wanted.front();
			}
			fetch(lci);
			std::lock_guard<std::mutex> g(mtx);
			wanted.pop_front();
		}
		// the answers to polls and quizzes
		for (;;)
		{
			uint16_t ch;
			{
				std::lock_guard<std::mutex> g(mtx);
				if (votes.empty() || quit) break;
				ch = votes.front();
				votes.pop_front();
			}
			std::string body;
			std::string path = path_key + "&ch=" + std::to_string(ch) + who();
			path.replace(0, 4, "/bsx/vote");   // "/bsx?key=" -> "/bsx/vote?key="
			int code = http_request(host, port, "POST", path, "", "application/x-www-form-urlencoded", &body, 4096, [this] { return stopping(); });
			if (code == 200)
			{
				std::lock_guard<std::mutex> g(mtx);
				n_voted++;
			}
			else printf("BS-X: the server did not take the answer on channel %04X (%d)\n", ch, code);
		}
		// the real-time channel's words while its UDP is not up: over HTTP, one
		// at a time from the oldest, with the token and the sequence (the server
		// hears each once, whichever way it came first); after a G (no session
		// now) as plain answers, until a new offer takes them
		for (;;)
		{
			uint32_t id, seq;
			uint16_t ch;
			bool plain;
			char token[33];
			{
				std::lock_guard<std::mutex> g(mtx);
				if (quit || !rt_by_http() || std::chrono::steady_clock::now() < rt_http_retry) break;
				id = rt_words.front().first;
				seq = id - rt_base;
				ch = rt_words.front().second;
				plain = rt_gone;
				for (int i = 0; i < 16; i++) snprintf(token + 2 * i, 3, "%02x", rt_offer.token[i]);
			}
			std::string path = path_key + "&ch=" + std::to_string(ch) +
			                   (plain ? std::string() : "&rt=" + std::string(token) + "&seq=" + std::to_string(seq)) + who();
			path.replace(0, 4, "/bsx/vote");   // "/bsx?key=" -> "/bsx/vote?key="
			std::string body;
			int code = http_request(host, port, "POST", path, "", "application/x-www-form-urlencoded", &body, 4096, [this] { return stopping(); });
			std::lock_guard<std::mutex> g(mtx);
			if (code < 0)
			{
				// no answer: kept for the next try (or the UDP, when it is up again)
				rt_http_retry = std::chrono::steady_clock::now() + std::chrono::milliseconds(RT_HTTP_RETRY_MS);
				break;
			}
			if (code == 200) n_voted++;
			else printf("BS-X: the server did not take the word on channel %04X (%d)\n", ch, code);
			// taken, or refused as any answer is (too fast: the server counts it
			// taken); by its own number, as a new offer may have come meanwhile
			while (!rt_words.empty() && (int32_t)(rt_words.front().first - id) <= 0) rt_words.pop_front();
			// the live channel is due: it first, then on with the words. A program can make
			// words faster than HTTP takes them (a walking player: one a frame), and the
			// answer also has the new offer after a G: without it they went this way for good
			auto at = std::chrono::steady_clock::now();
			if (live_lci && at >= next_live && at - live_asked < std::chrono::milliseconds(LIVE_IDLE_MS)) break;
		}
		// the live quiz's channel, again and again while it is read (not the
		// real-time channel while its UDP is up: the server pushes it); with
		// rt=1, so a server that has it real-time offers it
		auto now = std::chrono::steady_clock::now();
		uint16_t lci = 0;
		{
			std::lock_guard<std::mutex> g(mtx);
			http_kick = false;
			bool by_udp = rt_have && rt_st == RT_ON && rt_offer.live == live_lci;
			if (live_lci && now - live_asked < std::chrono::milliseconds(LIVE_IDLE_MS) && now >= next_live && !by_udp) lci = live_lci;
			else if (live_lci && now - live_asked >= std::chrono::milliseconds(LIVE_IDLE_MS)) live_lci = 0;
		}
		if (lci)
		{
			next_live = now + std::chrono::milliseconds(LIVE_MS);
			std::string body;
			int code = get(path_ch + "&lci=" + std::to_string(lci) + "&rt=1" + who(), &body);
			uint32_t v = 0;
			BsxFiles got;
			std::lock_guard<std::mutex> g(mtx);
			auto it = got.end();
			if (code == 200 && bsx_parse(body, &v, &got) && (it = got.find(bsx_file_key(lci, 0))) != got.end())
			{
				bool first = !live_data.count(lci);
				live_data[lci].swap(it->second);
				n_live++;
				if (first) n_fetched++;   // the feed tries again at once
				auto offer = got.find(bsx_file_key(BSX_LCI_RT_OFFER, 0));
				BsxRtOffer o;
				if (offer != got.end() && bsx_rt_offer_parse(offer->second, &o) && o.live == lci) rt_take_offer(o);
			}
		}
		if (std::chrono::steady_clock::now() < next_poll)
		{
			std::unique_lock<std::mutex> lk(mtx);
			auto until = next_poll;
			bool by_udp = rt_have && rt_st == RT_ON && rt_offer.live == live_lci;
			if (live_lci && !by_udp && next_live < until) until = next_live;
			if (rt_by_http() && rt_http_retry < until) until = rt_http_retry;
			// FRONTIER: waits on the system clock: a steady one needs GLIBC_2.30 (older MiSTer Linux: no start)
			cv.wait_until(lk, std::chrono::system_clock::now() + (until - std::chrono::steady_clock::now()), [this] {
				return quit || !wanted.empty() || !votes.empty() || http_kick ||
				       (rt_by_http() && std::chrono::steady_clock::now() >= rt_http_retry);
			});
			continue;
		}
		next_poll = std::chrono::steady_clock::now() + std::chrono::milliseconds(interval_ms);
		// the broadcast's clock: at the start, then every CLOCK_MS (again soon
		// while the server has not given it)
		if (std::chrono::steady_clock::now() >= next_clock)
		{
			ask_clock();
			std::lock_guard<std::mutex> g(mtx);
			next_clock = std::chrono::steady_clock::now() + std::chrono::milliseconds(clock_known ? CLOCK_MS : interval_ms);
		}
		uint32_t have = version();
		std::string body;
		// with the player's name: the town's {online}
		int code = get(path_key + (name.empty() ? "" : who()) + "&max=" + std::to_string(BODY_MAX) + "&v=" + std::to_string(have), &body);
		uint32_t v = 0;
		BsxFiles fresh;
		if (code == 200 && bsx_parse(body, &v, &fresh))
		{
			std::lock_guard<std::mutex> g(mtx);
			files.swap(fresh);
			ver = v;
			chans.clear();   // a program from the older broadcast fetches its own again
			chan_order.clear();
			n_answers++;
			printf("BS-X: broadcast version %u from the server (%zu files)\n", v, files.size());
			last = 200;
		}
		else if (code == 304)
		{
			std::lock_guard<std::mutex> g(mtx);
			n_answers++;
			last = 200;
		}
		else if (code != last)
		{
			if (code == 200) printf("BS-X: the server's broadcast is not readable\n");
			else if (code == 404) printf("BS-X: the server has no broadcast (bsx=off there)\n");
			else if (code == 403) printf("BS-X: the server refused the key\n");
			else if (code < 0) printf("BS-X: no answer from the server %s:%u\n", host.c_str(), port);
			else printf("BS-X: the server answered %d\n", code);
			last = code;
		}
	}
}

// ---- the real-time channel's UDP (SPEC 16.11) ----

static void put16(uint8_t *p, uint16_t v) { p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); }
static void put32(uint8_t *p, uint32_t v) { put16(p, (uint16_t)v); put16(p + 2, (uint16_t)(v >> 16)); }

// rt_udp: a UDP socket connected to the server's real-time port (only its
// datagrams come in then), -1 if the name does not resolve
static int rt_udp(const std::string &host, uint16_t port)
{
	addrinfo hints{}, *res = nullptr;
	hints.ai_family = AF_UNSPEC;
	hints.ai_socktype = SOCK_DGRAM;
	char ps[8];
	snprintf(ps, sizeof(ps), "%u", port);
	if (getaddrinfo(host.c_str(), ps, &hints, &res) || !res) return -1;
	int fd = -1;
	for (addrinfo *a = res; a && fd < 0; a = a->ai_next)
	{
		fd = socket(a->ai_family, a->ai_socktype | SOCK_NONBLOCK | SOCK_CLOEXEC, a->ai_protocol);
		if (fd >= 0 && connect(fd, a->ai_addr, a->ai_addrlen)) { close(fd); fd = -1; }
	}
	freeaddrinfo(res);
	return fd;
}

// rt_run: the real-time channel's thread (see bsx_net.h). It owns the socket;
// everything it shares is in the store under mtx, and the HTTP thread is told
// through http_kick and cv. Never SPI: the main thread's poll reads the store
// through file() as it always has.
void BsxNet::rt_run()
{
	typedef std::chrono::steady_clock clk;
	typedef std::chrono::milliseconds ms;
	int fd = -1;
	uint8_t token[16] = {};    // the session the socket is for
	uint8_t cookie[8] = {};    // the server's for this address (zeros until it gave one)
	bool have = false;
	clk::time_point since, last_u, last_words_u, last_heard, last_hello, resolve_again;
	uint32_t sent_to = 0;      // the newest word (its number) a U carried
	bool resolve_logged = false;
	RtState seen = RT_OFF;     // the state at the last look: trying anew starts the hellos anew
	for (;;)
	{
		auto now = clk::now();
		auto wake_at = now + ms(1000);
		auto soon = [&](clk::time_point t) { if (t < wake_at) wake_at = t; };
		bool resolve = false;
		uint16_t port = 0;
		uint8_t out[39 + 2 * RT_WORDS_PER_U];
		size_t out_n = 0;
		bool kick = false;
		{
			std::lock_guard<std::mutex> g(mtx);
			if (quit) break;
			// a session is used while the program reads its live channel, or a word waits
			bool reading = live_lci == rt_offer.live && now - live_asked < ms(LIVE_IDLE_MS);
			bool active = rt_have && !rt_gone && (reading || !rt_words.empty());
			if (reading) soon(live_asked + ms(LIVE_IDLE_MS));
			if (!active)
			{
				if (rt_have && !rt_gone && rt_st != RT_OFF) rt_st = RT_OFF;   // idle: the server forgets it in a minute
			}
			else if (!have || memcmp(token, rt_offer.token, sizeof(token)))
			{
				if (now >= resolve_again)
				{
					resolve = true;
					port = rt_offer.port ? rt_offer.port : this->port;
					memcpy(token, rt_offer.token, sizeof(token));
				}
				else soon(resolve_again);
			}
			else if (fd >= 0)
			{
				if (rt_st == RT_OFF) rt_st = RT_TRYING;   // read again after a pause: the same session
				if (rt_st == RT_ON && now - last_heard >= ms(RT_FALLBACK_MS))
				{
					printf("BS-X: nothing from the server over UDP for %u ms: the live channel over HTTP again\n", RT_FALLBACK_MS);
					rt_st = RT_TRYING;
					http_kick = kick = true;
				}
				if (rt_st == RT_TRYING && seen != RT_TRYING)
				{
					// (a new offer, a pause, a fallback): hellos at once and often again
					since = now;
					last_hello = clk::time_point();
				}
				// U: the token, the cookie, the newest push, then the words from the oldest not taken
				auto up = [&](bool words) {
					memcpy(out, "NPR1U", 5);
					out[5] = 0;
					memcpy(out + 6, token, 16);
					memcpy(out + 22, cookie, 8);
					put32(out + 30, rt_live_seq);
					size_t n = words ? std::min(rt_words.size(), RT_WORDS_PER_U) : 0;
					put32(out + 34, n ? rt_words.front().first - rt_base : 0);
					out[38] = (uint8_t)n;
					for (size_t i = 0; i < n; i++) put16(out + 39 + 2 * i, rt_words[i].second);
					out_n = 39 + 2 * n;
					last_u = now;
					if (n)
					{
						sent_to = rt_words[n - 1].first;
						last_words_u = now;
						rt_n_ups++;
					}
				};
				if (rt_st == RT_TRYING)
				{
					// hellos: the words go over HTTP meanwhile (and the server takes each once)
					auto gap = ms(now - since < ms(RT_HELLO_FOR_MS) ? RT_HELLO_MS : RT_HELLO_SLOW_MS);
					if (now - last_hello >= gap)
					{
						up(false);
						last_hello = now;
					}
					soon(last_hello + gap);
				}
				else if (rt_st == RT_ON)
				{
					bool unsent = !rt_words.empty() && (int32_t)(rt_words.back().first - sent_to) > 0;
					bool due = now - last_u >= ms(RT_KEEPALIVE_MS);
					if (unsent && now - last_u >= ms(RT_GAP_MS)) due = true;
					if (!rt_words.empty() && now - last_words_u >= ms(RT_RESEND_MS)) due = true;
					if (due) up(true);
					if (unsent && !due) soon(last_u + ms(RT_GAP_MS));
					if (!rt_words.empty()) soon(last_words_u + ms(RT_RESEND_MS));
					soon(last_u + ms(RT_KEEPALIVE_MS));
					soon(last_heard + ms(RT_FALLBACK_MS));
				}
			}
			seen = rt_st;
		}
		if (kick) cv.notify_all();
		if (resolve)
		{
			if (fd >= 0) close(fd);
			fd = rt_udp(host, port);
			have = true;
			memset(cookie, 0, sizeof(cookie));
			sent_to = 0;
			since = now;
			last_hello = last_u = last_words_u = clk::time_point();
			if (fd < 0)
			{
				if (!resolve_logged) printf("BS-X: no UDP to %s:%u for the real-time channel: over HTTP\n", host.c_str(), port);
				resolve_logged = true;
				have = false;
				resolve_again = now + ms(RT_HELLO_SLOW_MS);
			}
			continue;   // a hello at once
		}
		if (out_n && fd >= 0 && send(fd, out, out_n, 0) < 0) {}   // (not sent: the timers send again)

		pollfd pf[2] = {{rt_pipe[0], POLLIN, 0}, {fd, POLLIN, 0}};
		int wait = (int)std::chrono::duration_cast<ms>(wake_at - clk::now()).count();
		if (poll(pf, fd >= 0 ? 2 : 1, wait < 0 ? 0 : wait + 1) <= 0) continue;
		if (pf[0].revents & POLLIN)
		{
			char drain[64];
			while (read(rt_pipe[0], drain, sizeof(drain)) > 0) {}
		}
		if (fd < 0 || !(pf[1].revents & POLLIN)) continue;
		uint8_t in[1500];
		ssize_t n;
		while ((n = recv(fd, in, sizeof(in), 0)) >= 0)
		{
			if (n < 6 || memcmp(in, "NPR1", 4)) continue;
			auto at = clk::now();
			std::lock_guard<std::mutex> g(mtx);
			if (!rt_have || rt_gone || memcmp(token, rt_offer.token, sizeof(token))) continue;   // an old session's
			char type = (char)in[4];
			if (type == 'C' && n == 14)
			{
				// the cookie for this address (the first, a new minute's, or the router gave another port): again at once
				memcpy(cookie, in + 6, 8);
				last_hello = last_u = clk::time_point();
			}
			else if (type == 'G' && n == 6)
			{
				printf("BS-X: the server no longer knows the real-time session: over HTTP until it offers one again\n");
				rt_gone = true;
				rt_st = RT_OFF;
				http_kick = true;
				cv.notify_all();
			}
			else if ((type == 'A' && n == 22) || (type == 'L' && n >= 18 && n == 18 + le16(in + 16)))
			{
				last_heard = at;
				rt_taken(le32(in + 6));
				if (type == 'A') memcpy(cookie, in + 14, 8);
				uint32_t seq = le32(in + 10);
				if (type == 'L' && le16(in + 14) == rt_offer.live && (int32_t)(seq - rt_live_seq) > 0)
				{
					// the newest packet: in the store the feed reads, so it is there when stream 2
					// tunes back to the live channel (a program that tuned to an answer channel meanwhile)
					uint16_t lci = rt_offer.live;
					bool first = !live_data.count(lci);
					live_data[lci].assign(in + 18, in + n);
					rt_live_seq = seq;
					rt_n_pushes++;
					if (first) n_fetched++;   // the feed tries again at once
				}
				if (rt_st != RT_ON)
				{
					printf("BS-X: the live channel %04X real-time over UDP\n", rt_offer.live);
					rt_st = RT_ON;
				}
			}
		}
	}
	if (fd >= 0) close(fd);
}
