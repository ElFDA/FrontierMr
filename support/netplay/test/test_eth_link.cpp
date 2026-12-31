// T3e, the room: eth_link.cpp (ao486's network card frames between two
// MiSTers, SPEC.md 15.4) over a bad network. Not reliable by design: what
// arrives must be whole, from the paired side and of this pairing; the link
// comes up, follows a restart, refuses a lockstep player and another version,
// and drops what it cannot send.

#include "../eth_link.h"
#include <stdio.h>
#include <string.h>
#include <vector>
#include <deque>

static int fails = 0, checks = 0;
#define CHECK(c, ...) do { checks++; if (!(c)) { fails++; printf("FAIL %s:%d: ", __FILE__, __LINE__); printf(__VA_ARGS__); printf("\n"); } } while (0)

static uint32_t rng = 7;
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
	std::vector<Pkt> q[2];
	uint64_t now = 0;
	int loss = 0, dup = 0, maxdelay = 1;
	bool cut = false;                 // nothing gets through
	Net() { e[0].net = e[1].net = this; e[0].me = 0; e[1].me = 1; }
	void inject(int to, const std::vector<uint8_t> &d) { q[to].push_back({ now, d }); }
};
void End::send(const uint8_t *b, size_t n)
{
	if (net->cut) return;
	int to = 1 - me;
	if ((int)(rnd() % 100) < net->loss) return;
	int copies = (int)(rnd() % 100) < net->dup ? 2 : 1;
	for (int i = 0; i < copies; i++)
		net->q[to].push_back({ net->now + 1 + rnd() % net->maxdelay, std::vector<uint8_t>(b, b + n) });
}
int End::recv(uint8_t *b, size_t cap)
{
	auto &q = net->q[me];
	for (size_t i = 0; i < q.size(); i++)
		if (q[i].at <= net->now)
		{
			size_t n = q[i].d.size() < cap ? q[i].d.size() : cap;
			if (n) memcpy(b, q[i].d.data(), n);
			q.erase(q.begin() + i);
			return (int)n;
		}
	return -1;
}

// a frame whose bytes all follow from (tag, len): any damage shows
static std::vector<uint8_t> frame(uint16_t tag, size_t len)
{
	std::vector<uint8_t> f(len);
	f[0] = (uint8_t)(tag >> 8);
	f[1] = (uint8_t)tag;
	for (size_t i = 2; i < len; i++) f[i] = (uint8_t)(tag * 31 + i * 7);
	return f;
}
static bool intact(const uint8_t *f, size_t len, uint16_t *tag)
{
	uint16_t t = (uint16_t)(f[0] << 8 | f[1]);
	for (size_t i = 2; i < len; i++) if (f[i] != (uint8_t)(t * 31 + i * 7)) return false;
	*tag = t;
	return true;
}

struct Side
{
	explicit Side(EthLink *l) : link(l) {}
	EthLink *link;
	std::vector<std::vector<uint8_t>> got;
	void tick(uint64_t now) { link->tick(now, [this](const uint8_t *f, size_t n) { got.push_back(std::vector<uint8_t>(f, f + n)); }); }
};

static void run(Net &net, Side &a, Side &b, uint64_t ms)
{
	for (uint64_t t = 0; t < ms; t++) { net.now++; a.tick(net.now); b.tick(net.now); }
}

int main()
{
	// ---- a clean network: up, frames both ways, whole and once
	{
		Net net;
		Side a(new EthLink(&net.e[0], 0x1111)), b(new EthLink(&net.e[1], 0x2222));
		std::vector<uint8_t> early = frame(1, 60);
		a.link->send(early.data(), early.size());
		CHECK(a.link->dropped() == 1, "a frame before the link is up is dropped (no cable yet)");
		run(net, a, b, 50);
		CHECK(a.link->connected() && b.link->connected(), "not connected: %d %d", a.link->connected(), b.link->connected());
		CHECK(net.e[0].locked && net.e[1].locked, "the transport was not locked to the peer");
		for (uint16_t i = 0; i < 20; i++)
		{
			std::vector<uint8_t> f = frame(i, 60 + i * 70);
			a.link->send(f.data(), f.size());
			b.link->send(f.data(), f.size());
		}
		run(net, a, b, 20);
		CHECK(a.got.size() == 20 && b.got.size() == 20, "frames: %zu %zu", a.got.size(), b.got.size());
		bool ok = true;
		for (size_t i = 0; i < b.got.size(); i++) { uint16_t t; ok = ok && intact(b.got[i].data(), b.got[i].size(), &t) && b.got[i].size() == 60 + t * 70u; }
		CHECK(ok, "a frame arrived damaged");
		std::vector<uint8_t> big = frame(9, 1514);
		a.link->send(big.data(), big.size());
		run(net, a, b, 5);
		CHECK(b.got.size() == 21 && b.got.back() == big, "a full-size frame (1514) did not arrive whole");
		std::vector<uint8_t> runt(10, 1), huge(1600, 2);
		uint32_t d0 = a.link->dropped();
		a.link->send(runt.data(), runt.size());
		a.link->send(huge.data(), huge.size());
		CHECK(a.link->dropped() == d0 + 2, "a runt or an oversize frame was sent");

		// silence: lost after 10 s; frames again: not lost
		net.cut = true;
		run(net, a, b, 10500);
		CHECK(a.link->lost(net.now) && b.link->lost(net.now), "not lost after 10 s of silence");
		net.cut = false;
		run(net, a, b, 1100);
		CHECK(!a.link->lost(net.now) && !b.link->lost(net.now), "still lost after the network came back");
		delete a.link; delete b.link;
	}

	// ---- a bad network: loss, duplicates, reordering; what arrives is whole
	{
		Net net; net.loss = 20; net.dup = 10; net.maxdelay = 60;
		Side a(new EthLink(&net.e[0], 0xA)), b(new EthLink(&net.e[1], 0xB));
		run(net, a, b, 3000);
		CHECK(a.link->connected() && b.link->connected(), "not connected over a lossy network");
		for (uint16_t i = 0; i < 500; i++)
		{
			std::vector<uint8_t> f = frame(i, 64 + (i % 20) * 50);
			a.link->send(f.data(), f.size());
			if (i % 5 == 0) run(net, a, b, 1);
		}
		run(net, a, b, 200);
		size_t whole = 0;
		for (auto &f : b.got) { uint16_t t; if (intact(f.data(), f.size(), &t) && f.size() == 64 + (t % 20) * 50u) whole++; }
		CHECK(whole == b.got.size(), "%zu of %zu frames damaged", b.got.size() - whole, b.got.size());
		CHECK(b.got.size() > 350 && b.got.size() < 650, "with 20 %% loss and 10 %% duplicates: %zu of 500 arrived", b.got.size());
		delete a.link; delete b.link;
	}

	// ---- the other side loads its core again: a new id, the link starts over
	{
		Net net;
		Side a(new EthLink(&net.e[0], 0x1)), b(new EthLink(&net.e[1], 0x2));
		run(net, a, b, 50);
		delete b.link;
		b.link = new EthLink(&net.e[1], 0x3);
		run(net, a, b, 50);
		CHECK(a.link->restarts() == 1 && a.link->connected() && b.link->connected(), "restart: %u %d %d", a.link->restarts(), a.link->connected(), b.link->connected());
		// a frame of the old pairing (from 0x2) is not taken
		std::vector<uint8_t> old = { 'N', 'P', 'E', '1', 1, 1, 0, 0, 0, 2, 0, 0, 0, 1 };
		std::vector<uint8_t> f = frame(5, 60);
		old.insert(old.end(), f.begin(), f.end());
		size_t before = a.got.size();
		net.inject(0, old);
		run(net, a, b, 2);
		CHECK(a.got.size() == before && a.link->foreign() >= 1, "a frame of the old pairing was delivered");
		// the other side starts over and then goes quiet: lost all the same
		delete b.link;
		b.link = new EthLink(&net.e[1], 0x4);
		run(net, a, b, 3);                                 // a hears the new id, not yet connected
		net.cut = true;
		run(net, a, b, 10500);
		CHECK(a.link->lost(net.now), "not lost when the other side went quiet after starting over");
		net.cut = false;
		// a datagram longer than any packet is not taken as a (cut) frame
		std::vector<uint8_t> big = { 'N', 'P', 'E', '1', 1, 1, 0, 0, 0, 4, 0, 0, 0, 1 };
		big.resize(1700, 0x55);
		uint32_t fb = a.link->foreign();
		net.inject(0, big);
		run(net, a, b, 2);
		CHECK(a.link->foreign() > fb, "an oversize datagram was not refused");
		delete a.link; delete b.link;
	}

	// ---- a lockstep player, another version, junk: refused, never connected
	{
		Net net;
		Side a(new EthLink(&net.e[0], 0x1));
		net.inject(0, std::vector<uint8_t> { 'N', 'P', '0', '1', 1, 2, 3, 4 });
		net.now++; a.tick(net.now);
		CHECK(a.link->refusal() && strstr(a.link->refusal(), "not using the network card") && !a.link->connected(), "lockstep player: %s", a.link->refusal() ? a.link->refusal() : "(none)");
		net.inject(0, std::vector<uint8_t> { 'N', 'P', 'E', '1', 0, 9, 0, 0, 0, 5, 0, 0, 0, 1 });
		net.now++; a.tick(net.now);
		CHECK(a.link->refusal() && strstr(a.link->refusal(), "version") && !a.link->connected(), "another version: %s", a.link->refusal() ? a.link->refusal() : "(none)");
		net.inject(0, std::vector<uint8_t> { 'N', 'P', 'E', '1', 7, 1, 0, 0, 0, 5, 0, 0, 0, 1 });   // unknown type
		net.inject(0, std::vector<uint8_t> { 'N', 'P', 'E', '1', 1, 1, 0, 0, 0, 0, 0, 0, 0, 1 });   // from 0
		uint32_t f0 = a.link->foreign();
		net.now++; a.tick(net.now);
		CHECK(a.link->foreign() == f0 + 2 && !a.link->connected(), "junk taken");
		delete a.link;
	}

	printf("%s: %d checks, %d failed\n", fails ? "FAIL test_eth_link" : "PASS test_eth_link", checks, fails);
	return fails ? 1 : 0;
}
