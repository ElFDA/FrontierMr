// test_netplay.cpp — x86 tests for the Main_MiSTer side of NES netplay (SPEC.md T3)
//
// Two Session engines talk over a simulated lossy network. Each drives a
// FakeFpga that follows the same mailbox protocol as rtl/netplay.sv, in
// simulated milliseconds. Build and run with `make` in this directory.

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <deque>
#include <vector>
#include <string>
#include <functional>

#include "../netplay_proto.h"
#include "../netplay_session.h"
#include "fake_fpga.h"

using namespace netplay;

static int g_fail = 0, g_checks = 0;
#define CHECK(c) do { g_checks++; if (!(c)) { g_fail++; printf("  FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); } } while (0)
#define CHECKM(c, ...) do { g_checks++; if (!(c)) { g_fail++; printf("  FAIL %s:%d: ", __FILE__, __LINE__); printf(__VA_ARGS__); printf("\n"); } } while (0)

static uint32_t rng_state = 12345;
static uint32_t rnd() { rng_state = rng_state * 1103515245u + 12345u; return rng_state >> 8; }

// ---------------------------------------------------------------------------
// Simulated network between exactly two endpoints

struct Net
{
	struct Msg { uint64_t at; int to; std::vector<uint8_t> data; };
	std::vector<Msg> inflight;
	uint64_t now = 0;
	int      loss_pct = 0;
	uint32_t delay_ms = 2, jitter_ms = 0;
	bool     cut = false;
	std::function<bool(int from, const uint8_t *, size_t)> drop_if;   // targeted drops

	void deliver(int from, const uint8_t *b, size_t n)
	{
		if (cut) return;
		if (drop_if && drop_if(from, b, n)) return;
		if (loss_pct && (int)(rnd() % 100) < loss_pct) return;
		uint64_t at = now + delay_ms + (jitter_ms ? rnd() % (2 * jitter_ms + 1) : 0) - (jitter_ms ? jitter_ms : 0);
		inflight.push_back({at, 1 - from, std::vector<uint8_t>(b, b + n)});
	}

	int take(int to, uint8_t *buf, size_t cap)
	{
		// earliest due message first: jitter reorders packets
		int best = -1;
		for (size_t i = 0; i < inflight.size(); i++)
			if (inflight[i].to == to && inflight[i].at <= now && (best < 0 || inflight[i].at < inflight[best].at)) best = (int)i;
		if (best < 0) return -1;
		size_t n = inflight[best].data.size() < cap ? inflight[best].data.size() : cap;
		memcpy(buf, inflight[best].data.data(), n);
		inflight.erase(inflight.begin() + best);
		return (int)n;
	}
};

struct End : Transport
{
	Net *net; int me;
	End(Net *n, int i) : net(n), me(i) {}
	void send(const uint8_t *b, size_t n) override { net->deliver(me, b, n); }
	int  recv(uint8_t *b, size_t cap) override { return net->take(me, b, cap); }
	void lock_peer() override {}
};

static LocalInfo make_info(System sys = SYS_NES)
{
	LocalInfo li {};
	li.system = sys;
	li.snes.wram = 1;
	li.snes.aram = 3;
	memcpy(li.core_build, sys == SYS_SNES ? "SNES_20261103___" : sys == SYS_GB2P ? "GAMEBOY2P_261107"
	                     : sys == SYS_ARCADE ? "v4f2a91c_jtbubl_" : sys == SYS_NEOGEO ? "NEOGEO_261114___" : "NES_20261030____", 16);
	if (sys == SYS_ARCADE) memcpy(li.rom2_md5, li.rom_md5, 16), li.dip = 0xFFFF;
	memset(li.rom_md5, 0xAB, 16);
	memset(li.rom2_md5, 0xCD, 16);
	li.rtc_time = 1800000000u;
	li.settings.ram_clear = 1;
	li.settings.cheats_off = 1;
	li.settings.sys_type = 0;
	li.rom_region = 0;
	return li;
}

// Runs host+join until both have played `frames` frames or something ends.
struct Pair
{
	Net net;
	End ea { &net, 0 }, eb { &net, 1 };
	FakeFpga fa, fb;
	Session a, b;
	uint64_t now = 0;

	Pair(uint8_t delay = 3, Timing t = Timing(), System sa = SYS_NES, System sb = SYS_NES)
		: fa(0, sa), fb(1, sb),
		  a(M_HOST, delay, fa.mb, &ea, nullptr, 0x42, t),
		  b(M_JOIN, 2, fb.mb, &eb, nullptr, 0, t)
	{
		a.set_local(make_info(sa));
		b.set_local(make_info(sb));
	}

	void step()
	{
		now++;
		net.now = now;
		fa.step(now); fb.step(now);
		a.step(now); b.step(now);
		// the main thread's ROM reload takes a little while
		if (a.reload_requested() && (now % 50) == 0) a.reload_done(now);
		if (b.reload_requested() && (now % 70) == 0) b.reload_done(now);
	}

	bool run_until(std::function<bool()> done, uint64_t limit_ms)
	{
		uint64_t end = now + limit_ms;
		while (now < end && !done()) step();
		return done();
	}
};

// ---------------------------------------------------------------------------

static void test_packets()
{
	printf("packets\n");
	uint8_t buf[MAX_PACKET];
	Packet p {}, q;

	p.type = P_INPUT; p.session = 7; p.input.first_frame = 0xDEADBEEF; p.input.count = 3;
	p.input.joy[0] = 1; p.input.joy[1] = 2; p.input.joy[2] = 3;
	size_t n = encode(p, buf, sizeof(buf));
	CHECK(n == 4 + 2 + 4 + 1 + 3);
	CHECK(decode(buf, n, &q) && q.type == P_INPUT && q.session == 7 && q.input.first_frame == 0xDEADBEEF && q.input.count == 3 && q.input.joy[2] == 3);
	CHECK(!decode(buf, n - 1, &q));                   // truncated
	buf[n] = 0; CHECK(!decode(buf, n + 1, &q));       // trailing byte
	buf[0] ^= 1; CHECK(!decode(buf, n, &q));          // bad magic

	p.input.count = 0;  CHECK(encode(p, buf, sizeof(buf)) == 0);
	p.input.count = 17; CHECK(encode(p, buf, sizeof(buf)) == 0);

	Packet h {}; h.type = P_HELLO_ACK; h.session = 9; h.hello.version = 1; h.hello.settings = 0x1234; h.hello.delay = 4; h.hello.accept = 1; h.hello.reason = 0;
	memset(h.hello.rom_md5, 0x5A, 16);
	n = encode(h, buf, sizeof(buf));
	CHECK(n > 0 && decode(buf, n, &q) && q.hello.settings == 0x1234 && q.hello.delay == 4 && q.hello.accept == 1 && q.hello.rom_md5[15] == 0x5A);

	Packet c {}; c.type = P_CRC; c.crc.frame = 77; c.crc.crc = 0xCAFEF00D;
	n = encode(c, buf, sizeof(buf));
	CHECK(decode(buf, n, &q) && q.crc.frame == 77 && q.crc.crc == 0xCAFEF00D);

	// a count field claiming more bytes than the packet holds must not be read
	uint8_t evil[] = {0x4E, 0x4E, 0x50, 0x31, P_INPUT, 1, 0, 0, 0, 0, 16, 1, 2};
	CHECK(!decode(evil, sizeof(evil), &q));

	// fuzz: random buffers never crash and rarely decode
	int ok = 0;
	for (int i = 0; i < 200000; i++)
	{
		size_t len = rnd() % 80;
		for (size_t k = 0; k < len; k++) buf[k] = (uint8_t)rnd();
		if (i & 1) { buf[0] = 0x4E; buf[1] = 0x4E; buf[2] = 0x50; buf[3] = 0x31; }
		ok += decode(buf, len, &q);
	}
	printf("  fuzz: %d of 200000 random buffers decoded\n", ok);
}

static void test_mailbox_words()
{
	printf("mailbox words\n");
	uint64_t w = input_word(0x12345, 0x5A, 0x81, 0x42);
	CHECK((uint32_t)w == ((0x2345u << 16) | (0x5A << 8) | 0x81));
	CHECK((uint32_t)(w >> 32) == ((0x2345u << 16) | (0x5A << 8) | 0x42));

	uint8_t j;
	uint32_t half = (7u << 16) | (0x5A << 8) | 0x99;
	CHECK(decode_local((uint64_t)half << 32 | half, 7, 0x5A, &j) && j == 0x99);
	CHECK(!decode_local((uint64_t)half << 32 | half, 8, 0x5A, &j));            // wrong frame
	CHECK(!decode_local((uint64_t)half << 32 | half, 7, 0x5B, &j));            // wrong session
	uint32_t old = (((7u - 256) & 0xFFFF) << 16) | (0x5A << 8) | 0x11;   // entry from 256 frames ago
	CHECK(!decode_local((uint64_t)half << 32 | (old & 0xFFFFFFFF), 7, 0x5A, &j)); // torn
	CHECK(!decode_local(INVALID_WORD, 0, 0, &j));
	CHECK(!decode_local(INVALID_WORD, 0xFFFF, 0, &j));

	uint32_t c;
	CHECK(decode_crc(((uint64_t)(3u << 16 | 0xCAFE) << 32) | (3u << 16 | 0xF00D), 3, &c) && c == 0xCAFEF00D);
	CHECK(!decode_crc(((uint64_t)(3u << 16 | 0xCAFE) << 32) | (4u << 16 | 0xF00D), 3, &c));

	Status s = decode_status((uint64_t)1234 << 32 | (uint64_t)FS_RUN << 24 | (uint64_t)FE_RELOAD << 16 | 9);
	CHECK(s.frame == 1234 && s.state == FS_RUN && s.error == FE_RELOAD && s.stalls == 9);
}

static void test_settings()
{
	printf("settings and ROM checks\n");
	Settings s {}; s.ram_clear = 1; s.cheats_off = 1;
	CHECK(check_local(s, 0, 2) == REJ_OK);
	CHECK(check_local(s, 0, 1) == REJ_DELAY);
	CHECK(check_local(s, 0, 16) == REJ_DELAY);
	s.ram_clear = 0; CHECK(check_local(s, 0, 3) == REJ_RAM_CLEAR);
	s.ram_clear = 3; CHECK(check_local(s, 0, 3) == REJ_RAM_CLEAR);
	// cheats are forced off by the core; the hidden OSD option (status[20]=0) must not refuse
	s.ram_clear = 2; s.cheats_off = 0; CHECK(check_local(s, 0, 3) == REJ_OK);
	{ Settings a = s, b = s; a.cheats_off = 0; b.cheats_off = 1; CHECK(pack_settings(a) == pack_settings(b)); }
	s.cheats_off = 1; s.sys_type = 3; CHECK(check_local(s, 0, 3) == REJ_SYSTEM);
	{
		char p[512];
		recording_path(p, sizeof(p), "", "../usb0/games/NES/Gun.Smoke (USA) (Co-op).nes");
		CHECK(!strcmp(p, "netplay/Gun.Smoke (USA) (Co-op).npr"));
		recording_path(p, sizeof(p), nullptr, "games/NES/v1.2.nes");      // only the last dot
		CHECK(!strcmp(p, "netplay/v1.2.npr"));
		recording_path(p, sizeof(p), "", "noext");
		CHECK(!strcmp(p, "netplay/noext.npr"));
		recording_path(p, sizeof(p), "", "");
		CHECK(!strcmp(p, "netplay/rec.npr"));
		recording_path(p, sizeof(p), "netplay/mine.npr", "games/NES/x.nes"); // file= wins
		CHECK(!strcmp(p, "netplay/mine.npr"));
	}
	s.sys_type = 4; CHECK(check_local(s, 0, 3) == REJ_SYSTEM);
	s.sys_type = 0; CHECK(check_local(s, 2, 3) == REJ_SYSTEM);
	s.sys_type = 2; CHECK(check_local(s, 2, 3) == REJ_OK);      // forced PAL is fine

	uint8_t h[16] = {'N', 'E', 'S', 0x1A};
	CHECK(rom_region_from_header(h, 16, "nes") == 0);
	h[7] = 0x08; h[12] = 1; CHECK(rom_region_from_header(h, 16, "nes") == 1);
	h[12] = 2; CHECK(rom_region_from_header(h, 16, "nes") == 0);   // multi-region, e.g. SMB (World): NTSC like the core
	h[12] = 3; CHECK(rom_region_from_header(h, 16, "nes") == 2);
	h[7] = 0x09; CHECK(rom_region_from_header(h, 16, "nes") == 3);
	CHECK(rom_region_from_header(h, 16, "FDS") == 3);
	CHECK(rom_region_from_header(h, 8, "nes") == 3);

	Settings x {}, y {}; y.overscan = 1;
	CHECK(pack_settings(x) != pack_settings(y));
}

static void check_same_inputs(Pair &P, uint8_t delay)
{
	size_t n = P.fa.seen.size() < P.fb.seen.size() ? P.fa.seen.size() : P.fb.seen.size();
	int bad = 0;
	for (size_t f = 0; f < n; f++) if (P.fa.seen[f] != P.fb.seen[f]) bad++;
	CHECKM(bad == 0, "%d of %zu frames saw different inputs", bad, n);
	CHECK(P.fa.seen[0] == std::make_pair((uint16_t)0, (uint16_t)0));
	CHECK(P.fa.seen.size() > delay);
	(void)delay;
}

static void test_session_clean()
{
	printf("session: clean LAN\n");
	Pair P(3);
	bool ok = P.run_until([&] { return P.fa.frame >= 3000 && P.fb.frame >= 3000; }, 120000);
	CHECKM(ok, "did not reach 3000 frames: A %s / B %s", P.a.message(), P.b.message());
	CHECK(P.a.phase() == PH_RUN && P.b.phase() == PH_RUN);
	CHECK(P.b.delay() == 3);                         // the host's delay wins
	CHECK(P.a.session_id() == 0x42 && P.b.session_id() == 0x42);
	CHECKM(P.a.crc_checked() > 2900, "only %u CRCs compared", P.a.crc_checked());
	CHECKM(P.fa.stalls == 0 && P.fb.stalls == 0, "stalls on a clean LAN: %u/%u", P.fa.stalls, P.fb.stalls);
	check_same_inputs(P, 3);

	// port mapping and delay: frame f sees host LOCAL[f-D] as player 1 and
	// join LOCAL[f-D] as player 2 (symmetric bugs would not desync, so check)
	int wrong = 0, nonzero = 0;
	for (size_t f = 3; f < 2900; f++)
	{
		if (P.fa.seen[f].first != P.fa.posted[f - 3] || P.fa.seen[f].second != P.fb.posted[f - 3]) wrong++;
		if (P.fa.seen[f].first != P.fa.seen[f].second) nonzero++;
	}
	CHECKM(wrong == 0, "%d frames with wrong port or delay", wrong);
	CHECK(nonzero > 1000);       // the two pads really differ
}

static void test_session_lossy()
{
	printf("session: 5%% loss, 30+-10 ms\n");
	rng_state = 777;
	Pair P(4);
	P.net.loss_pct = 5; P.net.delay_ms = 30; P.net.jitter_ms = 10;
	bool ok = P.run_until([&] { return P.fa.frame >= 3000 && P.fb.frame >= 3000; }, 300000);
	CHECKM(ok, "did not reach 3000 frames: A '%s' B '%s'", P.a.message(), P.b.message());
	CHECK(!P.a.failed() && !P.b.failed());
	CHECKM(P.a.crc_checked() > 2500, "only %u CRCs compared", P.a.crc_checked());
	check_same_inputs(P, 4);
	printf("  stalls A=%u B=%u over %u frames\n", P.fa.stalls, P.fb.stalls, P.fa.frame);
	CHECKM(P.fa.stalls < 300, "too many stalls: %u", P.fa.stalls);
}

static void test_reject_rom()
{
	printf("handshake: different ROM\n");
	Pair P(3);
	LocalInfo ia = make_info(), ib = make_info();
	ib.rom_md5[0] ^= 1;
	P.a.set_local(ia); P.b.set_local(ib);
	P.run_until([&] { return P.b.phase() == PH_DONE; }, 5000);
	CHECK(P.b.failed());
	CHECKM(strstr(P.b.message(), "Different ROM") != nullptr, "join says '%s'", P.b.message());
	CHECK(P.a.phase() == PH_HANDSHAKE);              // host keeps waiting
	CHECK(P.fa.state == FS_IDLE && P.fb.state == FS_IDLE);   // nothing armed
}

static void test_desync()
{
	printf("desync detection\n");
	Pair P(3);
	P.fb.corrupt_crc_at = 500;
	P.run_until([&] { return P.a.phase() == PH_DONE && P.b.phase() == PH_DONE; }, 60000);
	CHECKM(strstr(P.a.message(), "DESYNC at frame 500") || strstr(P.b.message(), "DESYNC at frame 500"),
	       "A '%s' B '%s'", P.a.message(), P.b.message());
	CHECK(P.a.failed() && P.b.failed());
	for (int i = 0; i < 5; i++) P.step();            // let the cores see CTRL=0
	CHECK(P.fa.state == FS_IDLE && P.fb.state == FS_IDLE);   // cores released to local play
}

static void test_connection_lost()
{
	printf("connection lost\n");
	Pair P(3);
	P.run_until([&] { return P.fa.frame >= 300; }, 60000);
	P.net.cut = true;
	uint64_t t0 = P.now;
	P.run_until([&] { return P.a.phase() == PH_DONE && P.b.phase() == PH_DONE; }, 20000);
	CHECKM(strstr(P.a.message(), "connection lost") != nullptr, "A '%s'", P.a.message());
	CHECKM(P.now - t0 < 7000, "took %llu ms", (unsigned long long)(P.now - t0));
}

static void test_outage_recovers()
{
	printf("half-second outage, then recovery\n");
	Pair P(2);
	P.run_until([&] { return P.fa.frame >= 300; }, 60000);
	P.net.cut = true;
	for (int i = 0; i < 500; i++) P.step();          // both sides stall, nothing new to send
	P.net.cut = false;
	bool ok = P.run_until([&] { return P.fa.frame >= 600 && P.fb.frame >= 600; }, 30000);
	CHECKM(ok && !P.a.failed() && !P.b.failed(), "A '%s' B '%s'", P.a.message(), P.b.message());
	CHECK(P.fa.stalls > 0);
	check_same_inputs(P, 2);
}

static void test_bye()
{
	printf("other player quits\n");
	Pair P(3);
	P.run_until([&] { return P.fa.frame >= 200; }, 60000);
	P.a.stop(P.now, "Netplay: stopped");
	CHECK(!P.a.failed());
	P.run_until([&] { return P.b.phase() == PH_DONE; }, 1000);
	CHECKM(strstr(P.b.message(), "other player left") != nullptr, "B '%s'", P.b.message());
}

static void test_lost_ack()
{
	printf("handshake: first HELLO_ACK lost\n");
	Pair P(3);
	int dropped = 0;
	P.net.drop_if = [&](int from, const uint8_t *b, size_t n) {
		Packet q;
		if (from == 0 && decode(b, n, &q) && q.type == P_HELLO_ACK && dropped < 2) { dropped++; return true; }
		return false;
	};
	bool ok = P.run_until([&] { return P.fa.frame >= 100 && P.fb.frame >= 100; }, 60000);
	CHECKM(ok, "A '%s' B '%s'", P.a.message(), P.b.message());
	CHECK(dropped == 2);
	check_same_inputs(P, 3);
}

static void test_record_replay()
{
	printf("record, then replay\n");
	Recording rec;
	{
		FakeFpga f(0);
		Session s(M_RECORD, 2, f.mb, nullptr, &rec, 0x31);
		s.set_local(make_info());
		uint64_t now = 0;
		while (f.frame < 1500 && now < 100000)
		{
			now++;
			f.step(now); s.step(now);
			if (s.reload_requested()) s.reload_done(now);
		}
		s.stop(now, "Netplay: recording saved");
		CHECK(rec.joy.size() >= 1500 && rec.crc.size() >= 1499);
	}
	printf("  recorded %zu frames, %zu CRCs\n", rec.joy.size(), rec.crc.size());

	for (int corrupt = 0; corrupt < 2; corrupt++)
	{
		FakeFpga f(1);                                  // different live pad: must be ignored
		if (corrupt) f.corrupt_crc_at = 1000;
		Session s(M_REPLAY, 2, f.mb, nullptr, &rec, 0x77);
		s.set_local(make_info());
		uint64_t now = 0;
		while (s.phase() != PH_DONE && now < 100000)
		{
			now++;
			f.step(now); s.step(now);
			if (s.reload_requested()) s.reload_done(now);
		}
		if (!corrupt)
		{
			CHECKM(!s.failed() && strstr(s.message(), "replay OK"), "replay: '%s'", s.message());
			CHECK(s.crc_checked() == rec.crc.size());
		}
		else CHECKM(s.failed() && strstr(s.message(), "replay DESYNC at frame 1000"), "corrupt replay: '%s'", s.message());
	}
}

static void test_ring_clear_is_invalid()
{
	printf("rings are cleared to words that never decode (review C3)\n");
	FakeFpga f(0);
	f.frame_ms = 1000000;                          // core never posts anything
	Session s(M_RECORD, 2, f.mb, nullptr, nullptr, 0x21);
	s.set_local(make_info());
	for (uint64_t now = 1; now < 200; now++) { f.step(now); s.step(now); if (s.reload_requested()) s.reload_done(now); }
	uint32_t c; uint8_t j;
	CHECK(!decode_crc(f.mb.rd(ring_off(MB_CRC, 0)), 0, &c));
	CHECK(!decode_local(f.mb.rd(ring_off(MB_LOCAL, 0)), 0, 0x21, &j));
	CHECK(f.mb.rd(MB_CTRL) >> 32 == CTRL_MAGIC);
}

static void test_restart_rearms()
{
	printf("a new session right after the last one re-arms the core (review M6)\n");
	FakeFpga f(0);
	Recording rec;
	Session *s = new Session(M_RECORD, 2, f.mb, nullptr, &rec, 0x31);
	s->set_local(make_info());
	uint64_t now = 0;
	while (f.frame < 100 && now < 20000) { now++; f.step(now); s->step(now); if (s->reload_requested()) s->reload_done(now); }
	CHECK(f.state == FS_RUN);
	// what the netplay thread does on a new ROM: stop and re-create in one go,
	// before the core has had a chance to look at CTRL
	s->stop(now, "Netplay: new ROM");
	delete s;
	Recording rec2;
	s = new Session(M_RECORD, 2, f.mb, nullptr, &rec2, 0x33);
	s->set_local(make_info());
	uint64_t t0 = now;
	while (s->phase() != PH_RUN && now < t0 + 10000) { now++; s->step(now); f.step(now); if (s->reload_requested()) s->reload_done(now); }
	CHECKM(s->phase() == PH_RUN, "second session stuck: '%s'", s->message());
	CHECK(f.sess == 0x33);
	delete s;
}

static void test_replay_uses_recorded_delay()
{
	printf("replay uses the recording's delay (review m2)\n");
	Recording rec;
	{
		FakeFpga f(0);
		Session s(M_RECORD, 5, f.mb, nullptr, &rec, 0x41);
		s.set_local(make_info());
		uint64_t now = 0;
		while (f.frame < 300 && now < 30000) { now++; f.step(now); s.step(now); if (s.reload_requested()) s.reload_done(now); }
		s.stop(now, "done");
	}
	CHECK(rec.delay == 5);
	FakeFpga f(1);
	Session s(M_REPLAY, 2, f.mb, nullptr, &rec, 0x42);   // ini says 2, recording says 5
	s.set_local(make_info());
	uint64_t now = 0;
	while (s.phase() != PH_DONE && now < 30000) { now++; f.step(now); s.step(now); if (s.reload_requested()) s.reload_done(now); }
	CHECKM(!s.failed() && strstr(s.message(), "replay OK"), "'%s'", s.message());
}

static void test_core_without_netplay()
{
	printf("core without netplay support\n");
	FakeFpga f(0);
	f.mb.wr(MB_MAGIC, 0);                               // upstream core: no MAGIC
	Net net; End e(&net, 0);
	Session s(M_HOST, 3, f.mb, &e, nullptr, 1);
	s.set_local(make_info());
	for (uint64_t now = 1; now < 5000; now++) { f.step(now); s.step(now); }
	CHECK(s.phase() == PH_WAIT_CORE);
	CHECK(f.mb.rd(MB_CTRL) == 0);                       // never touched
}

static void test_bad_local_settings()
{
	printf("local settings refused before arming\n");
	FakeFpga f(0);
	Net net; End e(&net, 0);
	Session s(M_HOST, 3, f.mb, &e, nullptr, 1);
	LocalInfo li = make_info(); li.settings.ram_clear = 3;   // Random
	s.set_local(li);
	for (uint64_t now = 1; now < 100; now++) { f.step(now); s.step(now); }
	CHECK(s.failed() && strstr(s.message(), "RAM Clear"));
	CHECK(f.mb.rd(MB_CTRL) == 0);
}

// ---------------------------------------------------------------------------
// SNES (SPEC.md 10)

static void test_snes_words()
{
	printf("snes: mailbox words\n");
	uint64_t w = input_word(SYS_SNES, 0x12345, 0x5A, 0xABC, 0x123);
	CHECK((uint32_t)w == ((0x345u << 20) | (0x5Au << 12) | 0xABC));
	CHECK((uint32_t)(w >> 32) == ((0x345u << 20) | (0x5Au << 12) | 0x123));
	CHECK(input_word(SYS_NES, 7, 0x5A, 0x81, 0x42) == input_word(7, 0x5A, 0x81, 0x42));   // NES unchanged

	uint16_t j;
	uint32_t half = (7u << 20) | (0x5Au << 12) | 0xFED;
	CHECK(decode_local(SYS_SNES, (uint64_t)half << 32 | half, 7, 0x5A, &j) && j == 0xFED);
	CHECK(!decode_local(SYS_SNES, (uint64_t)half << 32 | half, 8, 0x5A, &j));
	CHECK(!decode_local(SYS_SNES, (uint64_t)half << 32 | half, 7, 0x5B, &j));
	CHECK(!decode_local(SYS_SNES, (uint64_t)half << 32 | (half ^ 1), 7, 0x5A, &j));   // torn
	CHECK(decode_local(SYS_SNES, (uint64_t)half << 32 | half, 7 + 4096, 0x5A, &j));   // 12-bit tag: 4096 frames apart look the same (the ring has 256)
	CHECK(!decode_local(SYS_SNES, INVALID_WORD, 0, 0, &j));
	CHECK(!decode_local(SYS_SNES, INVALID_WORD, 0xFFF, 0, &j));
	CHECK(mailbox_phys(SYS_SNES) == 0x3FC00000 && mailbox_phys(SYS_NES) == 0x3C000000);
	CHECK(mailbox_magic(SYS_SNES) == 0x3130504E53454E53ULL);
}

static void test_snes_packets()
{
	printf("snes: packets\n");
	uint8_t buf[MAX_PACKET];
	Packet p {}, q;
	p.type = P_INPUT; p.session = 7; p.input.first_frame = 9; p.input.count = 3;
	p.input.joy[0] = 0xFFF; p.input.joy[1] = 0x800; p.input.joy[2] = 0x001;
	size_t n = encode(p, buf, sizeof(buf), true);
	CHECK(n == 4 + 2 + 4 + 1 + 2 * 3);
	CHECK(decode(buf, n, &q, true) && q.input.count == 3 && q.input.joy[0] == 0xFFF && q.input.joy[1] == 0x800);
	CHECK(!decode(buf, n, &q, false));            // a NES peer never reads it as narrow
	size_t nn = encode(p, buf, sizeof(buf), false);
	CHECK(nn == 4 + 2 + 4 + 1 + 3 && buf[11] == 0xFF);   // NES keeps one byte per sample

	Packet h {}; h.type = P_HELLO; h.hello.version = 1; h.hello.delay = 3;
	CHECK(encode(h, buf, sizeof(buf)) == 4 + 2 + 1 + 48 + 4 + 1);    // NES HELLO: unchanged length
	h.hello.version = PROTO_VERSION_SNES; h.hello.system = SYS_SNES;
	n = encode(h, buf, sizeof(buf));
	CHECK(n == 4 + 2 + 1 + 1 + 48 + 4 + 1 && buf[7] == SYS_SNES);
	CHECK(decode(buf, n, &q) && q.hello.version == 2 && q.hello.system == SYS_SNES && q.hello.delay == 3);
}

static void test_snes_session()
{
	printf("snes: session over a lossy link\n");
	Pair P(3, Timing(), SYS_SNES, SYS_SNES);
	rng_state = 4242;
	P.net.loss_pct = 5; P.net.delay_ms = 30; P.net.jitter_ms = 10;
	bool ok = P.run_until([&] { return P.fa.frame >= 2000 && P.fb.frame >= 2000; }, 120000);
	CHECKM(ok, "did not reach 2000 frames: A %s / B %s", P.a.message(), P.b.message());
	CHECK(P.a.phase() == PH_RUN && P.b.phase() == PH_RUN);
	check_same_inputs(P, 3);
	int wrong = 0, wide = 0;
	for (size_t f = 3; f < 1900; f++)
	{
		if (P.fa.seen[f].first != P.fa.posted[f - 3] || P.fa.seen[f].second != P.fb.posted[f - 3]) wrong++;
		if (P.fa.seen[f].first > 0xFF || P.fa.seen[f].second > 0xFF) wide++;
	}
	CHECKM(wrong == 0, "%d frames with wrong port or delay", wrong);
	CHECKM(wide > 500, "only %d frames used buttons above bit 7", wide);   // all 12 bits get across
}

static void test_snes_vs_nes()
{
	printf("snes: host SNES, join NES\n");
	Pair P(3, Timing(), SYS_SNES, SYS_NES);
	P.run_until([&] { return P.a.failed() && P.b.failed(); }, 20000);
	CHECKM(P.b.failed() && strstr(P.b.message(), "another console"), "join: %s", P.b.message());
	CHECK(P.fa.frame == 0 && P.fb.frame == 0);
}

static void test_nes_join_snes_host()
{
	printf("snes: host SNES, join NES (version 1 HELLO)\n");
	Pair P(3, Timing(), SYS_SNES, SYS_NES);
	int acks = 0, v1_acks = 0;
	P.net.drop_if = [&](int from, const uint8_t *b, size_t n) {
		if (from == 0 && n > 6 && b[4] == P_HELLO_ACK)
		{
			acks++;
			// exactly the version 1 layout an old NES build or Mesen decodes
			if (n == 4 + 2 + 1 + 48 + 4 + 1 + 2 && b[6] == PROTO_VERSION && b[n - 1] == REJ_OTHER_SYSTEM) v1_acks++;
		}
		return false;
	};
	P.run_until([&] { return P.b.failed(); }, 20000);
	CHECKM(acks > 0 && acks == v1_acks, "%d of %d refusals in version 1 format", v1_acks, acks);
	CHECKM(P.b.failed() && strstr(P.b.message(), "another console"), "join: %s", P.b.message());
}

static void test_snes_settings()
{
	printf("snes: settings\n");
	SnesSettings s {}; s.wram = 1; s.aram = 3;
	CHECK(check_local(s, 0, 3) == REJ_OK);
	s.wram = 0; s.aram = 2; CHECK(check_local(s, 0, 3) == REJ_OK);    // all fill patterns are fixed
	s.aram = 1; CHECK(check_local(s, 1, 3) == REJ_CHIP);
	CHECK(check_local(s, 0, 1) == REJ_DELAY);
	SnesSettings x {}, y {}; y.aclk = 1;
	CHECK(pack_settings(x) != pack_settings(y));
	y = x; y.region = 2; CHECK(pack_settings(x) != pack_settings(y));
}

// ---------------------------------------------------------------------------
// Game Boy 2P (SPEC.md 11)

static void test_gb2p_words()
{
	printf("gb2p: mailbox words and CTRL\n");
	CHECK(input_word(SYS_GB2P, 7, 0x5A, 0x81, 0x42) == input_word(7, 0x5A, 0x81, 0x42));   // as NES
	CHECK(input_word(SYS_GB2P, 7, 0x5A, 0x181, 0) == input_word(7, 0x5A, 0x81, 0));       // 8 bits
	CHECK(mailbox_phys(SYS_GB2P) == 0x3C000000);
	CHECK(mailbox_magic(SYS_GB2P) == 0x3130504E50324247ULL);   // "GB2PNP01" as rtl/netplay.sv
	CHECK(ctrl_word(true, true, 9, true) == (0x4C525443ULL << 32 | 9 << 8 | 7));
	CHECK(ctrl_word(true, false, 9) == (0x4C525443ULL << 32 | 9 << 8 | 1));
	CHECK(ctrl_word(false, true, 9, true) == 0);
}

static void test_gb2p_packets()
{
	printf("gb2p: packets\n");
	uint8_t buf[MAX_PACKET];
	Packet h {}, q;
	h.type = P_HELLO_ACK; h.session = 3; h.hello.version = PROTO_VERSION_GB2P; h.hello.system = SYS_GB2P;
	memset(h.hello.rom_md5, 1, 16); memset(h.hello.sav_md5, 2, 16);
	memset(h.hello.rom2_md5, 3, 16); memset(h.hello.boot_md5, 4, 16);
	h.hello.rtc_time = 0x89ABCDEF; h.hello.settings = 0x155; h.hello.delay = 5; h.hello.accept = 1;
	size_t n = encode(h, buf, sizeof(buf));
	CHECK(n == 4 + 2 + 1 + 1 + 48 + 32 + 4 + 4 + 1 + 2 && buf[7] == SYS_GB2P);
	// rom2_md5, boot_md5, rtc_time right after sav_md5
	CHECK(buf[56] == 3 && buf[72] == 4 && buf[88] == 0xEF && buf[91] == 0x89);
	CHECK(decode(buf, n, &q) && q.hello.version == 3 && q.hello.system == SYS_GB2P
	      && q.hello.rom2_md5[15] == 3 && q.hello.boot_md5[0] == 4 && q.hello.rtc_time == 0x89ABCDEF
	      && q.hello.settings == 0x155 && q.hello.delay == 5 && q.hello.accept == 1);
	CHECK(!decode(buf, n - 1, &q));               // truncated
	h.hello.version = PROTO_VERSION_SNES;         // a version 2 HELLO has none of them
	CHECK(encode(h, buf, sizeof(buf)) == 4 + 2 + 1 + 1 + 48 + 4 + 1 + 2);

	Packet p {};
	p.type = P_INPUT; p.session = 7; p.input.first_frame = 9; p.input.count = 2;
	p.input.joy[0] = 0xFF; p.input.joy[1] = 0x01;
	n = encode(p, buf, sizeof(buf), wide_input(SYS_GB2P));
	CHECK(n == 4 + 2 + 4 + 1 + 2 * 2);            // u16 samples, as SNES
}

static void test_gb2p_settings()
{
	printf("gb2p: settings\n");
	GbSettings s {};
	CHECK(check_local(s, 0, 3) == REJ_OK);
	s.system = 2; CHECK(check_local(s, 0, 3) == REJ_OK);
	s.system = 3; CHECK(check_local(s, 0, 3) == REJ_SYSTEM);    // MegaDuck
	s.system = 0; CHECK(check_local(s, 1, 3) == REJ_SYSTEM);    // a .bin (MegaDuck) cart
	CHECK(check_local(s, 0, 16) == REJ_DELAY);
	GbSettings base {};
	uint32_t seen[10];
	GbSettings v[9] = {};
	v[0].system = 1; v[1].mapper = 4; v[2].extra_spr = 1; v[3].gba_mode = 1;
	v[4].fast_boot = 1; v[5].audio_mode = 1; v[6].dupe_save = 1;
	v[7].ext1 = 1; v[8].ext2 = 1;                 // .gb (DMG) vs .gbc (GBC) with System Auto
	seen[9] = pack_settings(base);
	for (int i = 0; i < 9; i++)
	{
		seen[i] = pack_settings(v[i]);
		CHECKM(seen[i] != seen[9], "setting %d does not change the packed value", i);
		for (int j = 0; j < i; j++) CHECK(seen[i] != seen[j]);
	}
}

static void test_gb2p_session()
{
	printf("gb2p: session over a lossy link\n");
	Pair P(3, Timing(), SYS_GB2P, SYS_GB2P);
	LocalInfo jb = make_info(SYS_GB2P);
	jb.rtc_time = 1700000000u;                    // the join's clock is off: the host's wins
	P.b.set_local(jb);
	rng_state = 777;
	P.net.loss_pct = 5; P.net.delay_ms = 30; P.net.jitter_ms = 10;
	bool ok = P.run_until([&] { return P.fa.frame >= 2000 && P.fb.frame >= 2000; }, 120000);
	CHECKM(ok, "did not reach 2000 frames: A %s / B %s", P.a.message(), P.b.message());
	check_same_inputs(P, 3);
	int wrong = 0;
	for (size_t f = 3; f < 1900; f++)
		if (P.fa.seen[f].first != P.fa.posted[f - 3] || P.fa.seen[f].second != P.fb.posted[f - 3]) wrong++;
	CHECKM(wrong == 0, "%d frames with wrong port or delay", wrong);
	CHECKM(!P.fa.join && P.fb.join, "CTRL[2]: host %d join %d", P.fa.join, P.fb.join);
	CHECKM(P.a.rtc_time() == 1800000000u && P.b.rtc_time() == 1800000000u, "rtc host %u join %u", P.a.rtc_time(), P.b.rtc_time());
}

static void test_gb2p_rejects()
{
	printf("gb2p: second ROM, boot ROM, other console\n");
	{
		Pair P(3, Timing(), SYS_GB2P, SYS_GB2P);
		LocalInfo jb = make_info(SYS_GB2P);
		jb.rom2_md5[0] ^= 1;
		P.b.set_local(jb);
		P.run_until([&] { return P.b.failed(); }, 20000);
		CHECKM(P.b.failed() && strstr(P.b.message(), "Different ROM"), "rom2: %s", P.b.message());
	}
	{
		Pair P(3, Timing(), SYS_GB2P, SYS_GB2P);
		LocalInfo jb = make_info(SYS_GB2P);
		jb.boot_md5[3] = 9;
		P.b.set_local(jb);
		P.run_until([&] { return P.b.failed(); }, 20000);
		CHECKM(P.b.failed() && strstr(P.b.message(), "settings"), "boot: %s", P.b.message());
	}
	{
		Pair P(3, Timing(), SYS_GB2P, SYS_GB2P);
		LocalInfo jb = make_info(SYS_GB2P);
		jb.gb.dupe_save = 1;
		P.b.set_local(jb);
		P.run_until([&] { return P.b.failed(); }, 20000);
		CHECKM(P.b.failed() && strstr(P.b.message(), "settings"), "settings: %s", P.b.message());
	}
	for (System other : { SYS_NES, SYS_SNES })
	{
		// GB2P host, older-protocol join: refused in the join's own format
		Pair P(3, Timing(), SYS_GB2P, other);
		int acks = 0, own_format = 0;
		size_t want = other == SYS_NES ? 4 + 2 + 1 + 48 + 4 + 1 + 2 : 4 + 2 + 1 + 1 + 48 + 4 + 1 + 2;
		P.net.drop_if = [&](int from, const uint8_t *b, size_t n) {
			if (from == 0 && n > 6 && b[4] == P_HELLO_ACK) { acks++; if (n == want && b[n - 1] == REJ_OTHER_SYSTEM) own_format++; }
			return false;
		};
		P.run_until([&] { return P.b.failed(); }, 20000);
		CHECKM(acks > 0 && acks == own_format, "join %d: %d of %d refusals in its format", other, own_format, acks);
		CHECKM(P.b.failed() && strstr(P.b.message(), "another console"), "join %d: %s", other, P.b.message());
	}
	{
		Pair P(3, Timing(), SYS_SNES, SYS_GB2P);       // the other way round
		P.run_until([&] { return P.b.failed(); }, 20000);
		CHECKM(P.b.failed() && strstr(P.b.message(), "another console"), "SNES host: %s", P.b.message());
		CHECK(P.fa.frame == 0 && P.fb.frame == 0);
	}
}

static void test_gb2p_record_replay()
{
	printf("gb2p: record and replay\n");
	Recording rec;
	rec.system = SYS_GB2P;
	FakeFpga f1(0, SYS_GB2P);
	Session r(M_RECORD, 4, f1.mb, nullptr, &rec, 9);
	r.set_local(make_info(SYS_GB2P));
	uint64_t now = 0;
	while (f1.frame < 600 && now < 60000)
	{
		now++;
		f1.step(now); r.step(now);
		if (r.reload_requested() && now % 40 == 0) r.reload_done(now);
	}
	r.stop(now, "done");
	CHECK(f1.frame >= 600 && !f1.join && rec.crc.size() >= 590 && r.rtc_time() == 1800000000u && rec.rtc_time == 1800000000u);

	FakeFpga f2(0, SYS_GB2P);
	f2.pad = [](uint64_t) { return (uint16_t)0x55; };   // the recording replaces the pad
	Session p(M_REPLAY, 2, f2.mb, nullptr, &rec, 9);
	LocalInfo later = make_info(SYS_GB2P);
	later.rtc_time = 1900000000u;                 // replayed later: the recording's clock wins
	p.set_local(later);
	now = 0;
	while (p.phase() != PH_DONE && now < 60000)
	{
		now++;
		f2.step(now); p.step(now);
		if (p.reload_requested() && now % 40 == 0) p.reload_done(now);
	}
	CHECKM(!p.failed() && strstr(p.message(), "replay OK"), "replay: %s", p.message());
	CHECKM(p.rtc_time() == 1800000000u, "replay rtc %u", p.rtc_time());
}

static void test_arcade_words()
{
	printf("arcade: mailbox words\n");
	// 12-bit samples with a 12-bit frame tag, as SNES
	CHECK(input_word(SYS_ARCADE, 0x12345, 0x5A, 0xABC, 0x123) == input_word(SYS_SNES, 0x12345, 0x5A, 0xABC, 0x123));
	uint16_t j = 0;
	uint32_t half = entry_tag(SYS_ARCADE, 7, 0x5A) | 0xFED;
	CHECK(decode_local(SYS_ARCADE, (uint64_t)half << 32 | half, 7, 0x5A, &j) && j == 0xFED);
	CHECK(mailbox_phys(SYS_ARCADE) == 0x3C000000);
	CHECK(mailbox_magic(SYS_ARCADE) == 0x3130504E44435241ULL);   // "ARCDNP01" as the core's netplay module
	CHECK(proto_version(SYS_ARCADE) == 4 && wide_input(SYS_ARCADE));
}

static void test_arcade_packets()
{
	printf("arcade: packets\n");
	uint8_t buf[MAX_PACKET];
	Packet h {}, q;
	h.type = P_HELLO_ACK; h.session = 3; h.hello.version = PROTO_VERSION_ARCADE; h.hello.system = SYS_ARCADE;
	memset(h.hello.rom_md5, 1, 16); memset(h.hello.rom2_md5, 1, 16);
	h.hello.rtc_time = 5; h.hello.dip = 0x0123456789ABCDEFULL; h.hello.delay = 4; h.hello.accept = 1;
	size_t n = encode(h, buf, sizeof(buf));
	CHECK(n == 4 + 2 + 1 + 1 + 48 + 32 + 4 + 8 + 4 + 1 + 2 && buf[7] == SYS_ARCADE);
	CHECK(buf[92] == 0xEF && buf[99] == 0x01);    // dip right after rtc_time
	CHECK(decode(buf, n, &q) && q.hello.version == 4 && q.hello.system == SYS_ARCADE
	      && q.hello.dip == 0x0123456789ABCDEFULL && q.hello.delay == 4 && q.hello.accept == 1);
	CHECK(!decode(buf, n - 1, &q));
	CHECK(check_local_arcade(0, 3) == REJ_OK && check_local_arcade(1, 3) == REJ_NVRAM && check_local_arcade(0, 1) == REJ_DELAY);
}

static void test_arcade_session()
{
	printf("arcade: session, host's DIP switches\n");
	Pair P(3, Timing(), SYS_ARCADE, SYS_ARCADE);
	LocalInfo jb = make_info(SYS_ARCADE);
	jb.dip = 0x00F7;                              // the join set other lives: the host's win
	P.b.set_local(jb);
	P.fa.pad = [](uint64_t t) { return (uint16_t)((t / 17) & 0xFFF); };
	P.fb.pad = [](uint64_t t) { return (uint16_t)((t / 23) * 5 & 0xFFF); };
	rng_state = 4242;
	P.net.loss_pct = 5; P.net.delay_ms = 30; P.net.jitter_ms = 10;
	bool ok = P.run_until([&] { return P.fa.frame >= 1500 && P.fb.frame >= 1500; }, 120000);
	CHECKM(ok, "did not reach 1500 frames: A %s / B %s", P.a.message(), P.b.message());
	check_same_inputs(P, 3);
	CHECKM(P.a.dip() == 0xFFFF && P.b.dip() == 0xFFFF, "dip host %llx join %llx",
	       (unsigned long long)P.a.dip(), (unsigned long long)P.b.dip());
	CHECKM(!P.fa.join && !P.fb.join, "CTRL[2] is Game Boy 2P only");
}

static void test_arcade_rejects()
{
	printf("arcade: other ROM set, core version, NVRAM, other console\n");
	{
		Pair P(3, Timing(), SYS_ARCADE, SYS_ARCADE);
		LocalInfo jb = make_info(SYS_ARCADE);
		jb.rom_md5[5] ^= 1; memcpy(jb.rom2_md5, jb.rom_md5, 16);
		P.b.set_local(jb);
		P.run_until([&] { return P.b.failed(); }, 20000);
		CHECKM(P.b.failed() && strstr(P.b.message(), "Different ROM set"), "rom: %s", P.b.message());
	}
	{
		Pair P(3, Timing(), SYS_ARCADE, SYS_ARCADE);
		LocalInfo jb = make_info(SYS_ARCADE);
		jb.core_build[3] ^= 1;                    // update_all gave one side a newer core
		P.b.set_local(jb);
		P.run_until([&] { return P.b.failed(); }, 20000);
		CHECKM(P.b.failed() && strstr(P.b.message(), "core version"), "core: %s", P.b.message());
	}
	{
		Pair P(3, Timing(), SYS_ARCADE, SYS_ARCADE);
		LocalInfo jb = make_info(SYS_ARCADE);
		jb.rom_region = 1;
		P.b.set_local(jb);
		P.run_until([&] { return P.b.failed(); }, 20000);
		CHECKM(P.b.failed() && strstr(P.b.message(), "NVRAM"), "nvram: %s", P.b.message());
		CHECK(P.fb.frame == 0);
	}
	for (System other : { SYS_NES, SYS_SNES, SYS_GB2P })
	{
		Pair P(3, Timing(), SYS_ARCADE, other);
		P.run_until([&] { return P.b.failed(); }, 20000);
		CHECKM(P.b.failed() && strstr(P.b.message(), "another console"), "join %d: %s", other, P.b.message());
		CHECK(P.fa.frame == 0 && P.fb.frame == 0);
	}
}

static void test_arcade_record_replay()
{
	printf("arcade: record and replay keep the DIP switches\n");
	Recording rec;
	rec.system = SYS_ARCADE;
	FakeFpga f1(0, SYS_ARCADE);
	Session r(M_RECORD, 4, f1.mb, nullptr, &rec, 9);
	LocalInfo li = make_info(SYS_ARCADE);
	li.dip = 0xBEEF;
	r.set_local(li);
	uint64_t now = 0;
	while (f1.frame < 600 && now < 60000)
	{
		now++;
		f1.step(now); r.step(now);
		if (r.reload_requested() && now % 40 == 0) r.reload_done(now);
	}
	r.stop(now, "done");
	CHECK(f1.frame >= 600 && rec.dip == 0xBEEF);

	FakeFpga f2(0, SYS_ARCADE);
	Session p(M_REPLAY, 2, f2.mb, nullptr, &rec, 9);
	p.set_local(make_info(SYS_ARCADE));          // other DIP switches now: the recording's win
	now = 0;
	while (p.phase() != PH_DONE && now < 60000)
	{
		now++;
		f2.step(now); p.step(now);
		if (p.reload_requested() && now % 40 == 0) p.reload_done(now);
	}
	CHECKM(!p.failed() && strstr(p.message(), "replay OK"), "replay: %s", p.message());
	CHECKM(p.dip() == 0xBEEF, "replay dip %llx", (unsigned long long)p.dip());
}

// Neo Geo (SPEC.md 14): the heartbeat in CTRL, the settings, the `ran` bit, and
// the session's start on a core armed before the ROM set loaded
static void test_neogeo()
{
	printf("neogeo: heartbeat, settings, pre-armed start, a heartbeat that stops\n");
	CHECK((uint32_t)ctrl_word(true, false, 0x5A, false, 0x1234) == 0x12345A01u);
	CHECK((uint32_t)(ctrl_word(true, true, 0x5A, false, 0x1234) >> 32) == CTRL_MAGIC);
	CHECK(ctrl_word(false, false, 0x5A, false, 0x1234) == 0);
	CHECK(mailbox_phys(SYS_NEOGEO) == 0x3FC00000 && mailbox_magic(SYS_NEOGEO) == MAGIC_NEOGEO && joy12(SYS_NEOGEO));
	CHECK(proto_version(SYS_NEOGEO) == PROTO_VERSION_ARCADE);
	CHECK(decode_status(1ull << 27 | 3ull << 24).ran && decode_status(1ull << 27 | 3ull << 24).state == FS_RUN);
	CHECK(!decode_status(3ull << 24).ran);
	{
		NeoSettings a {}, b {};
		CHECK(pack_settings(a) == pack_settings(b));
		b.sys_type = 1; CHECK(pack_settings(a) != pack_settings(b)); b = a;
		b.video = 1;    CHECK(pack_settings(a) != pack_settings(b)); b = a;
		b.bios_orig = 1; CHECK(pack_settings(a) != pack_settings(b)); b = a;
		b.dips = 4;     CHECK(pack_settings(a) != pack_settings(b));
	}
	CHECK(check_local_neogeo(0, 3) == REJ_OK && check_local_neogeo(1, 3) == REJ_SYSTEM && check_local_neogeo(0, 1) == REJ_DELAY);

	LocalInfo li = make_info(SYS_NEOGEO);
	// 1. Not armed before the load: the machine has run, no session
	{
		FakeFpga f(0, SYS_NEOGEO);
		Recording rec;
		Session r(M_RECORD, 3, f.mb, nullptr, &rec, 9);
		r.set_local(li);
		uint64_t now = 0;
		while (r.phase() != PH_DONE && now < 1000) { now++; r.step(now); f.step(now); }
		CHECKM(r.failed() && strstr(r.message(), "load the game again"), "not armed: %s", r.message());
	}
	// 2. Armed (session 0, a moving heartbeat) before the load: the session
	//    runs, and the core takes the session's id while it is armed
	{
		FakeFpga f(0, SYS_NEOGEO);
		Recording rec;
		uint64_t now = 0;
		for (uint16_t hb = 1; f.state != FS_ARMED && now < 100; hb++) { now++; f.mb.wr(MB_CTRL, ctrl_word(true, false, 0, false, hb)); f.step(now); }
		CHECK(f.state == FS_ARMED && f.sess == 0);
		f.loaded = true;
		Session r(M_RECORD, 3, f.mb, nullptr, &rec, 9);
		r.set_local(li);
		while (f.frame < 300 && now < 60000)
		{
			now++;
			r.step(now); f.step(now);
			if (r.reload_requested() && now % 40 == 0) r.reload_done(now);
		}
		CHECKM(f.frame >= 300 && !r.failed(), "pre-armed: frame %u, %s", f.frame, r.message());
		CHECK(f.sess == r.session_id() && f.sess != 0);
		CHECK(f.ran);
		// 3. The heartbeat stops (Main hangs): the core ends the session
		for (uint64_t t = 0; t < 400; t++) { now++; f.step(now); }
		CHECK(f.state == FS_IDLE && (f.error & FE_CTRL_DROP));
	}
	// 4. A CTRL word left in DDR3 (enabled, the heartbeat standing) never arms the core
	{
		FakeFpga f(0, SYS_NEOGEO);
		f.mb.wr(MB_CTRL, ctrl_word(true, false, 0, false, 77));
		for (uint64_t now = 1; now < 2000; now++) f.step(now);
		CHECK(f.state == FS_IDLE);
	}
}

// The join takes the host's settings: a host that refuses
// with REJ_SETTINGS sends its own packed settings in the HELLO_ACK; the join
// ends with "taking the host's settings" and hands them on (the main thread
// sets the OSD bits and starts the session again). Only what the OSD can set:
// NES and SNES all of it, Game Boy 2P not the games' extensions (the files)
// nor the boot ROM; Neo Geo and arcade never. The settings unpack to what was
// packed.
static void test_take_host_settings()
{
	printf("join takes the host's settings\n");
	uint32_t got = 0;
	{
		Pair P(3);
		LocalInfo jb = make_info();
		jb.settings.sys_type = 1;                 // PAL; the host is NTSC
		P.b.set_local(jb);
		P.run_until([&] { return P.b.phase() == PH_DONE; }, 5000);
		CHECKM(P.b.failed() && strstr(P.b.message(), "taking the host's settings"), "nes: %s", P.b.message());
		CHECK(P.b.host_settings(&got) && got == pack_settings(make_info().settings));
		CHECK(P.a.phase() == PH_HANDSHAKE);       // the host waits on
		CHECK(P.fa.state == FS_IDLE && P.fb.state == FS_IDLE);
		Settings u {};
		unpack_settings(got, &u);
		CHECK(pack_settings(u) == got && u.sys_type == 0 && u.ram_clear == 1);
	}
	{
		Pair P(3, Timing(), SYS_SNES, SYS_SNES);
		LocalInfo jb = make_info(SYS_SNES);
		jb.snes.region = 2;
		jb.snes.header = 5;
		P.b.set_local(jb);
		P.run_until([&] { return P.b.phase() == PH_DONE; }, 5000);
		CHECKM(P.b.failed() && strstr(P.b.message(), "taking the host's settings"), "snes: %s", P.b.message());
		CHECK(P.b.host_settings(&got) && got == pack_settings(make_info(SYS_SNES).snes));
		SnesSettings u {};
		unpack_settings(got, &u);
		CHECK(pack_settings(u) == got && u.region == 0 && u.wram == 1 && u.aram == 3);
	}
	{
		Pair P(3, Timing(), SYS_GB2P, SYS_GB2P);
		LocalInfo jb = make_info(SYS_GB2P);
		jb.gb.dupe_save = 1;
		jb.gb.mapper = 3;
		P.b.set_local(jb);
		P.run_until([&] { return P.b.phase() == PH_DONE; }, 20000);
		CHECKM(P.b.failed() && strstr(P.b.message(), "taking the host's settings"), "gb2p: %s", P.b.message());
		CHECK(P.b.host_settings(&got));
		GbSettings u {};
		unpack_settings(got, &u);
		CHECK(pack_settings(u) == got && u.dupe_save == 0 && u.mapper == 0);
	}
	// what the OSD cannot set: refused as before, nothing to take
	{
		Pair P(3, Timing(), SYS_GB2P, SYS_GB2P);
		LocalInfo jb = make_info(SYS_GB2P);
		jb.gb.ext1 = 1;                           // game 1 is a .gb here, a .gbc there
		P.b.set_local(jb);
		P.run_until([&] { return P.b.phase() == PH_DONE; }, 20000);
		CHECKM(P.b.failed() && strstr(P.b.message(), "Different core settings") && !P.b.host_settings(&got), "gb2p ext: %s", P.b.message());
	}
	{
		Pair P(3, Timing(), SYS_GB2P, SYS_GB2P);
		LocalInfo jb = make_info(SYS_GB2P);
		jb.boot_md5[3] = 9;
		P.b.set_local(jb);
		P.run_until([&] { return P.b.phase() == PH_DONE; }, 20000);
		CHECKM(P.b.failed() && !P.b.host_settings(&got), "gb2p boot: %s", P.b.message());
	}
	CHECK(!settings_takeable(SYS_NEOGEO, 0, 1) && !settings_takeable(SYS_ARCADE, 0, 1));
	CHECK(!settings_takeable(SYS_NES, 5, 5));    // the same: nothing to take
	// a session that played took nothing
	{
		Pair P(3);
		P.run_until([&] { return P.a.frames() > 50 && P.b.frames() > 50; }, 20000);
		CHECK(!P.b.host_settings(&got));
	}
}

int main()
{
	test_packets();
	test_mailbox_words();
	test_settings();
	test_session_clean();
	test_session_lossy();
	test_reject_rom();
	test_desync();
	test_connection_lost();
	test_outage_recovers();
	test_bye();
	test_lost_ack();
	test_record_replay();
	test_ring_clear_is_invalid();
	test_restart_rearms();
	test_replay_uses_recorded_delay();
	test_core_without_netplay();
	test_bad_local_settings();
	test_snes_words();
	test_snes_packets();
	test_snes_session();
	test_snes_vs_nes();
	test_nes_join_snes_host();
	test_snes_settings();
	test_gb2p_words();
	test_gb2p_packets();
	test_gb2p_settings();
	test_gb2p_session();
	test_gb2p_rejects();
	test_gb2p_record_replay();
	test_arcade_words();
	test_arcade_packets();
	test_arcade_session();
	test_arcade_rejects();
	test_arcade_record_replay();
	test_neogeo();
	test_take_host_settings();

	if (g_fail) { printf("FAIL: %d of %d checks\n", g_fail, g_checks); return 1; }
	printf("PASS: %d checks\n", g_checks);
	return 0;
}
