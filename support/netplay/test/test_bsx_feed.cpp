// T3x: Main's Satellaview feed (support/snes/bsx_feed.cpp) against a model of
// the core's queues (rtl/chip/BSX/BSX_BS.vhd) and a reader that reads them the
// way the BS-X BIOS does: per 60 Hz frame at most 20 frames, all the status
// bytes ($218B) and then all the data ($218C); also frame by frame.
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <string>
#include <vector>
#include "../../snes/bsx_feed.h"

static int fails;
#define CHECK(c, ...) do { if (!(c)) { fails++; printf("FAIL %s:%d: ", __FILE__, __LINE__); printf(__VA_ARGS__); printf("\n"); } } while (0)

// ---- the core: one queue per stream, as BSX_BS.vhd with FEED_EN = 1
struct CoreQueue {
	uint16_t ch = 0;
	uint8_t gen = 0;
	uint8_t wr = 0, st = 0, dt = 0, dt_byte = 0;
	uint8_t mem[128][23];
	uint64_t last_write_us = 0, first_frame_us = 0;
	int used() const { uint8_t ls = wr - st, ld = wr - dt; return ls > ld ? ls : ld; }
	int free() const { return 128 - used(); }
	void set_channel(uint16_t c) { ch = c; gen++; wr = st = dt = dt_byte = 0; }
	// a batch as ioctl index 5 carries it (after SNES.sv: SOF with stream/gen, then bytes)
	int write(const std::vector<uint8_t> &b, uint64_t now) {
		if (b[1] != gen || ch == 0) return 0;
		int n = 0;
		for (size_t at = 2; at + 23 <= b.size(); at += 23) {
			if (used() >= 128) break;
			memcpy(mem[wr & 127], &b[at], 23);
			if (b[at] & 0x10) first_frame_us = now;
			wr++;
			n++;
		}
		last_write_us = now;
		return n;
	}
	int count() const { uint8_t c = wr - st; return c > 127 ? 127 : c; }   // $218A
	uint8_t read_status() {                                                  // $218B
		if (wr == st) return 0;
		uint8_t s = mem[st & 127][0];
		st++;
		return s;
	}
	uint8_t read_data() {                                                    // $218C
		if (wr == dt) return 0xFF;
		uint8_t v = mem[dt & 127][1 + dt_byte];
		if (++dt_byte == 22) { dt_byte = 0; dt++; }
		return v;
	}
};

// ---- the broadcast: files per channel
static std::map<std::string, std::vector<uint8_t>> files;
static std::string key(uint16_t lci, int n) { char b[32]; snprintf(b, sizeof b, "%04X-%d", lci, n); return b; }
static void add_file(uint16_t lci, int n, size_t size, uint8_t seed) {
	std::vector<uint8_t> d(size);
	for (size_t i = 0; i < size; i++) d[i] = (uint8_t)(seed * 31 + i * 7 + (i >> 8));
	files[key(lci, n)] = d;
}
static int source_calls;
static bool source(uint16_t lci, int n, std::vector<uint8_t> &out) {
	source_calls++;
	auto it = files.find(key(lci, n));
	if (it == files.end()) return false;
	out = it->second;
	return true;
}
static std::vector<uint8_t> padded(uint16_t lci, int n) {
	std::vector<uint8_t> d = files[key(lci, n)];
	while (d.size() % 22) d.push_back(0xFF);
	return d;
}

// ---- the BIOS side: reassembles packets from the frames it reads
struct Reader {
	std::vector<uint8_t> cur;
	bool in_packet = false;
	std::vector<std::vector<uint8_t>> packets;
	int bad_flags = 0;
	void frame(CoreQueue &q) {
		uint8_t s = q.read_status();
		std::vector<uint8_t> d(22);
		for (int i = 0; i < 22; i++) d[i] = q.read_data();
		if (s & 0x10) { if (in_packet) bad_flags++; cur.clear(); in_packet = true; }
		else if (!in_packet) { bad_flags++; return; }
		cur.insert(cur.end(), d.begin(), d.end());
		if (s & 0x80) { packets.push_back(cur); in_packet = false; }
	}
	// bios_order: as the BS-X BIOS (rom 0x430B): count, all statuses, then all data
	bool bios_order = false;
	void vblank(CoreQueue &q, int max = 20) {
		if (!bios_order) { for (int i = 0; i < max && q.count() > 0; i++) frame(q); return; }
		int n = q.count() < max ? q.count() : max;
		std::vector<uint8_t> st(n), d(n * 22);
		for (int i = 0; i < n; i++) st[i] = q.read_status();
		for (int i = 0; i < n * 22; i++) d[i] = q.read_data();
		for (int i = 0; i < n; i++) {
			uint8_t s = st[i];
			if (s & 0x10) { if (in_packet) bad_flags++; cur.clear(); in_packet = true; }
			else if (!in_packet) { bad_flags++; continue; }
			cur.insert(cur.end(), d.begin() + i * 22, d.begin() + (i + 1) * 22);
			if (s & 0x80) { packets.push_back(cur); in_packet = false; }
		}
	}
};

struct Bench {
	CoreQueue q[2];
	BsxFeed feed{source};
	Reader r[2];
	uint64_t now = 0;
	uint64_t gap_violations = 0;
	// Main polls every 2 ms, the BIOS reads at every 60 Hz frame
	void run_ms(int ms, int reader_max = 20) {
		for (int t = 0; t < ms * 1000; t += 2000) {
			now += 2000;
			BsxCoreState st;
			for (int s = 0; s < 2; s++) { st.ch[s] = q[s].ch; st.gen[s] = q[s].gen; st.free[s] = (uint8_t)q[s].free(); }
			for (int s = 0; s < 2; s++) {
				bool empty_before = q[s].used() == 0;
				uint64_t prev_write = q[s].last_write_us;
				std::vector<uint8_t> b = feed.poll(st, s, now);
				if (b.size() >= 2) {
					CHECK(b[0] == s, "batch for stream %d says stream %d", s, b[0]);
					CHECK((b.size() - 2) % 23 == 0, "batch size %zu", b.size());
					// a packet's first frame: the previous packet was read out and 1/60 s passed
					if (b.size() > 2 && (b[2] & 0x10) && prev_write) {
						if (!empty_before || now - prev_write < BsxFeed::GAP_US) gap_violations++;
					}
					q[s].write(b, now);
				}
			}
			if (now % 16666 < 2000) for (int s = 0; s < 2; s++) if (q[s].ch) r[s].vblank(q[s], reader_max);
		}
	}
};

static void test_one_file_repeats()
{
	files.clear();
	add_file(0x124, 0, 110, 1);   // like the core's channel map: 5 frames
	Bench b;
	b.q[0].set_channel(0x124);
	b.run_ms(1000);
	CHECK(b.r[0].packets.size() >= 10, "one file: %zu packets in 1 s", b.r[0].packets.size());
	for (auto &p : b.r[0].packets) CHECK(p == padded(0x124, 0), "one file: packet differs (%zu bytes)", p.size());
	CHECK(b.r[0].bad_flags == 0, "one file: %d frames with wrong start/end flags", b.r[0].bad_flags);
	CHECK(b.gap_violations == 0, "one file: %llu packets without the 1/60 s gap", (unsigned long long)b.gap_violations);
}

// the Zelda world's live channel: the server makes a packet every 15 ms, and the SNES gets a new one every frame (with
// the broadcast's gap it was every second frame); one that is the same as the last keeps the gap, as it only costs the
// SNES time
static void test_live_every_frame()
{
	files.clear();
	add_file(0x3F4F, 0, 90, 1);
	Bench b;
	b.q[0].set_channel(0x3F4F);
	for (int i = 0; i < 64; i++) { add_file(0x3F4F, 0, 90, i + 2); b.run_ms(16); }
	CHECK(b.r[0].packets.size() >= 55, "live: %zu packets in 1 s", b.r[0].packets.size());
	for (size_t i = 1; i < b.r[0].packets.size(); i++)
		if (b.r[0].packets[i] == b.r[0].packets[i - 1]) { CHECK(false, "live: packet %zu came twice", i); break; }
	CHECK(b.r[0].bad_flags == 0, "live: %d frames with wrong start/end flags", b.r[0].bad_flags);
	size_t n = b.r[0].packets.size();
	b.run_ms(1000);
	n = b.r[0].packets.size() - n;
	CHECK(n >= 10 && n <= 35, "live: an unchanged packet %zu times in 1 s", n);
}

static void test_sequence_and_wrap()
{
	files.clear();
	add_file(0x122, 0, 330, 2);
	add_file(0x122, 1, 5000, 3);    // 228 frames: more than the queue holds
	add_file(0x122, 2, 23, 4);      // 2 frames, the last one partial
	Bench b;
	b.q[0].set_channel(0x122);
	b.run_ms(4000);
	auto &p = b.r[0].packets;
	CHECK(p.size() >= 6, "sequence: %zu packets", p.size());
	for (size_t i = 0; i < p.size(); i++) {
		int n = (int)(i % 3);
		CHECK(p[i] == padded(0x122, n), "sequence: packet %zu is not file %d (%zu bytes)", i, n, p[i].size());
	}
	CHECK(b.r[0].bad_flags == 0, "sequence: %d bad flags", b.r[0].bad_flags);
	CHECK(b.gap_violations == 0, "sequence: %llu gap violations", (unsigned long long)b.gap_violations);
}

static void test_bios_order()
{
	files.clear();
	add_file(0x122, 0, 330, 14);
	add_file(0x122, 1, 5000, 15);
	Bench b;
	b.r[0].bios_order = true;
	b.q[0].set_channel(0x122);
	b.run_ms(3000);
	auto &p = b.r[0].packets;
	CHECK(p.size() >= 4, "bios order: %zu packets", p.size());
	for (size_t i = 0; i < p.size(); i++)
		CHECK(p[i] == padded(0x122, (int)(i % 2)), "bios order: packet %zu is not file %zu", i, i % 2);
	CHECK(b.r[0].bad_flags == 0, "bios order: %d bad flags", b.r[0].bad_flags);
}

static void test_slow_reader_never_overruns()
{
	files.clear();
	add_file(0x121, 0, 20000, 5);   // 910 frames
	Bench b;
	b.q[0].set_channel(0x121);
	b.run_ms(6000, 3);               // reads only 3 frames per 60 Hz frame
	CHECK(!b.r[0].packets.empty(), "slow reader: nothing complete");
	for (auto &p : b.r[0].packets) CHECK(p == padded(0x121, 0), "slow reader: packet differs");
	CHECK(b.r[0].bad_flags == 0, "slow reader: %d bad flags", b.r[0].bad_flags);
}

static void test_channel_switch()
{
	files.clear();
	add_file(0x121, 0, 20000, 6);
	add_file(0x123, 0, 44, 7);
	Bench b;
	b.q[0].set_channel(0x121);
	b.run_ms(50);                    // mid-way through the big packet
	CHECK(b.r[0].packets.empty(), "switch: the big packet cannot be complete yet");
	b.q[0].set_channel(0x123);       // the BIOS changes channel: queue empty, generation up
	b.r[0] = Reader();
	b.run_ms(500);
	CHECK(!b.r[0].packets.empty(), "switch: nothing from the new channel");
	for (auto &p : b.r[0].packets) CHECK(p == padded(0x123, 0), "switch: a frame of the old channel got through");
	CHECK(b.r[0].bad_flags == 0, "switch: %d bad flags (the new channel must start at a packet)", b.r[0].bad_flags);
}

static void test_stale_generation_dropped()
{
	files.clear();
	add_file(0x121, 0, 2000, 8);
	CoreQueue q;
	q.set_channel(0x121);
	BsxFeed f(source);
	BsxCoreState st = {{q.ch, 0}, {q.gen, 0}, {(uint8_t)q.free(), 128}};
	std::vector<uint8_t> b = f.poll(st, 0, 1000);
	CHECK(b.size() > 2, "stale: no batch");
	q.set_channel(0x121);            // the BIOS wrote the same channel again while the batch was on its way
	CHECK(q.write(b, 1000) == 0, "stale: a batch for the old generation was taken");
	st.gen[0] = q.gen; st.free[0] = (uint8_t)q.free();
	b = f.poll(st, 0, 3000);
	CHECK(b.size() > 2 && (b[2] & 0x10) && q.write(b, 3000) > 0, "stale: the new generation does not start with a packet start");
}

static void test_missing_channel_retries()
{
	files.clear();
	Bench b;
	b.q[0].set_channel(0x200);
	source_calls = 0;
	b.run_ms(500);
	CHECK(b.q[0].wr == 0, "missing: frames written for a channel without files");
	CHECK(source_calls <= 2, "missing: asked %d times in 0.5 s (retry is %llu ms)", source_calls,
	      (unsigned long long)(BsxFeed::RETRY_US / 1000));
	add_file(0x200, 0, 66, 9);       // the file appears (the server sent it, or it was copied)
	b.run_ms(1500);
	CHECK(!b.r[0].packets.empty(), "missing: the file that appeared is not sent");
}

// kick (a fast channel fetched): the stream tries again at once, not after
// RETRY_US
static void test_kick()
{
	files.clear();
	Bench b;
	b.q[1].set_channel(0x3000);
	b.run_ms(50);
	CHECK(b.q[1].wr == 0, "kick: frames for a channel without files");
	add_file(0x3000, 0, 440, 3);
	b.feed.kick(1);
	b.run_ms(100, 128);
	CHECK(!b.r[1].packets.empty() && b.r[1].packets[0] == padded(0x3000, 0), "kick: the fetched file is not sent at once");
}

static void test_time_channel_left_alone()
{
	files.clear();
	add_file(0x000, 0, 22, 10);
	Bench b;
	b.q[0].set_channel(0x000);
	b.run_ms(200);
	CHECK(b.q[0].wr == 0, "time: Main wrote frames for channel 0 (the core answers it)");
}

static void test_two_streams()
{
	files.clear();
	add_file(0x124, 0, 110, 11);
	add_file(0x130, 0, 1000, 12);
	Bench b;
	b.q[0].set_channel(0x124);
	b.q[1].set_channel(0x130);
	b.run_ms(1500);
	CHECK(!b.r[0].packets.empty() && !b.r[1].packets.empty(), "two streams: %zu and %zu packets",
	      b.r[0].packets.size(), b.r[1].packets.size());
	for (auto &p : b.r[0].packets) CHECK(p == padded(0x124, 0), "two streams: stream 1 got another channel");
	for (auto &p : b.r[1].packets) CHECK(p == padded(0x130, 0), "two streams: stream 2 got another channel");
}

static void test_core_reset()
{
	files.clear();
	add_file(0x124, 0, 110, 13);
	Bench b;
	b.q[0].set_channel(0x124);
	b.run_ms(300);
	size_t before = b.r[0].packets.size();
	b.q[0] = CoreQueue();            // the core was reset: channel 0, generation 0
	b.q[0].set_channel(0x124);       // generation 1 again, as before the reset
	b.r[0] = Reader();
	b.run_ms(300);
	CHECK(before > 0 && !b.r[0].packets.empty(), "reset: no packets after the reset");
	CHECK(b.r[0].bad_flags == 0, "reset: %d bad flags", b.r[0].bad_flags);
}

int main()
{
	test_one_file_repeats();
	test_live_every_frame();
	test_sequence_and_wrap();
	test_bios_order();
	test_slow_reader_never_overruns();
	test_channel_switch();
	test_stale_generation_dropped();
	test_missing_channel_retries();
	test_kick();
	test_time_channel_left_alone();
	test_two_streams();
	test_core_reset();
	printf(fails ? "test_bsx_feed: %d FAILED\n" : "test_bsx_feed: all passed\n", fails);
	return fails ? 1 : 0;
}
