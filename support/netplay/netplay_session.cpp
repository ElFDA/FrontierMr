// netplay_session.cpp — see netplay_session.h and SPEC.md

#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include "netplay_session.h"

namespace netplay {

Session::Session(Mode mode, uint8_t delay, Mailbox mb, Transport *net, Recording *rec,
                 uint8_t session_seed, Timing t)
	: mode_(mode), delay_(delay), mb_(mb), net_(net), rec_(rec), t_(t), seed_(session_seed)
{
	// A replay must use the delay it was recorded with, or every input shifts.
	if (mode_ == M_REPLAY && rec_ && rec_->delay) delay_ = rec_->delay;
	if (mode_ == M_RECORD && rec_) rec_->delay = delay_;
	local_.assign(WIN, Slot16{0, 0, false});
	remote_.assign(WIN, Slot16{0, 0, false});
	my_crc_.assign(WIN, Slot32{0, 0, false});
	peer_crc_.assign(WIN, Slot32{0, 0, false});
}

void Session::set_local(const LocalInfo &info)
{
	info_ = info;
	have_info_ = true;
	// Neo Geo: the main thread armed the core (session 0) before the ROM set
	// loaded; keep it armed until the session has an id (SPEC.md 14.2)
	if (sys() == SYS_NEOGEO) { ctrl_en_ = true; ctrl_run_ = false; }
}

void Session::set_ctrl(bool enable, bool run)
{
	ctrl_en_ = enable;
	ctrl_run_ = run;
	bool neo = sys() == SYS_NEOGEO;
	mb_.wr(MB_CTRL, ctrl_word(enable, run, sess_, plays_gb2(), neo ? ++hb_ : 0));
}

// ---------------------------------------------------------------------------
// Messages and endings

void Session::say(const char *fmt, ...)
{
	va_list ap;
	va_start(ap, fmt);
	vsnprintf(msg_, sizeof(msg_), fmt, ap);
	va_end(ap);
	msg_seq_++;
}

void Session::fail(uint64_t now, uint8_t bye_reason, const char *fmt, ...)
{
	(void)now;
	va_list ap;
	va_start(ap, fmt);
	vsnprintf(msg_, sizeof(msg_), fmt, ap);
	va_end(ap);
	msg_seq_++;

	if (phase_ >= PH_ARM || ctrl_en_) set_ctrl(false, false);
	if (net_ && phase_ >= PH_HANDSHAKE)
	{
		Packet p {};
		p.type = P_BYE;
		p.session = sess_;
		p.reason = bye_reason;
		send(p);
	}
	failed_ = true;
	reload_req_ = false;
	phase_ = PH_DONE;
}

void Session::finish_ok(uint64_t now, const char *text)
{
	(void)now;
	set_ctrl(false, false);
	say("%s", text);
	phase_ = PH_DONE;
}

void Session::stop(uint64_t now, const char *why)
{
	if (phase_ == PH_DONE) return;
	fail(now, 0, "%s", why);
	failed_ = false;   // a requested stop is not an error
}

// ---------------------------------------------------------------------------
// Network helpers

void Session::send(const Packet &p)
{
	uint8_t buf[MAX_PACKET];
	size_t n = encode(p, buf, sizeof(buf), wide());
	if (n && net_) net_->send(buf, n);
}

void Session::send_hello(uint8_t type, uint8_t accept, uint8_t reason, uint8_t version)
{
	Packet p {};
	p.type = type;
	p.session = sess_;
	p.hello.version = version ? version : proto_version(sys());
	p.hello.system = sys();
	memcpy(p.hello.core_build, info_.core_build, 16);
	memcpy(p.hello.rom_md5, info_.rom_md5, 16);
	memcpy(p.hello.sav_md5, info_.sav_md5, 16);
	memcpy(p.hello.rom2_md5, info_.rom2_md5, 16);
	memcpy(p.hello.boot_md5, info_.boot_md5, 16);
	p.hello.rtc_time = info_.rtc_time;
	p.hello.dip = info_.dip;
	p.hello.settings = packed_settings();
	p.hello.delay = delay_;
	p.hello.accept = accept;
	p.hello.reason = reason;
	send(p);
}

uint32_t Session::packed_settings() const
{
	switch (sys())
	{
	case SYS_SNES: return pack_settings(info_.snes);
	case SYS_GB2P: return pack_settings(info_.gb);
	case SYS_ARCADE: return 0;   // the DIP switches are the host's (SPEC.md 12.4)
	case SYS_NEOGEO: return pack_settings(info_.neo);
	default:       return pack_settings(info_.settings);
	}
}

uint8_t Session::compare_peer(const Hello &h) const
{
	if (h.version < PROTO_VERSION || h.version > PROTO_VERSION_MAX) return REJ_PROTOCOL;
	uint8_t peer_sys = h.version >= 2 ? h.system : (uint8_t)SYS_NES;
	if (peer_sys != sys()) return REJ_OTHER_SYSTEM;
	if (h.version != proto_version(sys())) return REJ_PROTOCOL;
	if (memcmp(h.core_build, info_.core_build, 16)) return REJ_CORE;
	if (memcmp(h.rom_md5, info_.rom_md5, 16)) return REJ_ROM;
	if (sys() == SYS_GB2P && memcmp(h.rom2_md5, info_.rom2_md5, 16)) return REJ_ROM;
	if (memcmp(h.sav_md5, info_.sav_md5, 16)) return REJ_SAV;
	if (h.settings != packed_settings()) return REJ_SETTINGS;
	if (sys() == SYS_GB2P && memcmp(h.boot_md5, info_.boot_md5, 16)) return REJ_SETTINGS;
	if (sys() == SYS_NEOGEO && memcmp(h.boot_md5, info_.boot_md5, 16)) return REJ_BIOS;
	return REJ_OK;
}

// ---------------------------------------------------------------------------

void Session::step(uint64_t now)
{
	// Neo Geo: a new heartbeat on every step while CTRL is enabled (SPEC.md 14.3)
	if (sys() == SYS_NEOGEO && ctrl_en_ && phase_ != PH_DONE) set_ctrl(ctrl_en_, ctrl_run_);

	// Drain the socket first: handshake and run both depend on it.
	if (net_ && phase_ != PH_DONE && phase_ != PH_WAIT_CORE)
	{
		uint8_t buf[MAX_PACKET];
		Packet p;
		int n;
		while (phase_ != PH_DONE && (n = net_->recv(buf, sizeof(buf))) >= 0)
			if (decode(buf, (size_t)n, &p, wide())) handle_packet(now, p);
	}

	switch (phase_)
	{
	case PH_WAIT_CORE:
		if (!have_info_ || mb_.rd(MB_MAGIC) != mailbox_magic(sys())) break;
		if (sys() == SYS_NEOGEO)
		{
			// The core was armed before the ROM set loaded and holds the
			// machine in reset (SPEC.md 14.2). Not armed: it has run, and a
			// session would start from what the game left behind.
			if (decode_status(mb_.rd(MB_STATUS)).state != FS_ARMED)
			{
				fail(now, 0, "Netplay: load the game again (the core was not held)");
				break;
			}
		}
		// A previous session may have just written CTRL=0: wait until the core
		// has seen it, or a fast re-arm would land before it ever went IDLE.
		else if (decode_status(mb_.rd(MB_STATUS)).state != FS_IDLE)
		{
			set_ctrl(false, false);
			break;
		}
		{
			uint8_t r = sys() == SYS_SNES ? check_local(info_.snes, info_.rom_region, delay_)
			          : sys() == SYS_GB2P ? check_local(info_.gb, info_.rom_region, delay_)
			          : sys() == SYS_ARCADE ? check_local_arcade(info_.rom_region, delay_)
			          : sys() == SYS_NEOGEO ? check_local_neogeo(info_.rom_region, delay_)
			                              : check_local(info_.settings, info_.rom_region, delay_);
			if (r != REJ_OK)
			{
				// nothing armed yet: no BYE, no CTRL write (Neo Geo: the machine goes)
				if (ctrl_en_) set_ctrl(false, false);
				say("Netplay: %s", reject_text(sys(), r));
				failed_ = true;
				phase_ = PH_DONE;
				break;
			}
		}
		t_phase_ = now;
		if (mode_ == M_HOST || mode_ == M_JOIN)
		{
			phase_ = PH_HANDSHAKE;
			sess_ = 0;
			say(mode_ == M_HOST ? "Netplay: waiting for player 2" : "Netplay: connecting to host");
		}
		else
		{
			sess_ = seed_ ? seed_ : 1;
			arm(now);
		}
		break;

	case PH_HANDSHAKE:
		if (mode_ == M_JOIN && now - t_hello_ >= t_.hello_ms)
		{
			t_hello_ = now;
			send_hello(P_HELLO, 0, 0);
		}
		break;

	case PH_ARM:
		if (decode_status(mb_.rd(MB_STATUS)).state == FS_ARMED)
		{
			reload_req_ = true;
			phase_ = PH_RELOAD;
			t_phase_ = now;
			say(sys() == SYS_ARCADE ? "Netplay: resetting the game" : "Netplay: loading ROM");
		}
		else if (now - t_phase_ > t_.arm_ms)
		{
			fail(now, 0, "Netplay: core did not respond");
		}
		break;

	case PH_RELOAD:
		break;   // reload_done() moves on

	case PH_SETTLE:
		if (now - t_phase_ < t_.settle_ms) break;
		for (uint32_t f = 0; f < delay_; f++)
			mb_.wr(ring_off(MB_INPUT, f), input_word(sys(), f, sess_, 0, 0));
		input_next_ = delay_;
		if (mode_ == M_HOST || mode_ == M_JOIN)
		{
			phase_ = PH_READY;
			t_start_ = 0;
			t_rx_ = now;
			say("Netplay: waiting for other player");
		}
		else start_run(now);
		break;

	case PH_READY:
		if (now - t_start_ >= t_.start_ms)
		{
			t_start_ = now;
			Packet p {};
			p.type = P_START;
			p.session = sess_;
			send(p);
		}
		if (peer_started_) start_run(now);
		else if (now - t_rx_ > 30000) fail(now, 0, "Netplay: other player did not start");
		break;

	case PH_RUN:
		run(now);
		break;

	case PH_DONE:
		break;
	}
}

void Session::handle_packet(uint64_t now, const Packet &p)
{
	// Before a session id is agreed only HELLO/HELLO_ACK make sense.
	if (phase_ == PH_HANDSHAKE)
	{
		if (mode_ == M_HOST && p.type == P_HELLO)
		{
			uint8_t r = compare_peer(p.hello);
			if (r == REJ_OK && (p.hello.delay < 2 || p.hello.delay > 15)) r = REJ_DELAY;
			if (r != REJ_OK)
			{
				// in the peer's own format, so a version 1 peer (NES, Mesen) or
				// an older build can read why instead of timing out
				uint8_t v = p.hello.version;
				send_hello(P_HELLO_ACK, 0, r, v >= PROTO_VERSION && v <= PROTO_VERSION_MAX ? v : 0);
				say("Netplay: player 2 rejected: %s", reject_text(sys(), r));
				return;
			}
			net_->lock_peer();
			sess_ = (uint8_t)(seed_ ? seed_ : 1);
			send_hello(P_HELLO_ACK, 1, REJ_OK);
			t_rx_ = now;
			arm(now);
		}
		else if (mode_ == M_JOIN && p.type == P_HELLO_ACK)
		{
			if (!p.hello.accept)
			{
				// the host's own settings come in its answer: take them when the
				// OSD can set them (the main thread does, and starts again)
				if (p.hello.reason == REJ_SETTINGS && settings_takeable(sys(), packed_settings(), p.hello.settings))
				{
					take_ = true;
					host_settings_ = p.hello.settings;
					fail(now, 0, "Netplay: taking the host's settings");
					return;
				}
				fail(now, 0, "Netplay: host refused: %s", reject_text(sys(), p.hello.reason));
				return;
			}
			uint8_t r = compare_peer(p.hello);
			if (r != REJ_OK) { fail(now, 0, "Netplay: %s", reject_text(sys(), r)); return; }
			if (p.hello.delay < 2 || p.hello.delay > 15 || p.session == 0) { fail(now, 0, "Netplay: bad reply from host"); return; }
			net_->lock_peer();
			sess_ = p.session;
			delay_ = p.hello.delay;          // the host's delay wins
			rtc_time_ = p.hello.rtc_time;    // and its clock (Game Boy 2P cart RTC)
			dip_ = p.hello.dip;              // and its DIP switches (arcade)
			t_rx_ = now;
			arm(now);
		}
		return;
	}

	// Join missed our ACK and is still saying HELLO (with session 0): repeat
	// it. The transport is locked to that peer by now.
	if (p.type == P_HELLO)
	{
		if (mode_ == M_HOST && phase_ != PH_DONE) send_hello(P_HELLO_ACK, 1, REJ_OK);
		return;
	}

	if (p.session != sess_) return;
	t_rx_ = now;

	switch (p.type)
	{
	case P_START:
		peer_started_ = true;
		break;

	case P_INPUT:
		peer_started_ = true;             // it only sends INPUT once running
		for (uint32_t i = 0; i < p.input.count; i++)
		{
			uint32_t f = p.input.first_frame + i;
			if (f < p.input.first_frame) break;       // wrapped: malformed
			if (f < remote_next_ || f >= remote_next_ + WIN) continue;
			Slot16 &s = remote_[f % WIN];
			s.f = f; s.v = p.input.joy[i]; s.ok = true;
		}
		while (remote_[remote_next_ % WIN].ok && remote_[remote_next_ % WIN].f == remote_next_)
			remote_next_++;
		break;

	case P_CRC:
		// the peer may start a little earlier: keep its CRCs while we wait
		if (phase_ == PH_RUN || phase_ == PH_READY) put_crc(peer_crc_.data(), p.crc.frame, p.crc.crc, now);
		break;

	case P_BYE:
		if (phase_ != PH_DONE) fail(now, 0, "Netplay: other player left");
		break;

	default:
		break;
	}
}

void Session::arm(uint64_t now)
{
	if (mode_ != M_JOIN) { rtc_time_ = info_.rtc_time; dip_ = info_.dip; }
	// a replay starts the cart RTC where the recording did
	if (mode_ == M_REPLAY && rec_ && sys() == SYS_GB2P) rtc_time_ = rec_->rtc_time;
	if (mode_ == M_REPLAY && rec_ && sys() == SYS_ARCADE) dip_ = rec_->dip;
	if (mode_ == M_RECORD && rec_) { rec_->rtc_time = rtc_time_; rec_->dip = dip_; }
	for (uint32_t i = 0; i < MB_RING; i++)
	{
		// INVALID_WORD, not 0: a zero CRC word decodes as a valid CRC[0] = 0.
		mb_.wr(MB_LOCAL + i * 8, INVALID_WORD);
		mb_.wr(MB_CRC + i * 8, INVALID_WORD);
		mb_.wr(MB_INPUT + i * 8, INVALID_WORD);
	}
	set_ctrl(true, false);
	phase_ = PH_ARM;
	t_phase_ = now;
	say("Netplay: arming core");
}

void Session::reload_done(uint64_t now)
{
	if (phase_ != PH_RELOAD) return;
	reload_req_ = false;
	phase_ = PH_SETTLE;
	t_phase_ = now;
}

void Session::start_run(uint64_t now)
{
	set_ctrl(true, true);
	phase_ = PH_RUN;
	t_rx_ = now;
	t_input_ = 0;
	if (mode_ == M_HOST || mode_ == M_JOIN) say("Netplay: playing (delay %u)", delay_);
	else say(mode_ == M_RECORD ? "Netplay: recording" : "Netplay: replaying");
}

void Session::put_crc(Slot32 *ring, uint32_t f, uint32_t v, uint64_t now)
{
	Slot32 &s = ring[f % WIN];
	s.f = f; s.v = v; s.ok = true;

	Slot32 *other = (ring == my_crc_.data()) ? peer_crc_.data() : my_crc_.data();
	Slot32 &o = other[f % WIN];
	if (o.ok && o.f == f)
	{
		if (o.v != v) { fail(now, 1, "Netplay: DESYNC at frame %u", f); return; }
		crc_checked_++;
	}
}

void Session::run(uint64_t now)
{
	Status st = decode_status(mb_.rd(MB_STATUS));
	stalls_ = st.stalls;
	if (st.state == FS_ERROR)
	{
		if (st.error & FE_RELOAD) fail(now, 0, "Netplay: ROM reloaded, session ended");
		else fail(now, 0, "Netplay: core ran out of input (error %u)", st.error);
		return;
	}

	// LOCAL[] from the FPGA
	bool fresh = false;
	uint16_t joy;
	while (decode_local(sys(), mb_.rd(ring_off(MB_LOCAL, local_next_)), local_next_, sess_, &joy))
	{
		Slot16 &s = local_[local_next_ % WIN];
		s.f = local_next_; s.v = joy; s.ok = true;
		if (mode_ == M_RECORD && rec_) rec_->joy.push_back(joy);
		local_next_++;
		fresh = true;
	}

	if (mode_ == M_HOST || mode_ == M_JOIN)
	{
		// Every INPUT packet repeats the last few frames, so a lost packet is
		// covered by the next one. Resend even with nothing new: the peer may
		// be stalled waiting on exactly the packet that was lost.
		if (local_next_ && (fresh || now - t_input_ >= t_.resend_ms))
		{
			t_input_ = now;
			Packet p {};
			p.type = P_INPUT;
			p.session = sess_;
			uint32_t n = local_next_ < (uint32_t)MAX_HISTORY ? local_next_ : (uint32_t)MAX_HISTORY;
			p.input.first_frame = local_next_ - n;
			p.input.count = (uint8_t)n;
			for (uint32_t i = 0; i < n; i++) p.input.joy[i] = local_[(p.input.first_frame + i) % WIN].v;
			send(p);
		}
		if (now - t_rx_ > t_.timeout_ms)
		{
			fail(now, 2, "Netplay: connection lost");
			return;
		}
	}

	// INPUT[k] = combine(LOCAL[k-D] here, LOCAL[k-D] there)
	for (;;)
	{
		// Paced by the core in every mode: INPUT[k] is written only after the
		// core has posted LOCAL[k-D], so the 256-entry ring can never overrun.
		uint32_t src = input_next_ - delay_;
		if (src >= local_next_) break;
		uint16_t me, other = 0;

		if (mode_ == M_REPLAY)
		{
			if (!rec_ || src >= rec_->joy.size()) break;
			me = rec_->joy[src];                     // the recording replaces the pad
		}
		else me = local_[src % WIN].v;

		if (mode_ == M_HOST || mode_ == M_JOIN)
		{
			if (src >= remote_next_) break;
			other = remote_[src % WIN].v;
		}

		uint16_t p1 = (mode_ == M_JOIN) ? other : me;
		uint16_t p2 = (mode_ == M_JOIN) ? me : other;
		mb_.wr(ring_off(MB_INPUT, input_next_), input_word(sys(), input_next_, sess_, p1, p2));
		input_next_++;
	}

	// CRC[] from the FPGA
	uint32_t c;
	while (phase_ == PH_RUN && decode_crc(mb_.rd(ring_off(MB_CRC, crc_next_)), crc_next_, &c))
	{
		uint32_t f = crc_next_++;
		if (mode_ == M_RECORD && rec_) rec_->crc.push_back(c);
		else if (mode_ == M_REPLAY && rec_)
		{
			if (f < rec_->crc.size())
			{
				if (rec_->crc[f] != c) { fail(now, 0, "Netplay: replay DESYNC at frame %u", f); return; }
				crc_checked_++;
			}
		}
		else
		{
			Packet p {};
			p.type = P_CRC;
			p.session = sess_;
			p.crc.frame = f;
			p.crc.crc = c;
			send(p);
			put_crc(my_crc_.data(), f, c, now);
		}
	}

	if (mode_ == M_REPLAY && rec_ && phase_ == PH_RUN && crc_next_ >= rec_->crc.size() && crc_next_ > 0)
	{
		char text[96];
		snprintf(text, sizeof(text), "Netplay: replay OK, %u frames match", crc_checked_);
		finish_ok(now, text);
	}
}

} // namespace netplay
