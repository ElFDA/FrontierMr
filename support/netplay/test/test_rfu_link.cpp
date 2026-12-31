// T3w, second part: rfu_link.cpp over a bad network (loss, duplicates,
// reordering, delay): every packet arrives once and in order on both sides.
// Then a lockstep peer, another version, and junk.

#include "../rfu_link.h"
#include <stdio.h>
#include <string.h>
#include <vector>
#include <deque>

static int fails = 0, checks = 0;
#define CHECK(c, ...) do { checks++; if (!(c)) { fails++; printf("FAIL %s:%d: ", __FILE__, __LINE__); printf(__VA_ARGS__); printf("\n"); } } while (0)

static uint32_t rng = 1;
static uint32_t rnd() { rng ^= rng << 13; rng ^= rng >> 17; rng ^= rng << 5; return rng; }

struct Net;
struct End : netplay::Transport
{
	Net *net; int me;
	void send(const uint8_t *b, size_t n) override;
	int recv(uint8_t *b, size_t cap) override;
	void lock_peer() override { locked = true; }
	bool locked = false;
};
struct Pkt { uint64_t at; std::vector<uint8_t> d; };
struct Net
{
	End e[2];
	std::vector<Pkt> q[2];            // to end 0, to end 1
	uint64_t now = 0;
	int loss = 20, dup = 10, maxdelay = 80;
	int drop[2] = { 0, 0 };           // drop the next n packets sent by end 0 / 1
	Net() { e[0].net = e[1].net = this; e[0].me = 0; e[1].me = 1; }
};
void End::send(const uint8_t *b, size_t n)
{
	int to = 1 - me;
	if (net->drop[me] > 0) { net->drop[me]--; return; }
	if ((int)(rnd() % 100) < net->loss) return;
	int copies = (int)(rnd() % 100) < net->dup ? 2 : 1;
	for (int i = 0; i < copies; i++)
		net->q[to].push_back({ net->now + 5 + rnd() % net->maxdelay, std::vector<uint8_t>(b, b + n) });
}
int End::recv(uint8_t *b, size_t cap)
{
	auto &q = net->q[me];
	for (size_t i = 0; i < q.size(); i++)   // any due packet: order is not kept
		if (q[i].at <= net->now)
		{
			size_t n = q[i].d.size() < cap ? q[i].d.size() : cap;
			if (n) memcpy(b, q[i].d.data(), n);
			q.erase(q.begin() + i);
			return (int)n;
		}
	return -1;
}

int main()
{
	Net net;
	RfuLink host(&net.e[0], true, 0x1111), join(&net.e[1], false, 0x2222);
	std::vector<uint32_t> got[2];
	auto deliver0 = [&](const uint8_t *b, size_t n) { uint32_t v; if (n >= 4) { memcpy(&v, b, 4); got[0].push_back(v); } };
	auto deliver1 = [&](const uint8_t *b, size_t n) { uint32_t v; if (n >= 4) { memcpy(&v, b, 4); got[1].push_back(v); } };

	// packets sent before the link is up are kept and go out once it is
	uint32_t early = 0xEA41;
	join.send((const uint8_t *)&early, 4);

	const uint32_t N = 2000;
	uint32_t sent0 = 0, sent1 = 0;
	for (int step = 0; step < 200000 && (got[0].size() < N + 1 || got[1].size() < N); step++)
	{
		net.now++;
		if (host.connected() && sent0 < N && rnd() % 3 == 0) { uint32_t v = 1000000 + sent0++; uint8_t b[100] = {}; memcpy(b, &v, 4); host.send(b, 4 + rnd() % 96); }
		if (join.connected() && sent1 < N && rnd() % 3 == 0) { uint32_t v = 2000000 + sent1++; uint8_t b[100] = {}; memcpy(b, &v, 4); join.send(b, 4 + rnd() % 96); }
		host.tick(net.now, deliver0);
		join.tick(net.now, deliver1);
	}
	CHECK(host.connected() && join.connected(), "both connected");
	CHECK(net.e[0].locked && !net.e[1].locked, "the host locked its peer");
	CHECK(got[1].size() == N, "join got %zu of %u", got[1].size(), N);
	CHECK(got[0].size() == N + 1, "host got %zu of %u", got[0].size(), N + 1);
	bool order1 = true, order0 = got[0].size() && got[0][0] == early;
	for (size_t i = 0; i < got[1].size(); i++) if (got[1][i] != 1000000 + i) order1 = false;
	for (size_t i = 1; i < got[0].size(); i++) if (got[0][i] != 2000000 + i - 1) order0 = false;
	CHECK(order1, "join: in order, once each");
	CHECK(order0, "host: the early packet first, then in order, once each");
	CHECK(host.resent() > 0 && join.resent() > 0, "losses were resent (%u, %u)", host.resent(), join.resent());
	for (int i = 0; i < 3000; i++) { net.now++; host.tick(net.now, deliver0); join.tick(net.now, deliver1); }
	CHECK(host.unacked() == 0 && join.unacked() == 0, "everything acked (%zu, %zu)", host.unacked(), join.unacked());
	CHECK(!host.lost(net.now) && !join.lost(net.now), "keepalive holds the link");
	CHECK(host.rtt_ms() >= 10 && host.rtt_ms() <= 200, "round trip measured (%u ms; the net delays 5..85 each way)", host.rtt_ms());
	net.loss = 100;
	for (int i = 0; i < 11000; i++) { net.now++; host.tick(net.now, deliver0); }
	CHECK(host.lost(net.now), "silence for 10 s: lost");
	{
		uint8_t b[4] = {1, 2, 3, 4};
		for (int i = 0; i < 50; i++) host.send(b, 4);
		uint32_t before = host.sent();
		for (int i = 0; i < 3000; i++) { net.now++; host.tick(net.now, deliver0); }
		CHECK(host.sent() - before < 50 * 4 + 10, "lost: resends once a second, not every 100 ms (%u)", host.sent() - before);
	}

	// the other side loads its game again: a new link (new session id) while
	// this one still has unacked packets. Both start over, nothing of the old
	// link is delivered, and data flows again (2026-11-11: it deadlocked).
	{
		Net n4;
		n4.loss = 10; n4.dup = 5; n4.maxdelay = 40;
		RfuLink h(&n4.e[0], true, 0xAAAA);
		std::vector<uint32_t> gh, gj;
		auto dh = [&](const uint8_t *b, size_t n) { uint32_t v; if (n >= 4) { memcpy(&v, b, 4); gh.push_back(v); } };
		auto dj = [&](const uint8_t *b, size_t n) { uint32_t v; if (n >= 4) { memcpy(&v, b, 4); gj.push_back(v); } };
		{
			RfuLink j(&n4.e[1], false, 0xBBBB);
			for (int i = 0; i < 3000; i++)
			{
				n4.now++;
				if (h.connected() && i % 2 == 0) { uint32_t v = 7000000 + i; h.send((const uint8_t *)&v, 4); }
				if (j.connected() && i % 2 == 1) { uint32_t v = 8000000 + i; j.send((const uint8_t *)&v, 4); }
				h.tick(n4.now, dh);
				j.tick(n4.now, dj);
			}
			CHECK(gj.size() > 500 && gh.size() > 500, "first link carries data (%zu, %zu)", gh.size(), gj.size());
			for (uint32_t k = 0; k < 40; k++) { uint32_t v = 7500000 + k; h.send((const uint8_t *)&v, 4); }   // never acked by j
		}
		gh.clear(); gj.clear();
		RfuLink j2(&n4.e[1], false, 0xCCCC);
		const uint32_t M = 500;
		uint32_t s0 = 0, s1 = 0;
		for (int i = 0; i < 60000 && (gh.size() < M || gj.size() < M); i++)
		{
			n4.now++;
			if (h.connected() && j2.connected() && h.restarts() && s0 < M && i % 2 == 0) { uint32_t v = 9000000 + s0++; h.send((const uint8_t *)&v, 4); }
			if (j2.connected() && s1 < M && i % 2 == 1) { uint32_t v = 6000000 + s1++; j2.send((const uint8_t *)&v, 4); }
			h.tick(n4.now, dh);
			j2.tick(n4.now, dj);
		}
		CHECK(h.restarts() == 1, "the host saw the restart once (%u)", h.restarts());
		bool ok0 = gj.size() == M, ok1 = gh.size() == M;
		for (size_t i = 0; ok0 && i < gj.size(); i++) if (gj[i] != 9000000 + i) ok0 = false;
		for (size_t i = 0; ok1 && i < gh.size(); i++) if (gh[i] != 6000000 + i) ok1 = false;
		CHECK(ok0, "new join: only the new link's packets, in order (%zu)", gj.size());
		CHECK(ok1, "host: the new join's packets, in order (%zu)", gh.size());
		for (int i = 0; i < 2000; i++) { n4.now++; h.tick(n4.now, dh); j2.tick(n4.now, dj); }
		CHECK(h.unacked() == 0 && j2.unacked() == 0, "everything acked after the restart (%zu, %zu)", h.unacked(), j2.unacked());
	}

	// one lost packet in a steady stream (a game sending every 2 ms, 5 ms each
	// way): the gap is filled after about one and a half round trips, not 100 ms
	{
		Net n6;
		n6.loss = 0; n6.dup = 0; n6.maxdelay = 1;
		RfuLink a(&n6.e[0], true, 0x7777), b(&n6.e[1], false, 0x8888);
		uint64_t last = 0, gap = 0;
		uint32_t got = 0;
		auto none = [](const uint8_t *, size_t) {};
		auto onb = [&](const uint8_t *, size_t) { if (last && n6.now - last > gap) gap = n6.now - last; last = n6.now; got++; };
		for (int i = 0; i < 200; i++) { n6.now++; a.tick(n6.now, none); b.tick(n6.now, onb); }
		uint8_t p[8] = {0};
		for (int i = 0; i < 2000; i++)
		{
			n6.now++;
			if (i % 2 == 0)
			{
				if (i == 1000) n6.drop[0] = 1;   // this one is lost
				a.send(p, sizeof(p));
			}
			a.tick(n6.now, none);
			b.tick(n6.now, onb);
		}
		uint64_t worst = gap;
		for (int i = 0; i < 200; i++) { n6.now++; a.tick(n6.now, none); b.tick(n6.now, onb); }
		gap = worst;
		CHECK(got == 1000, "every packet delivered (%u)", got);
		CHECK(gap <= 50, "a lost packet stalls delivery %u ms (round trip %u ms)", (unsigned)gap, a.rtt_ms());
	}

	// a peer that answers but never acks (a broken link): resends slow down
	{
		Net n5;
		n5.loss = 0; n5.dup = 0; n5.maxdelay = 5;
		RfuLink a(&n5.e[0], true, 0x5555), b(&n5.e[1], false, 0x6666);
		auto none = [](const uint8_t *, size_t) {};
		for (int i = 0; i < 200; i++) { n5.now++; a.tick(n5.now, none); b.tick(n5.now, none); }
		CHECK(a.connected() && b.connected(), "connected");
		uint8_t p[4] = {1, 2, 3, 4};
		for (int i = 0; i < 50; i++) a.send(p, 4);
		// b drops everything of a's (as if all of it got lost), but keeps the link alive
		uint32_t before = 0;
		for (int i = 0; i < 13000; i++)
		{
			n5.now++;
			a.tick(n5.now, none);
			n5.q[1].clear();
			if (i % 500 == 0) b.tick(n5.now, none);
			if (i == 3000) before = a.sent();
		}
		CHECK(!a.lost(n5.now), "the peer is alive");
		CHECK(a.sent() - before < 50 * 12 + 50, "stalled: resends once a second (%u)", a.sent() - before);
	}

	// a lockstep peer (netplay HELLO) and a different version are named
	{
		Net n2;
		n2.loss = 0; n2.dup = 0;
		RfuLink a(&n2.e[0], true, 0x3333);
		const uint8_t lockstep[] = { 'N', 'P', 'L', 'Y', 1, 2, 3, 4, 5, 6, 7, 8 };
		n2.e[1].send(lockstep, sizeof(lockstep));
		for (int i = 0; i < 200; i++) { n2.now++; a.tick(n2.now, deliver0); }
		CHECK(a.refusal() && strstr(a.refusal(), "not using the wireless adapter"), "lockstep peer named");
		CHECK(!a.connected(), "not connected to it");
		const uint8_t v9[] = { 'N', 'P', 'W', '1', 0, 0, 0, 0, 0, 0, 1, 9 };   // version 1's HELLO layout
		n2.e[1].send(v9, sizeof(v9));
		for (int i = 0; i < 200; i++) { n2.now++; a.tick(n2.now, deliver0); }
		CHECK(a.refusal() && strstr(a.refusal(), "version"), "other version named");
	}

	// junk must not crash or deliver (ASan)
	{
		Net n3;
		n3.loss = 0; n3.dup = 0;
		RfuLink a(&n3.e[0], false, 0x4444);
		size_t delivered = 0;
		auto count = [&](const uint8_t *, size_t n) { delivered++; if (n > RfuLink::MAX_PAYLOAD) delivered += 1000000; };
		for (int i = 0; i < 20000; i++)
		{
			uint8_t pkt[300];
			for (auto &c : pkt) c = (uint8_t)rnd();
			memcpy(pkt, "NPW1", 4);
			pkt[4] = i % 4;
			if (i % 3) pkt[11] = 2;                  // the right version: parsed further
			if (i % 5 == 0) memset(pkt + 12, 0, 8);  // no session ids
			size_t len = rnd() % sizeof(pkt);
			n3.e[1].send(pkt, len);
			n3.now++;
			a.tick(n3.now, count);
		}
		CHECK(delivered < 1000000, "never a payload over the limit");
	}

	printf("%s: %d checks, %d failed\n", fails ? "FAIL" : "PASS", checks, fails);
	return fails ? 1 : 0;
}
