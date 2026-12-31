// eth_link.h — ao486's network card frames between two MiSTers (SPEC.md 15.4):
// the card's Ethernet frames over the netplay Transport (UDP, direct or through
// the server). Not reliable and not ordered, as Ethernet is not: IPX games and
// TCP do their own resending. No lockstep. No OS calls (time comes in as an
// argument), so it builds in the x86 tests.

#ifndef ETH_LINK_H
#define ETH_LINK_H

#include <stdint.h>
#include <stddef.h>
#include <functional>
#include "netplay_session.h"   // Transport

class EthLink
{
public:
	static const size_t MIN_FRAME = 14;        // an Ethernet header
	static const size_t MAX_FRAME = 1536;      // the card's slot (a frame is at most 1514 bytes)
	static const size_t HDR = 14;              // "NPE1" type version from32 to32
	using Deliver = std::function<void(const uint8_t *frame, size_t len)>;

	// sid: this side's random id for this pairing (0 is not allowed). The other
	// side coming back with a new id (its core loaded again) starts over.
	EthLink(netplay::Transport *t, uint32_t sid) : t_(t), sid_(sid ? sid : 1) {}

	void send(const uint8_t *frame, size_t len);          // dropped until connected (no cable yet)
	void tick(uint64_t now_ms, const Deliver &deliver);   // receive, hello, keep alive

	bool connected() const { return connected_; }
	// ten seconds without a packet from the side it last heard (also after that
	// side came back with a new id and then went quiet)
	bool lost(uint64_t now_ms) const { return peer_sid_ && now_ms - last_rx_ > 10000; }
	const char *refusal() const { return refusal_; }     // the other side is not a network card
	uint32_t restarts() const { return restarts_; }

	// observation (netplay.log, tests)
	uint32_t sent() const { return sent_; }
	uint32_t received() const { return received_; }
	uint32_t dropped() const { return dropped_; }        // frames to send before the link was up, or too long
	uint32_t foreign() const { return foreign_; }

private:
	enum : uint8_t { T_HELLO = 0, T_FRAME = 1 };
	static const uint8_t VERSION = 1;

	netplay::Transport *t_;
	uint32_t sid_, peer_sid_ = 0;
	bool connected_ = false, locked_ = false;
	const char *refusal_ = nullptr;
	uint64_t now_ = 0, last_hello_ = 0, last_rx_ = 0;
	bool hello_sent_ = false;
	uint32_t restarts_ = 0, sent_ = 0, received_ = 0, dropped_ = 0, foreign_ = 0;

	void put(uint8_t type, const uint8_t *data, size_t len);
};

#endif
