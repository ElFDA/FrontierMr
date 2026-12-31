// The wire behind the ao486 core's NE2000 -- see ne2000.h.
//
// The window's contract is the core's (rtl/soc/ne2000/ne2000_core.v, the
// ETH_SHM_* offsets) and the PR's reference daemon (sw/nettest/ne2000d.py):
//   1. clear the whole window before publishing anything
//   2. the MAC, then the signature 0xCAFEBABE, last
//   3. a heartbeat that changes on every pass (the core reports COMM_OK only
//      while it moves)
//   4. the signature cleared when Main lets go
// The core reads the MAC once, when it leaves reset; it keeps its built-in
// address unless the window holds a unicast, locally administered one.
// 16-bit values are little-endian and a 32-bit value is {word+2, word}, so
// plain little-endian access on the ARM matches both.
//
// Transmit: a ring of 8 slots. The core stages frame number S (1..65535, then
// 1 again: 0 is never used) in slot S % 8 (its length at TX_SLOT_LEN + 2*slot,
// the frame at TX_SLOT_DATA + 1536*slot) and then publishes TX_REQ_SEQ = S. It
// does not wait for Main (the guest's transmit completes once the frame is
// staged), so Main sends every sequence from the last it sent up to TX_REQ_SEQ
// and writes the last one to TX_DONE_SEQ. More than 8 behind, the oldest were
// overwritten: Main goes on from the 8 newest. (The single buffer at 0x2000
// with its length at 0x2C02, which the PR's ne2000d.py still reads, is the
// core's old contract: it stays empty.)
// Receive: a ring of 16 slots of 1536 bytes; the core owns HEAD, Main owns
// TAIL and writes the frame and its length before it advances TAIL.

#include <stdio.h>
#include <string.h>
#include <stdint.h>
#include <mutex>
#include <deque>
#include <vector>

#include "../../user_io.h"
#include "../../shmem.h"
#include "ne2000.h"

// shared host-network layer from the A2065 module
extern int  ethernet_open(const char *iface, int promiscuous);
extern void ethernet_close(void);
extern void ethernet_send(const uint8_t *frame, int len);
extern int  ethernet_recv_nb(uint8_t *buf, int maxlen);
extern int  ethernet_set_mac_filter(const uint8_t *mac);
extern int  ethernet_macvlan_create(const char *parent, const char *name, const uint8_t *mac);
extern void ethernet_macvlan_delete(const char *name);
extern int  a2065_mode_available(int mode);

#define NE_BASE          0x1FF00000UL
#define NE_SIZE          0x10000UL

#define OFF_FLAGS        0x1000
#define OFF_MAC          0x104C
#define OFF_STATUS       0x1052
#define OFF_HEARTBEAT    0x1088
#define OFF_SIGNATURE    0x108C
#define OFF_RX_HEAD      0x2C04
#define OFF_RX_TAIL      0x2C06
#define OFF_TX_REQ_SEQ   0x2C08
#define OFF_TX_DONE_SEQ  0x2C0A
#define OFF_RX_LEN       0x2C20      // 16 x u16, by slot
#define OFF_TX_SLOT_LEN  0x2C40      // 8 x u16, by slot
#define OFF_TX_SLOT_DATA 0x3000      // 8 x 1536 bytes
#define OFF_RX_DATA      0x9000      // 16 x 1536 bytes

#define RX_SLOTS         16
#define TX_SLOTS         8
#define TX_SLOT_BYTES    0x600
#define RX_SLOT_BYTES    0x600
#define FLAG_RX_AVAIL    0x04        // Main's bit in the low byte of FLAGS
#define SIGNATURE        0xCAFEBABEu
#define MAX_FRAME        1536

#define ST_COMM_OK       0x1000

// modes as the A2065 module numbers them (a2065_mode_available)
#define MODE_OFF         0
#define MODE_ETH0        1
#define MODE_ETH1        2
#define MODE_MACVLAN     3
#define MODE_TAP         4
#define MODE_ROOM        5           // Netplay Host/Join: the frames go to the room (SPEC 15.4)

#define MACVLAN_NAME     "ne2k0"

static volatile uint8_t *win = 0;
static int      running = 0;
static int      link_open = 0;
static int      made_macvlan = 0;
static int      cur_mode = MODE_OFF;
static uint32_t heartbeat = 0;
static uint16_t last_tx_seq = 0;
static uint16_t last_status = 0;
static uint8_t  mac[6];

// the room's queues (main thread <-> netplay thread)
static const size_t ROOM_QUEUE = 64;
static std::mutex room_mtx;
static std::deque<std::vector<uint8_t>> room_out, room_in;
static bool room_on = false;      // main thread

static inline uint16_t rd16(uint32_t off) { return *(volatile uint16_t *)(win + off); }
static inline void wr16(uint32_t off, uint16_t v) { *(volatile uint16_t *)(win + off) = v; }
static inline void wr32(uint32_t off, uint32_t v) { *(volatile uint32_t *)(win + off) = v; }

// 52:54:05 (unicast, locally administered: the card's own prefix) and the last
// three bytes of eth0's address, so two MiSTers on one LAN, or in one room,
// differ. eth0's address exists also when the MiSTer is on WiFi.
static void make_mac(void)
{
	static const uint8_t def[6] = { 0x52, 0x54, 0x05, 0x04, 0x03, 0x02 };
	memcpy(mac, def, 6);
	FILE *f = fopen("/sys/class/net/eth0/address", "r");
	if (!f) return;
	unsigned int b[6];
	if (fscanf(f, "%x:%x:%x:%x:%x:%x", &b[0], &b[1], &b[2], &b[3], &b[4], &b[5]) == 6)
	{
		mac[3] = (uint8_t)b[3];
		mac[4] = (uint8_t)b[4];
		mac[5] = (uint8_t)b[5];
	}
	fclose(f);
}

static void close_link(void)
{
	if (link_open)
	{
		ethernet_close();
		link_open = 0;
	}
	if (made_macvlan)
	{
		ethernet_macvlan_delete(MACVLAN_NAME);
		made_macvlan = 0;
	}
}

static void open_link(int mode)
{
	const char *iface;
	int promisc = 0;

	close_link();
	switch (mode)
	{
	case MODE_ETH0:    iface = "eth0"; promisc = 1; break;   // shared NIC: promiscuous plus the MAC filter
	case MODE_ETH1:    iface = "eth1"; break;
	case MODE_MACVLAN:
		if (!ethernet_macvlan_create("eth0", MACVLAN_NAME, mac)) return;
		made_macvlan = 1;
		iface = MACVLAN_NAME;
		break;
	case MODE_TAP:     iface = "tap0"; break;
	default: return;
	}

	if (!ethernet_open(iface, promisc)) return;
	link_open = 1;

	// what the kernel queued before the link was up is stale for the guest
	uint8_t scratch[MAX_FRAME];
	while (ethernet_recv_nb(scratch, MAX_FRAME) > 0) {}

	if (mode == MODE_ETH0) ethernet_set_mac_filter(mac);
	printf("[ne2000] link up on %s (mode %d)\n", iface, mode);
}

static int mode_from_status(void)
{
	if (!user_io_status_get("[66]")) return MODE_OFF;
	if (room_on) return MODE_ROOM;
	int mode = (int)user_io_status_get("[65:64]") + 1;
	if (!a2065_mode_available(mode)) return MODE_OFF;
	return mode;
}

void ne2000_start(void)
{
	if (!win)
	{
		win = (volatile uint8_t *)shmem_map(NE_BASE, NE_SIZE);
		if (!win)
		{
			printf("[ne2000] shmem_map failed\n");
			return;
		}
	}

	close_link();
	memset((void *)win, 0, NE_SIZE);
	make_mac();
	for (int i = 0; i < 6; i++) win[OFF_MAC + i] = mac[i];
	heartbeat = 0;
	wr32(OFF_HEARTBEAT, 0);
	__sync_synchronize();
	wr32(OFF_SIGNATURE, SIGNATURE);
	__sync_synchronize();

	last_tx_seq = rd16(OFF_TX_DONE_SEQ);
	last_status = 0;
	cur_mode = MODE_OFF;
	running = 1;
	printf("[ne2000] window at 0x%08lX, card MAC %02X:%02X:%02X:%02X:%02X:%02X\n",
	       NE_BASE, mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);
}

void ne2000_stop(void)
{
	if (!running) return;
	running = 0;
	close_link();
	ne2000_room(false);
	if (win) wr32(OFF_SIGNATURE, 0);
	printf("[ne2000] stopped\n");
}

// The card's address is whatever the guest's driver uses, not always the one
// Main published: the core fetches that from DDR3 in the background after a
// reset, and a DOS driver reads the PROM right after resetting the card, before
// the fetch is done, and programs the card with the built-in address (seen on
// hardware: DHCP went out from 52:54:05:04:03:02 and the replies to it were
// filtered away). So Main takes the source address of the guest's frames as the
// card's: the filter on eth0 and the echo check follow it.
static void follow_guest_mac(const uint8_t *src)
{
	if ((src[0] & 1) || !memcmp(src, mac, 6)) return;    // a group address is no card's, or no change
	memcpy(mac, src, 6);
	if (link_open && cur_mode == MODE_ETH0) ethernet_set_mac_filter(mac);
	printf("[ne2000] the guest uses MAC %02X:%02X:%02X:%02X:%02X:%02X\n",
	       mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);
}

static inline uint16_t seq_next(uint16_t s) { return s == 0xFFFF ? 1 : s + 1; }
static inline uint16_t seq_prev(uint16_t s) { return s <= 1 ? 0xFFFF : s - 1; }

// how many frames from the one after 'from' up to 'to' (0 is skipped)
static uint32_t seq_steps(uint16_t from, uint16_t to)
{
	uint32_t n = (uint16_t)(to - from);
	if (from > to && from != 0) n--;          // passed 0xFFFF -> 1
	return n;
}

static void poll_tx(void)
{
	uint16_t req = rd16(OFF_TX_REQ_SEQ);
	if (req == 0 || req == last_tx_seq) return;

	if (seq_steps(last_tx_seq, req) > TX_SLOTS)
	{
		// the core lapped Main: the older frames are gone
		uint16_t s = req;
		for (int i = 0; i < TX_SLOTS; i++) s = seq_prev(s);
		last_tx_seq = s;
	}

	static uint8_t frame[TX_SLOT_BYTES];
	while (last_tx_seq != req)
	{
		uint16_t s = seq_next(last_tx_seq);
		uint32_t slot = s & (TX_SLOTS - 1);
		int len = rd16(OFF_TX_SLOT_LEN + slot * 2);
		// with no link, or a length no frame has, the frame goes nowhere (a card with no cable)
		if (len >= 14 && len <= TX_SLOT_BYTES && (link_open || cur_mode == MODE_ROOM))
		{
			memcpy(frame, (const void *)(win + OFF_TX_SLOT_DATA + slot * TX_SLOT_BYTES), len);
			follow_guest_mac(frame + 6);
			if (cur_mode == MODE_ROOM)
			{
				std::lock_guard<std::mutex> g(room_mtx);
				if (room_out.size() >= ROOM_QUEUE) room_out.pop_front();   // the thread is behind: the oldest goes
				room_out.push_back(std::vector<uint8_t>(frame, frame + len));
			}
			else ethernet_send(frame, len);
		}
		last_tx_seq = s;
	}
	__sync_synchronize();
	wr16(OFF_TX_DONE_SEQ, last_tx_seq);
}

// a frame into the card's RX ring: false when the ring is full
static bool ring_put(const uint8_t *frame, int len)
{
	uint16_t head = rd16(OFF_RX_HEAD) & (RX_SLOTS - 1);
	uint16_t tail = rd16(OFF_RX_TAIL) & (RX_SLOTS - 1);
	uint16_t next = (tail + 1) & (RX_SLOTS - 1);
	if (next == head) return false;

	if (len > RX_SLOT_BYTES) len = RX_SLOT_BYTES;
	memcpy((void *)(win + OFF_RX_DATA + tail * RX_SLOT_BYTES), frame, len);
	wr16(OFF_RX_LEN + tail * 2, (uint16_t)len);
	__sync_synchronize();
	wr16(OFF_RX_TAIL, next);                     // only now is the slot the core's
	win[OFF_FLAGS] = win[OFF_FLAGS] | FLAG_RX_AVAIL;
	return true;
}

static void poll_rx(void)
{
	static uint8_t frame[MAX_FRAME];

	// drain the socket dry every pass: a card that is not keeping up drops
	// frames on the wire, it does not get them later
	for (;;)
	{
		int len = ethernet_recv_nb(frame, MAX_FRAME);
		if (len <= 0) break;
		if (len < 14) continue;
		if (!memcmp(frame + 6, mac, 6)) continue;  // our own transmit, echoed by AF_PACKET
		ring_put(frame, len);                        // ring full: the guest is behind, the frame goes
	}
}

// the room's frames for the card, while the ring has room (the queue holds the rest)
static void poll_room_rx(void)
{
	std::lock_guard<std::mutex> g(room_mtx);
	while (!room_in.empty())
	{
		const std::vector<uint8_t> &f = room_in.front();
		if (!ring_put(f.data(), (int)f.size())) break;
		room_in.pop_front();
	}
}

void ne2000_room(bool on)
{
	if (on == room_on) return;
	room_on = on;
	std::lock_guard<std::mutex> g(room_mtx);
	room_out.clear();
	room_in.clear();
	printf("[ne2000] %s\n", on ? "frames go to the netplay room" : "frames go to the MiSTer's network");
}

bool ne2000_room_take(uint8_t *buf, size_t cap, size_t *len)
{
	std::lock_guard<std::mutex> g(room_mtx);
	if (room_out.empty()) return false;
	const std::vector<uint8_t> &f = room_out.front();
	size_t n = f.size() < cap ? f.size() : cap;
	memcpy(buf, f.data(), n);
	*len = n;
	room_out.pop_front();
	return true;
}

void ne2000_room_give(const uint8_t *frame, size_t len)
{
	if (len < 14 || len > MAX_FRAME) return;
	std::lock_guard<std::mutex> g(room_mtx);
	if (room_in.size() >= ROOM_QUEUE) room_in.pop_front();
	room_in.push_back(std::vector<uint8_t>(frame, frame + len));
}

void ne2000_poll(void)
{
	if (!running || !win) return;

	wr32(OFF_HEARTBEAT, ++heartbeat);

	int mode = mode_from_status();
	if (mode != cur_mode)
	{
		cur_mode = mode;
		if (mode == MODE_OFF || mode == MODE_ROOM) close_link();
		else open_link(mode);
	}

	poll_tx();
	if (link_open) poll_rx();
	if (cur_mode == MODE_ROOM) poll_room_rx();

	uint16_t st = rd16(OFF_STATUS);
	if ((st & ST_COMM_OK) != (last_status & ST_COMM_OK))
		printf("[ne2000] core %s the window\n", (st & ST_COMM_OK) ? "talks to" : "lost");
	last_status = st;
}
