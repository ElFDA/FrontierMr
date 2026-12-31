// netplay_session.h — NES, SNES, Game Boy 2P, arcade and Neo Geo netplay session engine (SPEC.md 3, 4, 7, 10, 11, 12, 14)
//
// Single-threaded and free of OS calls: the mailbox is a plain pointer and
// the network sits behind Transport, so the whole engine runs in the x86
// unit tests against a model of the FPGA side.

#ifndef NETPLAY_SESSION_H
#define NETPLAY_SESSION_H

#include <stdint.h>
#include <stddef.h>
#include <vector>
#include "netplay_proto.h"

namespace netplay {

struct Mailbox
{
	volatile uint8_t *base;
	uint64_t rd(uint32_t off) const { return *(volatile uint64_t *)(base + off); }
	void wr(uint32_t off, uint64_t v) const { *(volatile uint64_t *)(base + off) = v; }
};

class Transport
{
public:
	virtual ~Transport() {}
	virtual void send(const uint8_t *buf, size_t len) = 0;
	virtual int  recv(uint8_t *buf, size_t cap) = 0;   // length, or -1 if nothing waiting
	virtual void lock_peer() = 0;                        // host: talk only to the last sender from now on
};

enum Mode : uint8_t { M_OFF, M_HOST, M_JOIN, M_RECORD, M_REPLAY };

enum Phase : uint8_t
{
	PH_WAIT_CORE,   // waiting for the core's MAGIC and a loaded ROM
	PH_HANDSHAKE,   // HELLO / HELLO_ACK
	PH_ARM,         // CTRL.enable written, waiting for the core to hold reset
	PH_RELOAD,      // main thread is reloading the ROM
	PH_SETTLE,      // give the .sav time to load
	PH_READY,       // START exchange
	PH_RUN,
	PH_DONE,
};

struct LocalInfo
{
	System   system = SYS_NES;
	uint8_t  core_build[16];
	uint8_t  rom_md5[16];
	uint8_t  sav_md5[16];
	uint8_t  rom2_md5[16];      // Game Boy 2P: gb2's ROM (= rom_md5 for one game)
	uint8_t  boot_md5[16];      // Game Boy 2P: the loaded boot ROMs, zeros for none
	uint32_t rtc_time;          // Game Boy 2P: this side's time for the cart RTC
	uint64_t dip;               // arcade: this side's DIP switches
	Settings settings;          // NES
	SnesSettings snes;          // SNES
	GbSettings gb;              // Game Boy 2P
	NeoSettings neo;            // Neo Geo (its BIOS files' md5 in boot_md5)
	uint8_t  rom_region;        // NES: see rom_region_from_header(); SNES: 0 supported, 1 refused chip;
	                            // Game Boy 2P: 0 supported, 1 MegaDuck; arcade: 0 supported, 1 NVRAM;
	                            // Neo Geo: 0 a cartridge, 1 a CD
};

// Record/replay data: one controller sample and one CRC per frame.
struct Recording
{
	uint8_t               delay = 0;   // input delay the recording was made with
	System                system = SYS_NES;
	uint32_t              rtc_time = 0;   // Game Boy 2P: the cart RTC's start time
	uint64_t              dip = 0;        // arcade: the DIP switches
	std::vector<uint16_t> joy;
	std::vector<uint32_t> crc;
};

struct Timing
{
	uint32_t hello_ms   = 250;    // join: HELLO resend
	uint32_t start_ms   = 100;    // START resend
	uint32_t resend_ms  = 15;     // INPUT resend while nothing new
	uint32_t timeout_ms = 5000;   // peer silent this long: connection lost
	uint32_t arm_ms     = 2000;   // core must reach ARMED within this
	uint32_t settle_ms  = 1000;   // after reload, before START
};

class Session
{
public:
	Session(Mode mode, uint8_t delay, Mailbox mb, Transport *net, Recording *rec,
	        uint8_t session_seed, Timing t = Timing());

	// Call once before the first step(); a new ROM load means a new Session.
	void set_local(const LocalInfo &info);

	void step(uint64_t now_ms);
	void stop(uint64_t now_ms, const char *why);   // user or core change

	// Main-thread handshake for the ROM reload (SPEC.md "Sessionsstart" 3-4).
	bool reload_requested() const { return reload_req_; }
	void reload_done(uint64_t now_ms);

	Phase       phase()   const { return phase_; }
	bool        failed()  const { return failed_; }
	const char *message() const { return msg_; }
	uint32_t    msg_seq() const { return msg_seq_; }

	uint32_t frames()      const { return local_next_; }
	uint32_t crc_checked() const { return crc_checked_; }
	uint16_t stalls()      const { return stalls_; }
	uint8_t  session_id()  const { return sess_; }
	uint8_t  delay()       const { return delay_; }
	// Game Boy 2P: the cart RTC's start time both sides use (the host's), valid
	// once the session has armed; the main thread sends it before the reload.
	uint32_t rtc_time()    const { return rtc_time_; }
	// Arcade: the DIP switches both sides use (the host's), valid once armed;
	// the main thread sends them in place of the ROM reload (SPEC.md 12.4).
	uint64_t dip()         const { return dip_; }
	// The join was refused for its settings and can take the host's (the main
	// thread sets them and starts the session again):
	// true, and the host's packed settings.
	bool host_settings(uint32_t *out) const { if (take_) *out = host_settings_; return take_; }

private:
	static constexpr uint32_t WIN = 1024;   // frames of history kept per stream

	struct Slot16 { uint32_t f; uint16_t v; bool ok; };
	struct Slot32 { uint32_t f; uint32_t v; bool ok; };

	void say(const char *fmt, ...);
	void fail(uint64_t now, uint8_t bye_reason, const char *fmt, ...);
	void finish_ok(uint64_t now, const char *text);
	void send(const Packet &p);
	void send_hello(uint8_t type, uint8_t accept, uint8_t reason, uint8_t version = 0);
	uint8_t compare_peer(const Hello &h) const;
	void handle_packet(uint64_t now, const Packet &p);
	void arm(uint64_t now);
	void start_run(uint64_t now);
	void run(uint64_t now);
	void put_crc(Slot32 *ring, uint32_t f, uint32_t v, uint64_t now);
	System sys() const { return info_.system; }
	bool   wide() const { return wide_input(info_.system); }
	bool   plays_gb2() const { return info_.system == SYS_GB2P && mode_ == M_JOIN; }
	uint32_t packed_settings() const;
	// CTRL. Neo Geo: written with a new heartbeat on every step while enabled,
	// from the start (the main thread armed the core before the ROM set loaded)
	void set_ctrl(bool enable, bool run);
	bool       ctrl_en_ = false, ctrl_run_ = false;
	uint16_t   hb_ = 0;

	Mode       mode_;
	uint8_t    delay_;
	Mailbox    mb_;
	Transport *net_;
	Recording *rec_;
	Timing     t_;

	Phase      phase_ = PH_WAIT_CORE;
	bool       have_info_ = false;
	LocalInfo  info_ {};
	uint8_t    sess_ = 0;
	uint8_t    seed_;
	uint32_t   rtc_time_ = 0;
	uint64_t   dip_ = 0;
	bool       failed_ = false;
	bool       take_ = false;           // host_settings()
	uint32_t   host_settings_ = 0;
	bool       reload_req_ = false;
	bool       peer_started_ = false;
	char       msg_[96] = "Netplay: waiting for core";
	uint32_t   msg_seq_ = 1;

	uint64_t   t_phase_ = 0, t_hello_ = 0, t_start_ = 0, t_input_ = 0, t_rx_ = 0;

	uint32_t   local_next_ = 0;     // next LOCAL[] frame expected from the FPGA
	uint32_t   remote_next_ = 0;    // first remote frame not yet received
	uint32_t   input_next_ = 0;     // next INPUT[] frame to write
	uint32_t   crc_next_ = 0;       // next CRC[] frame expected from the FPGA
	uint32_t   crc_checked_ = 0;
	uint16_t   stalls_ = 0;

	std::vector<Slot16> local_, remote_;
	std::vector<Slot32> my_crc_, peer_crc_;
};

} // namespace netplay

#endif
