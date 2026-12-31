// rfu_link.h — the wireless adapter's packets between two MiSTers (SPEC.md 13.5):
// a small reliable, ordered channel over the netplay Transport (UDP, direct or
// through the server). No lockstep: the adapter's protocol tolerates the delay.
// No OS calls (time comes in as an argument), so it builds in the x86 tests.

#ifndef RFU_LINK_H
#define RFU_LINK_H

#include <stdint.h>
#include <stddef.h>
#include <deque>
#include <map>
#include <vector>
#include <functional>
#include "netplay_session.h"   // Transport

class RfuLink
{
public:
	static const size_t MAX_PAYLOAD = 128;     // gpSP's largest RFU1 packet is 104 bytes
	using Deliver = std::function<void(const uint8_t *buf, size_t len)>;

	// sid: this link's random session id (0 is not allowed). A new game on
	// either side is a new link with a new id; packets of an old one are ignored.
	RfuLink(netplay::Transport *t, bool host, uint32_t sid) : t_(t), host_(host), sid_(sid ? sid : 1) {}

	void send(const uint8_t *buf, size_t len);         // reliable, in order
	void tick(uint64_t now_ms, const Deliver &deliver);  // receive, resend, keep alive

	bool connected() const { return connected_; }
	bool lost(uint64_t now_ms) const { return connected_ && now_ms - last_rx_ > 10000; }
	const char *refusal() const { return refusal_; }  // the other side is not a wireless adapter
	uint32_t restarts() const { return restarts_; }    // the other side came back with a new link

	// observation (tests)
	size_t unacked() const { return out_.size(); }
	uint32_t resent() const { return resent_; }
	uint32_t sent() const { return sent_; }
	uint32_t received() const { return received_; }
	uint32_t foreign() const { return foreign_; }
	uint32_t rtt_ms() const { return rtt_ ? (rtt_ + 4) / 8 : 0; }   // round trip, smoothed (0: none yet)

private:
	enum : uint8_t { T_HELLO = 0, T_DATA = 1, T_ACK = 2 };
	static const uint8_t VERSION = 2;
	static const size_t HDR = 20;              // "NPW1" type seq16 ack16 len16 version from32 to32
	static const uint16_t WINDOW = 256;        // out-of-order packets kept

	struct Out { uint16_t seq; uint64_t sent, first; bool resent; std::vector<uint8_t> data; };

	netplay::Transport *t_;
	bool host_, connected_ = false, locked_ = false;
	uint32_t sid_, peer_sid_ = 0;              // ours, theirs (0: none yet)
	uint32_t restarts_ = 0;
	const char *refusal_ = nullptr;
	uint16_t next_seq_ = 1;                    // ours
	uint16_t expect_ = 1;                      // theirs, next in order
	std::deque<Out> out_;
	std::map<uint16_t, std::vector<uint8_t>> early_;   // theirs, ahead of expect_
	uint64_t last_hello_ = 0, last_ack_ = 0, last_rx_ = 0, now_ = 0;
	bool ack_due_ = false;
	uint32_t resent_ = 0, sent_ = 0, received_ = 0, foreign_ = 0;
	uint32_t rtt_ = 0;                         // 8 x smoothed round trip in ms

	void put(uint8_t type, uint16_t seq, const uint8_t *data, size_t len);
	void on_ack(uint16_t ack);
	void restart();
};

#endif
