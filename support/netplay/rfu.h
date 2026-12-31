// rfu.h — the GBA Wireless Adapter (RFU), emulated on the HPS (SPEC.md 13.4).
//
// Ported from gpSP's rfu.c (Copyright (C) 2023 David Guillen Fandos,
// GPL-2.0-or-later); the protocol as documented by afska and davidgfnet in
// gba-link-connection (docs/wireless_adapter.md). The packets between adapters
// are gpSP's (RFU1), so a later bridge to RetroArch can carry them unchanged.
//
// The core collects a whole command (0x9966LLCC + LL words) and asks once per
// command; the NINTENDO handshake and the word streaming stay in the FPGA.
// Not thread-safe: one thread (the netplay thread) owns an Rfu.

#ifndef RFU_H
#define RFU_H

#include <stdint.h>
#include <stddef.h>
#include <functional>

class Rfu
{
public:
	static const int MAX_PEERS = 4;           // other players this adapter can see
	static const int MAX_WORDS = 255;         // longest answer

	// peer: 0..MAX_PEERS-1, or -1 for every peer (broadcast)
	using Send = std::function<void(int peer, const uint8_t *buf, size_t len)>;

	Rfu(Send send, uint32_t seed);

	void reset();                             // SD pulse, or the core's reset

	// A complete command from the GBA. Returns the number of answer words in
	// out (the FPGA sends the ack 0x99660080|cmd|n<<8 before them), or a
	// negative error code (the FPGA sends 0x996601ee and then -result).
	int command(uint8_t cmd, const uint32_t *data, int len, uint32_t *out);

	// After the ack of Wait, SendDataWait or RetransmitAndWait the adapter is
	// clock master: call begin_wait(), then wait_poll() until it returns words
	// to push to the GBA (the event and its words, 0x80000000 last).
	static bool waits(uint8_t cmd) { return cmd == 0x27 || cmd == 0x25 || cmd == 0x37; }
	void begin_wait(uint32_t now_ms);
	int wait_poll(uint32_t now_ms, uint32_t *out);

	void frame();                             // once per GBA frame (TTLs, host broadcast)
	void receive(int peer, const uint8_t *buf, size_t len);   // a packet from a peer

	// observation (tests, OSD)
	enum State { IDLE, HOST, CONNECTING, CLIENT };
	State state() const { return state_; }

private:
	Send send_;
	uint32_t rng_;
	State state_ = IDLE;
	uint32_t buf_[MAX_WORDS];                 // command data, then answer
	uint8_t timeout_frames_ = 32, rtx_max_ = 4;
	uint32_t wait_start_ = 0;
	bool waiting_ = false;

	struct { uint32_t buf[23]; uint8_t blen; } tx_ {};

	struct Pkt { uint32_t len; uint8_t data[16]; };
	struct Client { int peer; uint16_t devid, ttl; bool unacked; Pkt pkts[4]; };   // unacked: the last host data
	struct { uint16_t devid; uint8_t tx_ttl; uint32_t bdata[6]; Client clients[4]; } host_ {};

	struct HPkt { uint16_t len; uint8_t data[128]; };
	struct { uint16_t devid, clnum; int host_peer; HPkt pkts[4]; } client_ {};

	struct Bcst { bool valid; uint8_t ttl; uint16_t devid; uint32_t data[6]; };
	Bcst peer_bcst_[MAX_PEERS] {};

	uint16_t new_devid();
	uint32_t rand();
	bool data_avail() const;
	void send_cmd(int peer, uint32_t ptype, uint32_t h);
	void send_bcast(uint32_t ptype, uint32_t h, const uint32_t *pload);
	void send_data(int peer, uint32_t ptype, uint32_t h, const uint32_t *pload, unsigned plen);
};

#endif
