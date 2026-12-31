// T3 for the Satellaview radio (bsx_radio.cpp): MP3 decoded to the MSU-1's
// 44.1 kHz stereo (resampled from 22.05 kHz mono), the first sector's "MSU1",
// silence when the ring is empty, the stream from a fake /bsx/radio.
#include "../../snes/bsx_radio.h"
#include "../http_req.h"

#include <arpa/inet.h>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <netinet/in.h>
#include <string>
#include <sys/socket.h>
#include <thread>
#include <unistd.h>
#include <vector>

static int checks, failed;
#define CHECK(c, ...) do { checks++; if (!(c)) { failed++; printf("FAIL %s:%d: ", __FILE__, __LINE__); printf(__VA_ARGS__); printf("\n"); } } while (0)

static std::string slurp(const char *name)
{
	std::string s;
	FILE *f = fopen(name, "rb");
	if (!f) return s;
	char b[4096];
	size_t n;
	while ((n = fread(b, 1, sizeof(b), f)) > 0) s.append(b, n);
	fclose(f);
	return s;
}

// take: all the samples in the ring as left/right (the first sector's
// header skipped)
static void take(BsxRadio &r, std::vector<int16_t> *l, std::vector<int16_t> *rt, bool *hdr)
{
	uint8_t s[1024];
	bool first = true;
	while (r.buffered() > 0)
	{
		r.sector(s);
		size_t at = 0;
		if (first) { *hdr = !memcmp(s, "MSU1", 4) && !s[4] && !s[5] && !s[6] && !s[7]; at = 8; first = false; }
		for (; at + 4 <= 1024; at += 4)
		{
			l->push_back((int16_t)(s[at] | s[at + 1] << 8));
			rt->push_back((int16_t)(s[at + 2] | s[at + 3] << 8));
		}
	}
}

static double freq(const std::vector<int16_t> &v, size_t from, size_t to)
{
	int up = 0;
	for (size_t i = from + 1; i < to && i < v.size(); i++)
		if (v[i - 1] < 0 && v[i] >= 0) up++;
	return up * 44100.0 / (double)(to - from);
}

static void test_decode()
{
	// 44.1 kHz stereo, 3 s: 440 Hz left, 660 Hz right
	std::string a = slurp("radio_a.mp3");
	CHECK(a.size() > 40000, "radio_a.mp3 missing");
	BsxRadio r("", 0, "");
	r.tune(1);
	for (size_t i = 0; i < a.size(); i += 1000) r.feed(a.data() + i, std::min<size_t>(1000, a.size() - i));
	r.finish();
	size_t n = r.buffered();
	CHECK(n > 44100 * 25 / 10 && n < 44100 * 32 / 10, "44.1 kHz: %zu samples", n);
	std::vector<int16_t> l, rt;
	bool hdr = false;
	take(r, &l, &rt, &hdr);
	CHECK(hdr, "the first sector starts with MSU1 and loop 0");
	double fl = freq(l, 22050, 88200), fr = freq(rt, 22050, 88200);
	CHECK(fabs(fl - 440) < 8 && fabs(fr - 660) < 8, "%.1f Hz and %.1f Hz", fl, fr);
	// empty: silence, counted
	uint8_t s[1024];
	memset(s, 0x55, sizeof(s));
	unsigned before = r.short_sectors();
	r.sector(s);
	bool zero = true;
	for (uint8_t c : s) zero = zero && !c;
	CHECK(zero && r.short_sectors() == before + 1, "an empty ring gives silence");

	// 22.05 kHz mono, 2 s, 880 Hz: twice the samples, the same on both sides
	std::string b = slurp("radio_b.mp3");
	r.tune(2);
	for (size_t i = 0; i < b.size(); i += 333) r.feed(b.data() + i, std::min<size_t>(333, b.size() - i));
	r.finish();
	n = r.buffered();
	CHECK(n > 44100 * 13 / 10 && n < 44100 * 22 / 10, "22.05 kHz to 44.1: %zu samples", n);
	l.clear(); rt.clear();
	take(r, &l, &rt, &hdr);
	CHECK(l == rt, "mono on both sides");
	double fm = freq(l, 11025, 44100);
	CHECK(fabs(fm - 880) < 12, "%.1f Hz after resampling", fm);
	// garbage: nothing
	r.tune(3);
	std::string junk(100000, 'x');
	r.feed(junk.data(), junk.size());
	r.finish();
	CHECK(r.buffered() == 0, "garbage decoded to %zu samples", r.buffered());
}

// a fake server: /bsx/radio?key=k&st=1 (2, 3) sends the file and closes,
// anything else 404
static std::atomic<int> requests;
static std::string last_path;

// station 2's module: 4 channels, 600 rows of 100 ms from the stream's first
// frame (order i / 64, pattern 10 + that, row i % 64). Channel 1: C-4 (49),
// instrument 1, volume 64, every 4 rows (F06 on the first); channel 2: E-4
// at volume 32 every 8 rows from row 6; channel 3 nothing; channel 4: C-5
// at row 5 and off at row 7. truncated: the head says 1000 rows.
static std::string rows_file(bool truncated)
{
	const int ch = 4, n = 600, per = 8 + 5 * ch;
	std::string b = "NPMR";
	b += (char)ch;
	b += std::string(3, '\0');
	uint32_t count = truncated ? 1000 : n;
	for (int i = 0; i < 4; i++) b += (char)(count >> (8 * i));
	for (int i = 0; i < n; i++)
	{
		std::string r(per, '\0');
		uint32_t ms = i * 100;
		for (int k = 0; k < 4; k++) r[k] = (char)(ms >> (8 * k));
		r[4] = (char)(i / 64);
		r[5] = (char)(10 + i / 64);
		r[6] = (char)(i % 64);
		for (int c = 0; c < ch; c++) r[8 + c * 5 + 2] = (char)255;  // no volume
		if (i % 4 == 0) { r[8] = 49; r[9] = 1; r[10] = 64; if (!i) { r[11] = 'F'; r[12] = 6; } }
		if (i % 8 == 6) { r[13] = 53; r[14] = 2; r[15] = 32; }
		if (i == 5) r[23] = 61;
		if (i == 7) r[23] = (char)255;
		b += r;
	}
	return b;
}

// tinyMOD, as the server's tests make it: a square sample, C-2 (period 0x1AC)
// with it every 8 rows of one pattern: 64 rows of 120 ms, 7.68 s
static std::string tiny_mod()
{
	std::string b(20, '\0');
	memcpy(&b[0], "square tune", 11);
	for (int i = 0; i < 31; i++)
	{
		std::string smp(30, '\0');
		if (!i) { memcpy(&smp[0], "square", 6); smp[23] = 16; smp[25] = 64; smp[29] = 16; }
		b += smp;
	}
	b += (char)1;
	b += (char)127;
	b += std::string(128, '\0');
	b += "M.K.";
	std::string pat(1024, '\0');
	for (int row = 0; row < 64; row += 8) { pat[row * 16] = 0x01; pat[row * 16 + 1] = (char)0xAC; pat[row * 16 + 2] = 0x10; }
	b += pat;
	for (int i = 0; i < 32; i++) b += (char)(i < 16 ? 0x40 : 0xC0);
	return b;
}

static std::string record(const char *kind, const std::string &payload)
{
	std::string r(kind, 4);
	for (int i = 0; i < 4; i++) r += (char)(payload.size() >> (8 * i));
	return r + payload;
}

static std::string mod_record(uint32_t from, uint32_t play, const std::string &file, const std::string &mod)
{
	std::string p;
	for (int i = 0; i < 4; i++) p += (char)(from >> (8 * i));
	for (int i = 0; i < 4; i++) p += (char)(play >> (8 * i));
	p += (char)(file.size() & 0xFF);
	p += (char)(file.size() >> 8);
	return record("MOD ", p + file + mod);
}

// station 4's v=2 stream: the module (7.68 s) from its start, then a's MP3
static std::string v2_body(const std::string &mp3)
{
	return "NPA2" + mod_record(0, 7680, "1111222233334444.xmp", tiny_mod()) + record("MP3 ", mp3);
}

static void serve(int ls, const std::string &mp3)
{
	for (;;)
	{
		int c = accept(ls, nullptr, nullptr);
		if (c < 0) return;
		char req[2048];
		ssize_t n = recv(c, req, sizeof(req) - 1, 0);
		req[n > 0 ? n : 0] = 0;
		std::string line(req, strcspn(req, "\r"));
		last_path = line;
		requests++;
		if (line.find("GET /bsx/radio/at?key=k&st=2&t=") == 0 || line.find("GET /bsx/radio/at?key=k&st=3&t=") == 0)
		{
			// a module with rows, begun with the stream (station 3's rows are cut short)
			std::string b = line.find("st=2&") != std::string::npos ? "NPRS1\t0123456789abcdef.mp3\t1795000000000\t60000\tMod Song\tTracker\trows\n"
			                                : "NPRS1\tfedcba9876543210.mp3\t1795000000000\t60000\tBad Rows\tTracker\trows\n";
			std::string h = "HTTP/1.0 200 OK\r\nContent-Type: text/plain\r\n\r\n" + b;
			send(c, h.data(), h.size(), MSG_NOSIGNAL);
		}
		else if (line.find("GET /bsx/radio/rows?key=k&file=0123456789abcdef.mp3 ") == 0 ||
		         line.find("GET /bsx/radio/rows?key=k&file=fedcba9876543210.mp3 ") == 0)
		{
			std::string h = "HTTP/1.0 200 OK\r\nContent-Type: application/octet-stream\r\n\r\n" + rows_file(line.find("file=f") != std::string::npos);
			send(c, h.data(), h.size(), MSG_NOSIGNAL);
		}
		else if (line.find("GET /bsx/radio/at?key=k&st=1&t=") == 0)
		{
			// the song began a second before the stream's first frame
			std::string b = "NPRS1\tabcdef0123456789.mp3\t1794999999000\t3030\tS\xc3\xa5ngen\tTest Band\t-\n";
			std::string h = "HTTP/1.0 200 OK\r\nContent-Type: text/plain\r\n\r\n" + b;
			send(c, h.data(), h.size(), MSG_NOSIGNAL);
		}
		else if (line.find("GET /bsx/radio?key=k&st=4&v=2 HTTP/1.0") == 0)
		{
			// a server with modules: records, the module first, then a's MP3
			std::string h = "HTTP/1.0 200 OK\r\nContent-Type: application/octet-stream\r\nX-Radio-At: 1795000000000\r\n\r\n" + v2_body(mp3);
			send(c, h.data(), h.size(), MSG_NOSIGNAL);
		}
		else if (line.find("GET /bsx/radio/at?key=k&st=4&t=") == 0)
		{
			long long t = strtoll(line.c_str() + strlen("GET /bsx/radio/at?key=k&st=4&t="), nullptr, 10);
			std::string b = t < 1795000007680LL ? "NPRS1\t1111222233334444.xmp\t1795000000000\t7680\tsquare tune\t\tmod\n"
			                                    : "NPRS1\tabcdef0123456789.mp3\t1795000007680\t3030\tAfter\tBand\t-\n";
			std::string h = "HTTP/1.0 200 OK\r\nContent-Type: text/plain\r\n\r\n" + b;
			send(c, h.data(), h.size(), MSG_NOSIGNAL);
		}
		else if (line.find("GET /bsx/radio?key=k&st=1") == 0 || line.find("GET /bsx/radio?key=k&st=2") == 0 ||
		         line.find("GET /bsx/radio?key=k&st=3") == 0)
		{
			std::string h = "HTTP/1.0 200 OK\r\nContent-Type: audio/mpeg\r\nX-Radio-At: 1795000000000\r\n\r\n";
			send(c, h.data(), h.size(), MSG_NOSIGNAL);
			for (size_t i = 0; i < mp3.size(); i += 4096)
			{
				send(c, mp3.data() + i, std::min<size_t>(4096, mp3.size() - i), MSG_NOSIGNAL);
				std::this_thread::sleep_for(std::chrono::milliseconds(2));
			}
		}
		else
		{
			std::string h = "HTTP/1.0 404 Not Found\r\n\r\nno such station\n";
			send(c, h.data(), h.size(), MSG_NOSIGNAL);
		}
		close(c);
	}
}

static void test_stream()
{
	int ls = socket(AF_INET, SOCK_STREAM, 0);
	int one = 1;
	setsockopt(ls, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
	sockaddr_in a {};
	a.sin_family = AF_INET;
	a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
	a.sin_port = htons(47873);
	if (bind(ls, (sockaddr *)&a, sizeof(a)) || listen(ls, 4))
	{
		printf("SKIP stream part: no port 47873\n");
		close(ls);
		return;
	}
	std::thread(serve, ls, slurp("radio_a.mp3")).detach();

	// http_stream: a 404 is the code, no data
	bool got = false;
	int code = http_stream("127.0.0.1", 47873, "/bsx/radio?key=k&st=9", [&](const char *, size_t) { got = true; return true; }, nullptr);
	CHECK(code == 404 && !got, "404: %d %d", code, got);

	BsxRadio r("127.0.0.1", 47873, "k");
	r.tune(1);
	auto t0 = std::chrono::steady_clock::now();
	while (r.buffered() < 44100 * 2 && std::chrono::steady_clock::now() - t0 < std::chrono::seconds(5))
		std::this_thread::sleep_for(std::chrono::milliseconds(20));
	CHECK(r.buffered() >= 44100 * 2, "streamed %zu samples", r.buffered());
	CHECK(last_path.find("st=1") != std::string::npos && last_path.find("key=k") != std::string::npos, "%s", last_path.c_str());
	auto t1 = std::chrono::steady_clock::now();
	r.stop();
	CHECK(std::chrono::steady_clock::now() - t1 < std::chrono::milliseconds(800), "stop waited");
	CHECK(r.station() == 0, "off after stop");
	// the server closed: the radio asks again (in 3 s)
	int before = requests;
	r.tune(1);
	std::this_thread::sleep_for(std::chrono::milliseconds(4200));
	CHECK(requests >= before + 2, "asked again: %d", requests - before);
	r.stop();
}

// The music player: where the music the core takes is on the
// station's clock (X-Radio-At and the samples taken since), the song there
// (/bsx/radio/at), 16 bands of its sound, and $3F50's packet.
static void test_player()
{
	BsxRadio r("127.0.0.1", 47873, "k");
	BsxRadio::Now n;
	r.now(&n);
	CHECK(n.state == 0, "off before a station: %d", n.state);
	r.tune(1);
	auto t0 = std::chrono::steady_clock::now();
	while (r.buffered() < 44100 * 2 && std::chrono::steady_clock::now() - t0 < std::chrono::seconds(5))
		std::this_thread::sleep_for(std::chrono::milliseconds(20));
	// a second taken by the core (the first sector has the header)
	uint8_t s[1024];
	r.sector(s);
	for (int i = 0; i < 171; i++) r.sector(s);       // 254 + 171 * 256 = 44030 samples
	for (int i = 0; i < 60 && n.title.empty(); i++)
	{
		r.now(&n);
		std::this_thread::sleep_for(std::chrono::milliseconds(50));
	}
	CHECK(n.state == 2 && n.title == "S\xc3\xa5ngen" && n.artist == "Test Band" && n.len_ms == 3030 && !n.rows, "the song: %d %s %u", n.state, n.title.c_str(), n.len_ms);
	CHECK(n.pos_ms >= 1990 && n.pos_ms <= 2010, "where in it: %u ms (1000 before the stream, 998 taken)", n.pos_ms);
	// the sound: 440 Hz left and 660 Hz right, in the bands around them
	CHECK(n.levels[6] > 16 && n.levels[7] > 16 && n.levels[14] < 8, "bands 6 %u, 7 %u, 14 %u", n.levels[6], n.levels[7], n.levels[14]);
	uint16_t serial = n.serial;
	// the packet (raw, as a fast channel's file): "NPRP", the station, the
	// state, the song's number, where and how long, 16 levels, Latin-1 text
	std::vector<uint8_t> p = BsxRadio::packet(1, n);
	uint32_t sin = (uint32_t)(p.size() >= 94 ? p[90] | p[91] << 8 : 0), slen = (uint32_t)(p.size() >= 94 ? p[92] | p[93] << 8 : 0);
	CHECK(p.size() == 124 && sin == n.pos_ms / 1000 && slen == 3, "the packet: %zu bytes, %u s of %u", p.size(), sin, slen);
	// the wide analyzer's 26 bands (440 Hz in band 10, 660 Hz in 12), the bit
	// rate, the place as 0-255
	CHECK(n.levels26[10] > 16 && n.levels26[12] > 16 && n.levels26[23] < 8, "26 bands: 10 %u, 12 %u, 23 %u", n.levels26[10],
	      n.levels26[12], n.levels26[23]);
	if (p.size() == 124)
	{
		uint32_t kb = p[94] | p[95] << 8, at = p[96];
		CHECK((p[16] & 2) && kb >= 32 && kb <= 320 && kb == n.kbps && at == n.pos_ms * 256 / 3030 && !memcmp(p.data() + 98, n.levels26, 26),
		      "the packet's added fields: flags %u, %u kbps, place %u", p[16], kb, at);
	}
	const uint8_t *d = p.data();
	uint32_t pos = d[8] | d[9] << 8 | d[10] << 16 | (uint32_t)d[11] << 24, len = d[12] | d[13] << 8;
	CHECK(!memcmp(d, "NPRP", 4) && d[4] == 1 && d[5] == 2 && (d[6] | d[7] << 8) == serial && pos == n.pos_ms && len == 3030 &&
	      !memcmp(d + 18, n.levels, 16) && !memcmp(d + 34, "S\xe5ngen ", 7) && d[34 + 27] == ' ' && !memcmp(d + 62, "Test Band", 9),
	      "the packet's fields");
	// the server's numbers are not trusted: a clock out of range is not taken;
	// two streams in a row, before the core played the first one's samples,
	// keep the clock on the one before (the count does not wrap around)
	long long c0 = n.clock_ms;
	CHECK(c0 >= 1795000000990LL && c0 <= 1795000001010LL, "the clock: %lld", c0);
	r.heard_head("HTTP/1.0 200 OK\r\nX-Radio-At: 99999999999999999\r\n");
	r.now(&n);
	CHECK(n.clock_ms == c0, "a clock out of range: %lld, was %lld", n.clock_ms, c0);
	r.heard_head("HTTP/1.0 200 OK\r\nX-Radio-At: 1795000100000\r\n");
	r.heard_head("HTTP/1.0 200 OK\r\nX-Radio-At: 1795000200000\r\n");
	r.now(&n);
	CHECK(n.clock_ms > 1795000090000LL && n.clock_ms < 1795000100000LL, "two streams in a row: %lld", n.clock_ms);
	// an MP3's song has no rows: the tracker says so
	std::vector<uint8_t> w = r.rows_packet(0, n);
	CHECK(w.size() == 384 && !memcmp(w.data(), "NPRW", 4) && w[6] == 0, "no rows for an MP3: %zu bytes, state %d", w.size(), w.size() > 6 ? w[6] : -1);
	r.stop();
	r.now(&n);
	CHECK(n.state == 0, "off after stop");
}

// The tracker: the song's rows from /bsx/radio/rows, the window
// of 16 around the row playing on $3F51 + the group, and the levels.
static void test_rows()
{
	BsxRadio r("127.0.0.1", 47873, "k");
	BsxRadio::Now n;
	r.tune(2);
	auto t0 = std::chrono::steady_clock::now();
	while (r.buffered() < 44100 * 2 && std::chrono::steady_clock::now() - t0 < std::chrono::seconds(5))
		std::this_thread::sleep_for(std::chrono::milliseconds(20));
	uint8_t s[1024];
	for (int i = 0; i < 172; i++) r.sector(s);       // 254 + 171 * 256 = 44030 samples: 998 ms
	std::vector<uint8_t> w;
	for (int i = 0; i < 100; i++)
	{
		r.now(&n);
		w = r.rows_packet(0, n);
		if (w.size() == 384 && w[6] == 2) break;
		std::this_thread::sleep_for(std::chrono::milliseconds(30));
	}
	CHECK(w.size() == 384 && !memcmp(w.data(), "NPRW", 4) && w[6] == 2 && w[7] == 4 && w[8] == 0, "the rows came: state %d, %d channels",
	      w.size() > 7 ? w[6] : -1, w.size() > 7 ? w[7] : -1);
	if (w.size() != 384) return;
	CHECK(n.pos_ms >= 990 && n.pos_ms <= 1010 && w[9] == 0 && w[10] == 10 && w[11] == 9, "the row playing: order %d, pattern %d, row %d at %u ms",
	      w[9], w[10], w[11], n.pos_ms);
	CHECK((w[12] | w[13] << 8) == 0 && (w[14] | w[15] << 8) == 60 && !memcmp(w.data() + 20, "Mod Song ", 9), "the clock and title");
	const uint8_t *rows = w.data() + 48;
	CHECK(rows[8 * 21] == 9 && rows[0] == 1 && rows[15 * 21] == 16, "the window: rows %d, %d, %d", rows[0], rows[8 * 21], rows[15 * 21]);
	// row 8 (line 7): channel 1's C-4 at 64; row 6 (line 5): channel 2's E-4 at 32; row 0 is not in the window
	CHECK(!memcmp(rows + 7 * 21 + 1, "\x31\x01\x40\x00\x00", 5) && !memcmp(rows + 5 * 21 + 6, "\x35\x02\x20\x00\x00", 5), "the cells");
	// the levels: channel 1's note 198 ms ago at 64 (24), channel 2's 398 ms ago at 32 (8), none, off
	CHECK(w[16] >= 22 && w[16] <= 26 && w[17] >= 6 && w[17] <= 10 && !w[18] && !w[19], "the levels: %d %d %d %d", w[16], w[17], w[18], w[19]);
	// channels 5-8 of 4: the rows without cells
	std::vector<uint8_t> g1 = r.rows_packet(1, n);
	bool empty = true;
	for (int i = 0; i < 16; i++)
		for (int k = 1; k < 21; k++) empty &= !g1[48 + i * 21 + k];
	CHECK(g1[6] == 2 && g1[8] == 1 && g1[48 + 8 * 21] == 9 && empty && !g1[16] && !g1[17], "the second group of a 4-channel song");
	// rows cut short (the head says more than came): none, and not asked again
	r.tune(3);
	t0 = std::chrono::steady_clock::now();
	while (r.buffered() < 44100 && std::chrono::steady_clock::now() - t0 < std::chrono::seconds(5))
		std::this_thread::sleep_for(std::chrono::milliseconds(20));
	r.sector(s);
	int state = -1;
	for (int i = 0; i < 100; i++)
	{
		r.now(&n);
		w = r.rows_packet(0, n);
		state = w[6];
		if (n.rows && state != 1) break;
		std::this_thread::sleep_for(std::chrono::milliseconds(30));
	}
	CHECK(n.rows && n.title == "Bad Rows" && state == 0, "rows cut short: state %d", state);
	r.stop();
}

// Music modules played here: the v=2 stream's
// records, a module's exact time into the ring (then the MP3 after it on the
// same clock), its rows from the player for the tracker, and what is not one.
static void test_modules()
{
	// what does not belong: an older server's MP3, a module libxmp does not
	// play (its time silent), a record that cannot be one
	{
		BsxRadio r("", 0, "k");
		std::string a = slurp("radio_a.mp3");
		r.feed_stream(a.data(), a.size(), 0);
		r.finish();
		CHECK(r.buffered() > 44100 * 2, "an older server's MP3: %zu", r.buffered());
	}
	{
		BsxRadio r("", 0, "k");
		std::string b = "NPA2" + mod_record(0, 100, "0000.xmp", "not a module at all");
		for (char c : b) r.feed_stream(&c, 1, 0);  // (a byte at a time)
		std::vector<int16_t> l, rt;
		bool hdr = false;
		take(r, &l, &rt, &hdr);
		size_t loud = 0;
		for (int16_t v : l) loud += v != 0;
		CHECK(l.size() >= 4410 && l.size() < 4410 + 256 && !loud, "a module libxmp does not play: %zu samples, %zu not silent", l.size(), loud);
	}
	{
		BsxRadio r("", 0, "k");
		std::string b = "NPA2MOD \xff\xff\xff\x7f" + std::string(100, 'x') + record("MP3 ", slurp("radio_a.mp3"));
		r.feed_stream(b.data(), b.size(), 0);
		CHECK(r.buffered() == 0, "a record too large: %zu samples after it", r.buffered());
	}

	// station 4: the module, then a's MP3, from a server (the fake one)
	BsxRadio r("127.0.0.1", 47873, "k");
	r.tune(4);
	std::vector<int16_t> l, rt;
	bool hdr = false;
	BsxRadio::Now n, at_rows;
	std::vector<uint8_t> rows;
	// take: sectors until at least upto samples are taken (the clock follows
	// what is taken, so the test goes no faster than it asks)
	auto take_upto = [&](size_t upto) {
		uint8_t sec[1024];
		auto t0 = std::chrono::steady_clock::now();
		while (l.size() < upto && std::chrono::steady_clock::now() - t0 < std::chrono::seconds(20))
		{
			// a whole sector only: one taken short is filled with silence the
			// clock does not count (libxmp under the sanitizers can be slower
			// than this loop), and the samples here would run ahead of it
			if (r.buffered() < 256) { std::this_thread::sleep_for(std::chrono::milliseconds(5)); continue; }
			r.sector(sec);
			size_t at = 0;
			if (l.empty() && !hdr) { hdr = !memcmp(sec, "MSU1", 4); at = 8; }
			for (; at + 4 <= 1024; at += 4)
			{
				l.push_back((int16_t)(sec[at] | sec[at + 1] << 8));
				rt.push_back((int16_t)(sec[at + 2] | sec[at + 3] << 8));
			}
		}
	};
	take_upto(44100 * 3 + 22050);                  // 3.5 s into the module
	auto t1 = std::chrono::steady_clock::now();
	do
	{
		r.now(&n);                                 // (asks the song)
		std::this_thread::sleep_for(std::chrono::milliseconds(20));
	} while (n.file != "1111222233334444.xmp" && std::chrono::steady_clock::now() - t1 < std::chrono::seconds(5));
	at_rows = n;
	rows = r.rows_packet(0, n);
	take_upto(338688 + 44100);                     // the rest of it and a second of a
	r.stop();
	CHECK(l.size() >= 338688 + 44100, "the module and the MP3 after it: %zu samples", l.size());
	// the module's 7.68 s: its square wave (loud), then at sample 338688 a's MP3
	size_t loud = 0;
	for (size_t i = 0; i < 338688 && i < l.size(); i++) loud += l[i] > 1000 || l[i] < -1000;
	CHECK(loud > 338688 / 4, "the module sounds: %zu of 338688 loud", loud);
	double fa = freq(l, 338688 + 4410, 338688 + 44100);
	CHECK(fa > 300 && fa < 600, "a's tone right after the module's time: %.0f Hz", fa);
	// the tracker at 3.5 s: row 29 playing (120 ms rows), C-2 (25) with
	// instrument 1 and no volume on rows 24 and 32, 4 channels, order 0
	CHECK(at_rows.rows && at_rows.file == "1111222233334444.xmp", "no module song when the rows were asked");
	if (rows.size() == 384)
	{
		CHECK(rows[6] == 2 && rows[7] == 4 && rows[9] == 0 && rows[11] >= 28 && rows[11] <= 30, "rows: state %d, %d channels, order %d, row %d",
		      rows[6], rows[7], rows[9], rows[11]);
		const size_t at = 384 - 16 * 21;
		int notes = 0;
		for (int i = 0; i < 16; i++)
		{
			const uint8_t *o = &rows[at + i * 21];
			if (o[0] == 24 || o[0] == 32)
			{
				CHECK(o[1] == 25 && o[2] == 1 && o[3] == 255 && o[4] == 0, "row %d: %d %d %d %d", o[0], o[1], o[2], o[3], o[4]);
				notes++;
			}
			else if (o[0] != 255) CHECK(o[1] == 0, "row %d: note %d", o[0], o[1]);
		}
		CHECK(notes == 2, "the notes of rows 24 and 32: %d", notes);
	}
	else CHECK(false, "rows packet of %zu bytes", rows.size());
}

int main()
{
	test_decode();
	test_stream();
	test_player();
	test_rows();
	test_modules();
	printf("%s test_bsx_radio: %d checks, %d failed\n", failed ? "FAIL" : "PASS", checks, failed);
	return failed ? 1 : 0;
}
