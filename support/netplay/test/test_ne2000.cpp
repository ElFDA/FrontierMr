// T3 for the ao486 NE2000's wire in Main (support/netplay/ne2000.cpp): the
// shared window's contract as the core (rtl/soc/ne2000/ne2000_core.v) and the
// PR's reference daemon (sw/nettest/ne2000d.py) define it, with the window in
// plain memory, a fake core writing and reading it, and a fake Ethernet.
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <vector>
#include <deque>
#include <string>

// ---- Main's surroundings, faked ---------------------------------------------
static uint8_t window[0x10000] __attribute__((aligned(8)));
void *shmem_map(uint32_t, uint32_t) { return window; }

static uint32_t st_enable = 0, st_mode = 0;
uint32_t user_io_status_get(const char *opt, int)
{
	if (!strcmp(opt, "[66]")) return st_enable;
	if (!strcmp(opt, "[65:64]")) return st_mode;
	return 0;
}

static int opens = 0, closes = 0, promisc_seen = -1;
static std::string open_iface;
static uint8_t filter_mac[6];
static int filters = 0;
static std::vector<std::vector<uint8_t>> sent;
static std::deque<std::vector<uint8_t>> wire_in;
int  ethernet_open(const char *iface, int promiscuous) { opens++; open_iface = iface; promisc_seen = promiscuous; return 1; }
void ethernet_close(void) { closes++; }
void ethernet_send(const uint8_t *f, int len) { sent.push_back(std::vector<uint8_t>(f, f + len)); }
int  ethernet_recv_nb(uint8_t *buf, int maxlen)
{
	if (wire_in.empty()) return 0;
	std::vector<uint8_t> f = wire_in.front(); wire_in.pop_front();
	int n = (int)f.size() < maxlen ? (int)f.size() : maxlen;
	memcpy(buf, f.data(), n);
	return n;
}
int  ethernet_set_mac_filter(const uint8_t *mac) { memcpy(filter_mac, mac, 6); filters++; return 1; }
int  ethernet_macvlan_create(const char *, const char *, const uint8_t *) { return 1; }
void ethernet_macvlan_delete(const char *) {}
int  a2065_mode_available(int mode) { return mode != 2; }   // no eth1 on this "MiSTer"

#include "../ne2000.cpp"

// ---- checks -----------------------------------------------------------------
static int fails = 0, checks = 0;
#define CHECK(c, ...) do { checks++; if (!(c)) { fails++; printf("FAIL %s:%d: ", __FILE__, __LINE__); printf(__VA_ARGS__); printf("\n"); } } while (0)

static uint16_t w16(uint32_t off) { return (uint16_t)(window[off] | (window[off + 1] << 8)); }
static void set16(uint32_t off, uint16_t v) { window[off] = v & 0xFF; window[off + 1] = v >> 8; }
// a 32-bit slot as the core assembles it: {word@off+2, word@off}
static uint32_t core32(uint32_t off) { return ((uint32_t)w16(off + 2) << 16) | w16(off); }

static std::vector<uint8_t> frame(uint8_t tag, int len, const uint8_t *src = 0)
{
	std::vector<uint8_t> f(len, tag);
	memset(f.data(), 0xFF, 6);                                  // broadcast
	static const uint8_t other[6] = { 0x02, 0, 0, 0, 0, 0x99 };
	memcpy(f.data() + 6, src ? src : other, 6);
	return f;
}

// the core stages frame 'seq' in slot seq % 8 (length, then data) and only
// then publishes the sequence (ne2000_core.v, Fix B: BG_WRITE_TX_SEQ_REQ)
static void core_stage(uint16_t seq, const std::vector<uint8_t> &f)
{
	uint32_t slot = seq & 7;
	memcpy(window + OFF_TX_SLOT_DATA + slot * TX_SLOT_BYTES, f.data(), f.size());
	set16(OFF_TX_SLOT_LEN + slot * 2, (uint16_t)f.size());
}
static void core_tx(uint16_t seq, const std::vector<uint8_t> &f)
{
	core_stage(seq, f);
	set16(OFF_TX_REQ_SEQ, seq);
}

int main()
{
	// ---- start: the window is published over whatever DDR3 held
	memset(window, 0xA5, sizeof(window));
	ne2000_start();
	CHECK(core32(OFF_SIGNATURE) == 0xCAFEBABE, "signature %08X", core32(OFF_SIGNATURE));
	CHECK(w16(OFF_RX_HEAD) == 0 && w16(OFF_RX_TAIL) == 0 && w16(OFF_TX_REQ_SEQ) == 0, "window not cleared");
	CHECK(window[0x8000] == 0 && window[0xFFFF] == 0, "window not cleared to the end");
	CHECK(window[OFF_MAC] == 0x52 && window[OFF_MAC + 1] == 0x54 && window[OFF_MAC + 2] == 0x05,
	      "MAC prefix %02X:%02X:%02X", window[OFF_MAC], window[OFF_MAC + 1], window[OFF_MAC + 2]);
	CHECK(!(window[OFF_MAC] & 1) && (window[OFF_MAC] & 2), "the core adopts only a unicast, locally administered MAC");
	uint8_t card_mac[6];
	memcpy(card_mac, window + OFF_MAC, 6);

	// ---- the heartbeat moves on every pass; Network Off opens nothing
	uint32_t hb0 = core32(OFF_HEARTBEAT);
	ne2000_poll();
	uint32_t hb1 = core32(OFF_HEARTBEAT);
	ne2000_poll();
	CHECK(hb1 != hb0 && core32(OFF_HEARTBEAT) != hb1, "heartbeat %u %u %u", hb0, hb1, core32(OFF_HEARTBEAT));
	CHECK(opens == 0, "a link opened with Network Off");

	// ---- with no link, a transmit completes and goes nowhere (a card without a cable)
	core_tx(1, frame(0x11, 60));
	ne2000_poll();
	CHECK(w16(OFF_TX_DONE_SEQ) == 1 && sent.empty(), "TX without link: done %u, sent %zu", w16(OFF_TX_DONE_SEQ), sent.size());

	// ---- Network On, Shared: eth0, promiscuous, filtered on the card's MAC
	st_enable = 1; st_mode = 0;
	ne2000_poll();
	CHECK(opens == 1 && open_iface == "eth0" && promisc_seen == 1, "open %d %s %d", opens, open_iface.c_str(), promisc_seen);
	CHECK(filters == 1 && !memcmp(filter_mac, card_mac, 6), "MAC filter not set to the card's address");

	// ---- transmit: sent once, from its slot, not again for the same sequence
	std::vector<uint8_t> f2 = frame(0x22, 1514);
	core_tx(2, f2);
	ne2000_poll();
	ne2000_poll();
	CHECK(sent.size() == 1 && sent[0] == f2, "TX: %zu frames sent", sent.size());
	CHECK(w16(OFF_TX_DONE_SEQ) == 2, "TX done %u", w16(OFF_TX_DONE_SEQ));

	// ---- several staged between two passes: all sent, in order, from their slots
	std::vector<uint8_t> f3 = frame(0x33, 64), f4 = frame(0x34, 300), f5 = frame(0x35, 60);
	core_stage(3, f3); core_stage(4, f4); core_tx(5, f5);
	ne2000_poll();
	CHECK(sent.size() == 4 && sent[1] == f3 && sent[2] == f4 && sent[3] == f5, "queued TX: %zu sent", sent.size());
	CHECK(w16(OFF_TX_DONE_SEQ) == 5, "TX done %u", w16(OFF_TX_DONE_SEQ));

	// a slot with a length no frame has is not sent, and the ring goes on past it
	core_stage(6, frame(0x36, 60));
	set16(OFF_TX_SLOT_LEN + 6 * 2, 4000);
	core_tx(7, frame(0x37, 60));
	ne2000_poll();
	CHECK(sent.size() == 5 && sent[4][20] == 0x37 && w16(OFF_TX_DONE_SEQ) == 7, "bad length: %zu sent, done %u", sent.size(), w16(OFF_TX_DONE_SEQ));

	// lapped: 12 staged since the last pass, only the 8 newest are still there
	for (uint16_t q = 8; q <= 19; q++) core_stage(q, frame((uint8_t)q, 60));
	set16(OFF_TX_REQ_SEQ, 19);
	ne2000_poll();
	CHECK(sent.size() == 13 && sent[5][20] == 12 && sent[12][20] == 19, "lapped: %zu sent, first %u", sent.size(), sent.size() > 5 ? sent[5][20] : 0);

	// the sequence goes 0xFFFF -> 1 (0 is never used): 0xFFFE, 0xFFFF, 1, 2 in order
	last_tx_seq = 0xFFFD;
	core_stage(0xFFFE, frame(0xA1, 60)); core_stage(0xFFFF, frame(0xA2, 60)); core_stage(1, frame(0xA3, 60)); core_tx(2, frame(0xA4, 60));
	size_t before = sent.size();
	ne2000_poll();
	CHECK(sent.size() == before + 4 && sent[before][20] == 0xA1 && sent[before + 2][20] == 0xA3 && sent[before + 3][20] == 0xA4,
	      "wrap: %zu sent", sent.size() - before);
	CHECK(w16(OFF_TX_DONE_SEQ) == 2, "wrap: done %u", w16(OFF_TX_DONE_SEQ));

	// ---- the guest's driver uses another address (the card's built-in one): the
	//      eth0 filter and the echo check follow the source of its frames
	static const uint8_t builtin[6] = { 0x52, 0x54, 0x05, 0x04, 0x03, 0x02 };
	int filters_before = filters;
	core_tx(3, frame(0x38, 304, builtin));
	ne2000_poll();
	CHECK(filters == filters_before + 1 && !memcmp(filter_mac, builtin, 6), "filter did not follow the guest's MAC");
	core_tx(4, frame(0x39, 60, builtin));
	ne2000_poll();
	CHECK(filters == filters_before + 1, "filter set again for the same address");
	memcpy(card_mac, builtin, 6);
	static const uint8_t group[6] = { 0x01, 0x00, 0x5E, 0, 0, 1 };
	core_tx(5, frame(0x3A, 60, group));
	ne2000_poll();
	CHECK(!memcmp(filter_mac, builtin, 6), "a group source address was taken as the card's");

	// ---- receive: slots in order, the length before the tail, our own echo and runts dropped
	wire_in.push_back(frame(0x41, 60));
	wire_in.push_back(frame(0x42, 60, card_mac));     // our own transmit, echoed
	wire_in.push_back(std::vector<uint8_t>(10, 0x43)); // runt
	wire_in.push_back(frame(0x44, 1514));
	ne2000_poll();
	CHECK(w16(OFF_RX_TAIL) == 2, "RX tail %u", w16(OFF_RX_TAIL));
	CHECK(w16(OFF_RX_LEN + 0) == 60 && window[OFF_RX_DATA + 20] == 0x41, "slot 0");
	CHECK(w16(OFF_RX_LEN + 2) == 1514 && window[OFF_RX_DATA + RX_SLOT_BYTES + 1000] == 0x44, "slot 1");
	CHECK(window[OFF_FLAGS] & FLAG_RX_AVAIL, "RX_AVAIL not set");

	// ---- the ring holds 15; what does not fit is dropped, not kept for later
	for (int i = 0; i < 20; i++) wire_in.push_back(frame((uint8_t)(0x50 + i), 100));
	ne2000_poll();
	CHECK(w16(OFF_RX_TAIL) == 15 && wire_in.empty(), "full ring: tail %u, left %zu", w16(OFF_RX_TAIL), wire_in.size());
	CHECK(window[OFF_RX_DATA + 14 * RX_SLOT_BYTES + 50] == 0x50 + 12, "slot 14 holds the 13th frame");

	// the core consumes four: four more fit, wrapping past slot 15
	set16(OFF_RX_HEAD, 4);
	for (int i = 0; i < 6; i++) wire_in.push_back(frame((uint8_t)(0x70 + i), 80));
	ne2000_poll();
	CHECK(w16(OFF_RX_TAIL) == 3, "wrapped tail %u", w16(OFF_RX_TAIL));
	CHECK(window[OFF_RX_DATA + 15 * RX_SLOT_BYTES + 40] == 0x70 && window[OFF_RX_DATA + 2 * RX_SLOT_BYTES + 40] == 0x73, "wrapped slots");

	// ---- a mode the MiSTer lacks (eth1) is Off; back to Off closes the link
	st_mode = 1;
	ne2000_poll();
	CHECK(closes >= 1, "eth1 (absent) did not close the link");
	int opens_before = opens;
	st_mode = 2;                                       // MACVLAN
	ne2000_poll();
	CHECK(opens == opens_before + 1 && open_iface == "ne2k0", "macvlan: %s", open_iface.c_str());
	st_enable = 0;
	int closes_before = closes;
	ne2000_poll();
	CHECK(closes == closes_before + 1, "Network Off did not close the link");

	// ---- the netplay room: frames go to the netplay thread's queue, not the wire
	st_enable = 1; st_mode = 0;
	ne2000_poll();                                     // eth0 again
	int closes_room = closes;
	size_t sent_room = sent.size();
	ne2000_room(true);
	ne2000_poll();
	CHECK(closes == closes_room + 1, "the room did not close the MiSTer's link");
	uint16_t q = last_tx_seq;
	std::vector<uint8_t> r1 = frame(0x61, 100, card_mac), r2 = frame(0x62, 1514, card_mac);
	q = seq_next(q); core_stage(q, r1);
	q = seq_next(q); core_tx(q, r2);
	ne2000_poll();
	uint8_t got[1600]; size_t glen = 0;
	CHECK(sent.size() == sent_room, "a room frame went to the wire");
	CHECK(ne2000_room_take(got, sizeof(got), &glen) && glen == 100 && got[50] == 0x61, "room TX 1: %zu", glen);
	CHECK(ne2000_room_take(got, sizeof(got), &glen) && glen == 1514 && got[1000] == 0x62, "room TX 2: %zu", glen);
	CHECK(!ne2000_room_take(got, sizeof(got), &glen), "room TX: more than was sent");

	// from the room into the card's ring; what does not fit waits in the queue
	set16(OFF_RX_HEAD, w16(OFF_RX_TAIL));             // the core has taken everything
	uint16_t t0 = w16(OFF_RX_TAIL);
	for (int i = 0; i < 20; i++) { std::vector<uint8_t> f = frame((uint8_t)(0x80 + i), 70); ne2000_room_give(f.data(), f.size()); }
	std::vector<uint8_t> runt(8, 0);
	ne2000_room_give(runt.data(), runt.size());       // not a frame: never queued
	ne2000_poll();
	CHECK((uint16_t)((w16(OFF_RX_TAIL) - t0) & 15) == 15, "room RX: %u in the ring", (unsigned)((w16(OFF_RX_TAIL) - t0) & 15));
	set16(OFF_RX_HEAD, w16(OFF_RX_TAIL));             // taken
	ne2000_poll();
	CHECK((uint16_t)((w16(OFF_RX_TAIL) - t0) & 15) == 4, "room RX: the 5 left in the queue did not follow (%u)", (unsigned)((w16(OFF_RX_TAIL) - t0) & 15));
	uint32_t last = (w16(OFF_RX_TAIL) - 1) & 15;
	CHECK(window[OFF_RX_DATA + last * RX_SLOT_BYTES + 30] == 0x80 + 19, "room RX: the last frame is not the 20th");

	// the queue to the thread is bounded: the oldest go
	for (int i = 0; i < 70; i++) { q = seq_next(q); core_tx(q, frame((uint8_t)i, 60, card_mac)); ne2000_poll(); }
	int n = 0; uint8_t first = 0;
	while (ne2000_room_take(got, sizeof(got), &glen)) { if (!n) first = got[30]; n++; }
	CHECK(n == 64 && first == 6, "bounded queue: %d frames, first %u", n, first);

	// out of the room: the MiSTer's link again
	int opens_room = opens;
	ne2000_room(false);
	ne2000_poll();
	CHECK(opens == opens_room + 1 && open_iface == "eth0", "leaving the room did not reopen eth0");

	// ---- another core: the signature is withdrawn
	ne2000_stop();
	CHECK(core32(OFF_SIGNATURE) == 0, "signature left after stop");

	printf("%s: %d checks, %d failed\n", fails ? "FAIL test_ne2000" : "PASS test_ne2000", checks, fails);
	return fails ? 1 : 0;
}
