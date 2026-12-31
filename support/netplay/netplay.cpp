// netplay.cpp — NES, SNES and Game Boy 2P lockstep netplay, Main_MiSTer integration (SPEC.md 7, 10, 11)
//
// Threading: everything that touches SPI or the OSD (status bits, ROM reload,
// Info boxes) runs on the main thread in netplay_poll()/netplay_note_file().
// The netplay thread owns the Session, the UDP socket and the DDR3 mailbox,
// which is plain memory and needs no SPI.

#include <stdio.h>
#include <stdarg.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <unistd.h>
#include <time.h>
#include <errno.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <sys/mount.h>
#include <dirent.h>
#include <ctype.h>
#include <poll.h>
#include <map>
#include <deque>
#include <set>
#include <vector>
#include <algorithm>
#include <pthread.h>
#include <atomic>
#include <memory>
#include <thread>
#include "rfu.h"
#include "rfu_mailbox.h"
#include "rfu_link.h"
#include <netdb.h>
#include <arpa/inet.h>
#include <sys/socket.h>
#include <netinet/in.h>

#include <atomic>
#include <mutex>
#include <string>

#include "../../user_io.h"
#include "../../shmem.h"
#include "../../file_io.h"
#include "../../menu.h"
#include "../../spi.h"
#include "md5.h"
#include "version_note.h"
#include "member.h"
#include "menu_mgl.h"
#include "http_req.h"
#include "../snes/bsx_save.h"
#include "../snes/snes.h"
#include "../arcade/mra_loader.h"
#include "../neogeo/neogeo_loader.h"
#include "../../frontier.h"   // FRONTIER
#include "../../fpga_io.h"

#include "score.h"
#include "netplay.h"
#include "../x86/x86.h"
#include "ne2000.h"
#include "eth_link.h"
#include "netplay_proto.h"
#include "netplay_session.h"

using namespace netplay;

// ---------------------------------------------------------------------------
// Configuration: /media/fat/netplay.ini

static void split_hostport(const char *in, uint16_t def, char *host, size_t cap, uint16_t *port);

struct Config
{
	Mode     mode = M_OFF;
	char     peer[128] = {};
	uint16_t port = 7845;
	uint8_t  delay = 2;
	char     file[512] = "";              // empty: one file per game, see recording_path()
	char     server[128] = {};            // netplay-server "host[:port]": lobby, relay, games
	char     key[64] = {};
	char     name[17] = {};               // player name in the lobby (clean_name)
	bool     direct = true;               // server mode: try hole punching
	char     bsx[8] = {};                 // Satellaview: server, sd, off (empty: server when server= is set)
	bool     member = true;               // a member card (member.cpp): off with member=off
	char     server_pin[160] = {};        // the server's TLS fingerprint ahead (http_req.h; else kept the first time)
	bool     notify = true;               // the main menu's notices of new rooms: notify=off none
	bool     bsx_keep = false;            // the BS-X's programs kept on the card (bsx_keep=on; else broadcast only)
};

// Player names: letters, digits, space and -_. , at most NP_NAME_MAX (the server
// cuts them there too); å ä ö -> a a o (the OSD font has no such letters),
// anything else dropped (SPEC.md 7, "Names").
#define NP_NAME_MAX 12

static void clean_name(const char *in, char *out, size_t cap)
{
	size_t n = 0;
	for (const unsigned char *p = (const unsigned char *)in; *p && n + 1 < cap && n < NP_NAME_MAX; p++)
	{
		char c = 0;
		if (*p == 0xC3 && p[1])
		{
			p++;
			switch (*p)
			{
			case 0xA5: case 0xA4: case 0xA0: case 0xA1: case 0xA2: c = 'a'; break;
			case 0x85: case 0x84: case 0x80: case 0x81: case 0x82: c = 'A'; break;
			case 0xB6: case 0xB8: case 0xB3: c = 'o'; break;
			case 0x96: case 0x98: case 0x93: c = 'O'; break;
			case 0xA9: case 0xA8: c = 'e'; break;
			case 0x89: case 0x88: c = 'E'; break;
			case 0xBC: c = 'u'; break;
			case 0x9C: c = 'U'; break;
			}
		}
		else if (isalnum(*p) && *p < 0x80) c = (char)*p;
		else if (strchr(" -_.", *p) && *p) c = (char)*p;
		if (c) out[n++] = c;
	}
	out[n] = 0;
	while (n && out[n - 1] == ' ') out[--n] = 0;
	size_t lead = strspn(out, " ");
	if (lead) memmove(out, out + lead, n - lead + 1);
}

// "MiSTer-" + the last four hex digits of the network card's MAC
static void default_name(char *out, size_t cap)
{
	const char *ifs[] = { "eth0", "wlan0", "end0" };
	for (const char *i : ifs)
	{
		char path[64], mac[32] = {};
		snprintf(path, sizeof(path), "/sys/class/net/%s/address", i);
		FILE *f = fopen(path, "r");
		if (!f) continue;
		bool ok = fgets(mac, sizeof(mac), f) != nullptr;
		fclose(f);
		size_t l = ok ? strcspn(mac, "\r\n") : 0;
		if (l >= 5)
		{
			snprintf(out, cap, "MiSTer-%c%c%c%c", mac[l - 5], mac[l - 4], mac[l - 2], mac[l - 1]);
			return;
		}
	}
	snprintf(out, cap, "MiSTer");
}

static bool load_config(Config *c)
{
	FILE *f = fopen(getFullPath("netplay.ini"), "r");
	if (!f) return false;

	char line[640];
	bool in_section = false;
	while (fgets(line, sizeof(line), f))
	{
		char *s = line;
		while (*s == ' ' || *s == '\t') s++;
		char *e = s + strcspn(s, ";#\r\n");
		while (e > s && (e[-1] == ' ' || e[-1] == '\t')) e--;
		*e = 0;
		if (!*s) continue;
		if (*s == '[') { in_section = !strcasecmp(s, "[netplay]"); continue; }
		if (!in_section) continue;

		char *eq = strchr(s, '=');
		if (!eq) continue;
		*eq = 0;
		char *k = s, *v = eq + 1;
		for (char *t = eq - 1; t >= k && (*t == ' ' || *t == '\t'); t--) *t = 0;
		while (*v == ' ' || *v == '\t') v++;

		if (!strcasecmp(k, "mode"))
		{
			c->mode = !strcasecmp(v, "host")   ? M_HOST
			        : !strcasecmp(v, "join")   ? M_JOIN
			        : !strcasecmp(v, "record") ? M_RECORD
			        : !strcasecmp(v, "replay") ? M_REPLAY : M_OFF;
		}
		else if (!strcasecmp(k, "peer"))  snprintf(c->peer, sizeof(c->peer), "%s", v);
		else if (!strcasecmp(k, "port"))  c->port = (uint16_t)strtoul(v, nullptr, 10);
		else if (!strcasecmp(k, "delay")) c->delay = (uint8_t)strtoul(v, nullptr, 10);
		else if (!strcasecmp(k, "file"))  snprintf(c->file, sizeof(c->file), "%s", v);
		else if (!strcasecmp(k, "server")) snprintf(c->server, sizeof(c->server), "%s", v);
		else if (!strcasecmp(k, "key"))   snprintf(c->key, sizeof(c->key), "%s", v);
		else if (!strcasecmp(k, "name"))  clean_name(v, c->name, sizeof(c->name));
		else if (!strcasecmp(k, "bsx"))   snprintf(c->bsx, sizeof(c->bsx), "%s", v);
		else if (!strcasecmp(k, "direct")) c->direct = !(!strcasecmp(v, "no") || !strcasecmp(v, "0") || !strcasecmp(v, "off"));
		else if (!strcasecmp(k, "member")) c->member = !(!strcasecmp(v, "no") || !strcasecmp(v, "0") || !strcasecmp(v, "off"));
		else if (!strcasecmp(k, "server_pin")) snprintf(c->server_pin, sizeof(c->server_pin), "%s", v);
		else if (!strcasecmp(k, "notify")) c->notify = !(!strcasecmp(v, "no") || !strcasecmp(v, "0") || !strcasecmp(v, "off"));
		else if (!strcasecmp(k, "bsx_keep")) c->bsx_keep = !strcasecmp(v, "on") || !strcasecmp(v, "yes") || !strcasecmp(v, "1");
	}
	fclose(f);
	// the member card (member.cpp, SPEC.md 7, Members): its key in netplay/, on unless member=off
	{
		std::string dir = getFullPath("netplay");
		mkdir(dir.c_str(), 0755);
		member_set_path(dir + "/member.key");
		member_set_on(c->member);
		// TLS to the server (http_req.h, SPEC.md 7, Encryption): its
		// certificate's fingerprint kept the first time, or server_pin=
		char h[128];
		uint16_t p = c->port;
		h[0] = 0;
		if (c->server[0]) split_hostport(c->server, c->port, h, sizeof(h), &p);
		http_tls_setup(dir + "/servers.txt", h, p, c->server_pin);
	}
	for (char *t = c->key; *t; t++) if (*t == ' ' || *t == '\t') *t = '_';   // one field on the wire
	return true;
}

// "host:port" or "host" -> host, port
static void split_hostport(const char *in, uint16_t def, char *host, size_t cap, uint16_t *port)
{
	snprintf(host, cap, "%s", in);
	*port = def;
	char *c = strrchr(host, ':');
	if (c) { *c = 0; *port = (uint16_t)strtoul(c + 1, nullptr, 10); if (!*port) *port = def; }
}

// member_server: the member card's server (member.cpp): the lobby's, with the
// players' key and this MiSTer's name
static MemberServer member_server(const Config &c)
{
	MemberServer ms;
	if (!c.server[0]) return ms;
	char h[128];
	split_hostport(c.server, c.port, h, sizeof(h), &ms.port);
	ms.host = h;
	ms.key = c.key[0] ? c.key : "-";
	char n[17];
	snprintf(n, sizeof(n), "%s", c.name);
	if (!*n) default_name(n, sizeof(n));
	ms.name = n;
	return ms;
}

// Satellaview (support/snes/bsx.cpp, SPEC 16.4): netplay.ini's bsx= and the
// server for it. Reads the file itself: netplay does not run for BS-X games.
bool netplay_bsx_keep()
{
	Config c;
	load_config(&c);
	return c.bsx_keep;
}

static int netplay_system();
int netplay_bsx_source(std::string *host, uint16_t *port, std::string *key, std::string *name)
{
	if (netplay_system() != SYS_SNES) return 0;   // FRONTIER: the normal SNES core has no receiver
	Config c;
	load_config(&c);
	if (!strcasecmp(c.bsx, "off")) return 0;
	if (!strcasecmp(c.bsx, "sd") || !c.server[0]) return 1;
	char h[128];
	split_hostport(c.server, c.port, h, sizeof(h), port);
	*host = h;
	*key = c.key;
	if (name)
	{
		char n[17];
		snprintf(n, sizeof(n), "%s", c.name);
		if (!*n) default_name(n, sizeof(n));
		*name = n;
	}
	return 2;
}

static bool resolve(const char *host, uint16_t port, sockaddr_in *out)
{
	addrinfo hints {}, *res = nullptr;
	hints.ai_family = AF_INET;
	hints.ai_socktype = SOCK_DGRAM;
	char ps[8];
	snprintf(ps, sizeof(ps), "%u", port);
	if (getaddrinfo(host, ps, &hints, &res) || !res) return false;
	memcpy(out, res->ai_addr, sizeof(*out));
	freeaddrinfo(res);
	return true;
}

// "a.b.c.d:port" -> address; false for anything else
static bool parse_addr(const std::string &s, sockaddr_in *out)
{
	size_t c = s.rfind(':');
	if (c == std::string::npos || c > 15) return false;
	std::string ip = s.substr(0, c);
	char *end = nullptr;
	unsigned long port = strtoul(s.c_str() + c + 1, &end, 10);
	if (!end || *end || !port || port > 65535) return false;
	sockaddr_in a {};
	a.sin_family = AF_INET;
	if (inet_pton(AF_INET, ip.c_str(), &a.sin_addr) != 1 || !a.sin_addr.s_addr) return false;
	a.sin_port = htons((uint16_t)port);
	*out = a;
	return true;
}

static bool unicast(const sockaddr_in &a)
{
	uint32_t ip = ntohl(a.sin_addr.s_addr);
	return ip && (ip >> 28) != 0xE && (ip >> 28) != 0xF;     // not 0, multicast, 240/4 or broadcast
}

static bool is_private(const sockaddr_in &a)
{
	uint32_t ip = ntohl(a.sin_addr.s_addr);
	return (ip >> 24) == 10 || (ip >> 20) == 0xAC1 || (ip >> 16) == 0xC0A8 || (ip >> 24) == 127
	    || (ip >> 16) == 0xA9FE;                                  // 10/8 172.16/12 192.168/16 127/8 169.254/16
}

static bool same_addr(const sockaddr_in &a, const sockaddr_in &b)
{
	return a.sin_addr.s_addr == b.sin_addr.s_addr && a.sin_port == b.sin_port;
}

// Tab-separated fields of a control packet after "NPS1 " (at most 12)
static int split_fields(const char *b, size_t n, std::string *f, int max)
{
	int k = 0;
	f[0].clear();
	for (size_t i = 5; i < n; i++)
	{
		unsigned char c = (unsigned char)b[i];
		if (c == '\t') { if (++k >= max) return 0; f[k].clear(); }
		else if (c == '\r' || c == '\n') break;
		else if (c >= 0x20 && c < 0x7F && f[k].size() < 80) f[k] += (char)c;
	}
	return k + 1;
}

// ---------------------------------------------------------------------------
// UDP

// What a session through the server needs to register
struct ServerReg
{
	bool host;
	char room[17];           // host: its random id; join: the room's id or "*"
	char core[16];
	uint8_t md5[16];
	bool two;                // Game Boy 2P with two games: md5b follows md5 (64 hex digits)
	uint8_t md5b[16];
	char game[200];          // Game Boy 2P with two games: "<game 1> + <game 2>"
};

class Udp : public Transport
{
public:
	bool open_socket(uint16_t port, const char *peer)
	{
		fd_ = socket(AF_INET, SOCK_DGRAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
		if (fd_ < 0) return false;
		int one = 1;
		setsockopt(fd_, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));

		sockaddr_in a {};
		a.sin_family = AF_INET;
		a.sin_addr.s_addr = htonl(INADDR_ANY);
		a.sin_port = htons(peer && *peer ? 0 : port);   // host listens on port, join uses any
		if (bind(fd_, (sockaddr *)&a, sizeof(a)) < 0) return false;

		if (peer && *peer)
		{
			if (!resolve(peer, port, &peer_)) return false;
			have_peer_ = locked_ = true;
		}
		return true;
	}

	// Through a netplay-server (SPEC.md 7, "Server and lobby"): register in a
	// room, learn the other player's addresses, try to reach it directly, and
	// send through the server until (or whenever) that does not work.
	bool open_server(const Config &c, const ServerReg &r)
	{
		fd_ = socket(AF_INET, SOCK_DGRAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
		if (fd_ < 0) return false;
		sockaddr_in a {};
		a.sin_family = AF_INET;
		a.sin_addr.s_addr = htonl(INADDR_ANY);
		if (bind(fd_, (sockaddr *)&a, sizeof(a)) < 0) return false;

		char h[128];
		uint16_t port;
		split_hostport(c.server, c.port, h, sizeof(h), &port);
		if (!resolve(h, port, &srv_)) return false;
		server_ = true;
		direct_wanted_ = c.direct;
		host_ = r.host;
		snprintf(key_, sizeof(key_), "%s", *c.key ? c.key : "-");
		snprintf(room_, sizeof(room_), "%s", r.room);

		// The local address the other player can use on the same LAN: the
		// interface that routes to the server, and this socket's port.
		char local[32] = "0.0.0.0:0";
		sockaddr_in me {};
		socklen_t ml = sizeof(me);
		int t = socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0);
		if (t >= 0)
		{
			sockaddr_in la {};
			socklen_t ll = sizeof(la);
			if (!connect(t, (sockaddr *)&srv_, sizeof(srv_)) && !getsockname(t, (sockaddr *)&la, &ll)
			    && !getsockname(fd_, (sockaddr *)&me, &ml))
			{
				char ip[INET_ADDRSTRLEN];
				inet_ntop(AF_INET, &la.sin_addr, ip, sizeof(ip));
				snprintf(local, sizeof(local), "%s:%u", ip, ntohs(me.sin_port));
			}
			close(t);
		}

		snprintf(name_, sizeof(name_), "%s", c.name);
		if (!*name_) default_name(name_, sizeof(name_));
		ms_ = member_server(c);
		snprintf(local_, sizeof(local_), "%s", local);
		snprintf(core_, sizeof(core_), "%s", r.core);
		snprintf(game_, sizeof(game_), "%s", r.game);
		md5_.clear();
		for (int i = 0; i < 16; i++) { char x[3]; snprintf(x, sizeof(x), "%02x", r.md5[i]); md5_ += x; }
		if (r.two) for (int i = 0; i < 16; i++) { char x[3]; snprintf(x, sizeof(x), "%02x", r.md5b[i]); md5_ += x; }
		build_reg();
		// a server not yet met over TLS: meet it first (a HEAD with no key in
		// it, which keeps its fingerprint), so the first REG does not carry
		// the key in clear (SPEC.md 7, Encryption); tick() waits for it
		t_made_ = now_ms();
		if (reg_h1_) register_now(0);
		else
		{
			auto done = probed_;
			std::string h = ms_.host;
			uint16_t p = ms_.port;
			std::thread([done, h, p] {
				// again while nothing answers (the server may be starting),
				// for PROBE_MAX in all
				uint64_t until = now_ms() + PROBE_MAX;
				std::function<bool()> late = [until] { return now_ms() >= until; };
				do
				{
					if (http_request(h, p, "HEAD", "/", "", nullptr, nullptr, 1 << 16, late) > 0 || http_tls_known(h, p)) break;
					usleep(200000);
				} while (!late());
				*done = true;
			}).detach();
		}
		return true;
	}

	~Udp() override
	{
		leave();
		if (fd_ >= 0) close(fd_);
	}

	// Server mode: registration and hole punching. Called from the thread loop.
	void tick(uint64_t now)
	{
		if (!server_ || left_) return;
		// the member card's ticket (member.cpp): a new one, or none any more (its end)
		if (now - t_card_ >= 1000)
		{
			t_card_ = now;
			// (and h1 once the server is known over TLS: the lobby's requests meet it)
			if (member_cached(ms_) != reg_ticket_ || (!reg_h1_ && http_tls_known(ms_.host, ms_.port))) build_reg();
		}
		// (meeting it over TLS first, above: until the meeting is over, which
		// has PROBE_MAX, at most HOLD_MAX for a lookup that hangs; now may be
		// from before t_made_: the loop takes it before open_server, so no
		// now - t_made_ here)
		bool hold = !reg_h1_ && !*probed_ && now < t_made_ + HOLD_MAX;
		if (!hold && now - t_reg_ >= (registered_ ? 3000u : 1000u))
		{
			if (!reg_h1_ && http_tls_known(ms_.host, ms_.port)) build_reg();
			register_now(now);
		}
		if (!have_cand_ || !direct_wanted_) return;
		if (direct_ok_ && now - t_direct_rx_ > 2000)
		{
			direct_ok_ = false;
			t_punch_start_ = now;
			notice("Netplay: direct connection lost, through the server");
		}
		uint64_t every = direct_ok_ ? 500 : now - t_punch_start_ < 5000 ? 100 : 1000;
		if (now - t_punch_ >= every)
		{
			t_punch_ = now;
			char m[48];
			int n = snprintf(m, sizeof(m), "NPS1 PUNCH\t%s", token_);
			if (direct_ok_) sendto(fd_, m, n, 0, (sockaddr *)&direct_, sizeof(direct_));
			else for (int i = 0; i < ncand_; i++) sendto(fd_, m, n, 0, (sockaddr *)&cand_[i], sizeof(cand_[i]));
		}
	}

	// The session is over: free the place on the server now, not after 15 s.
	void leave()
	{
		if (!server_ || left_) return;
		left_ = true;
		std::string rest = std::string(room_) + "\t" + (host_ ? "host" : "join");
		std::string m = "NPS1 BYE\t" + key_field("NPS1 BYE\t" + rest) + "\t" + rest;
		sendto(fd_, m.data(), m.size(), 0, (sockaddr *)&srv_, sizeof(srv_));
	}

	// A message for the OSD, once per change
	const char *take_notice()
	{
		if (notice_seq_ == notice_shown_) return nullptr;
		notice_shown_ = notice_seq_;
		return notice_;
	}

	const char *peer_name() const { return peer_name_; }
	bool direct() const { return direct_ok_; }
	bool via_server() const { return server_; }
	bool room_switch() const { return switch_; }
	// an ao486 room with nobody else in it for ten seconds
	bool alone(uint64_t now) const { return switch_ && room_count_ == 1 && now - t_alone_ > 10000; }
	const char *room() const { return room_; }

	void send(const uint8_t *buf, size_t len) override
	{
		if (fd_ < 0) return;
		if (server_)
		{
			const sockaddr_in &to = direct_ok_ ? direct_ : srv_;
			sendto(fd_, buf, len, 0, (const sockaddr *)&to, sizeof(to));
			return;
		}
		if (!have_peer_) return;
		sendto(fd_, buf, len, 0, (sockaddr *)&peer_, sizeof(peer_));
	}

	int recv(uint8_t *buf, size_t cap) override
	{
		for (;;)
		{
			sockaddr_in from {};
			socklen_t fl = sizeof(from);
			ssize_t n = recvfrom(fd_, buf, cap, MSG_DONTWAIT, (sockaddr *)&from, &fl);
			if (n < 0) return -1;
			if (server_)
			{
				bool from_srv = same_addr(from, srv_);
				if (n >= 5 && !memcmp(buf, "NPS1 ", 5))
				{
					if (from_srv) server_reply((const char *)buf, (size_t)n);
					else punch_packet((const char *)buf, (size_t)n, from);
					continue;
				}
				if (from_srv) { session_rx_ = true; return (int)n; }            // relayed
				if (direct_ok_ && same_addr(from, direct_)) { t_direct_rx_ = now_ms(); session_rx_ = true; return (int)n; }
				// the other side may see the direct way a moment before we do
				if (direct_wanted_)
				{
					for (int i = 0; i < ncand_; i++) if (same_addr(from, cand_[i])) { session_rx_ = true; return (int)n; }
					if (have_cand_ && direct_.sin_port && same_addr(from, direct_)) { session_rx_ = true; return (int)n; }
				}
				continue;                                                        // anyone else
			}
			if (locked_)
			{
				// ignore everyone but the peer once a session is agreed
				if (!same_addr(from, peer_)) continue;
			}
			else
			{
				peer_ = from;
				have_peer_ = true;
			}
			return (int)n;
		}
	}

	void lock_peer() override { if (have_peer_) locked_ = true; }

private:
	static uint64_t now_ms()
	{
		timespec ts;
		clock_gettime(CLOCK_MONOTONIC, &ts);
		return (uint64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
	}

	void notice(const char *text)
	{
		if (!strcmp(text, notice_)) return;
		snprintf(notice_, sizeof(notice_), "%s", text);
		notice_seq_++;
	}

	// the key field (SPEC.md 7): for a server known over TLS h1, the key's
	// HMAC over the packet without it (the key never goes in clear), else the
	// key itself (an older server)
	std::string key_field(const std::string &msg)
	{
		return http_tls_known(ms_.host, ms_.port) ? http_h1(key_, nonce_, msg) : std::string(key_);
	}

	void build_reg()
	{
		std::string rest = std::string(room_) + "\t" + (host_ ? "host" : "join") + "\t" + name_ + "\t" + local_ + "\t" +
		                   core_ + "\t" + md5_ + "\t" + game_;
		// a member's ticket (member.cpp, SPEC.md 7, Members) as a 10th field:
		// there is one only when the server's hello said members; to a server
		// known over TLS whose hello said t2, only its MAC (the ticket
		// never goes in clear), else the ticket itself (an older server)
		MemberLogin ml;
		reg_ticket_ = member_cached(ms_, &ml);
		reg_h1_ = http_tls_known(ms_.host, ms_.port);
		std::string tf = reg_ticket_.empty() ? "" :
		                 reg_h1_ && ml.t2 ? "t2=" + http_t2(reg_ticket_, nonce_, "NPS1 REG\t" + rest) : "t=" + reg_ticket_;
		if (!tf.empty() && rest.size() + tf.size() + 80 < sizeof(reg_)) rest += "\t" + tf;
		else reg_ticket_.clear();
		std::string m = "NPS1 REG\t" + (reg_h1_ ? http_h1(key_, nonce_, "NPS1 REG\t" + rest) : std::string(key_)) + "\t" + rest;
		snprintf(reg_, sizeof(reg_), "%s", m.c_str());
	}

	void register_now(uint64_t now)
	{
		t_reg_ = now ? now : now_ms();
		sendto(fd_, reg_, strlen(reg_), 0, (sockaddr *)&srv_, sizeof(srv_));
	}

	void server_reply(const char *b, size_t n)
	{
		std::string f[8];
		int k = split_fields(b, n, f, 8);
		char text[96];
		if (k >= 4 && f[0] == "OK")
		{
			// a carded REG's OK says whether the ticket was good: "login" when
			// the server started anew or a day went by; the lobby thread logs
			// in again, and the REG goes without the ticket until then
			t_closed_ = 0;
			if (k >= 5 && f[4] == "login")
			{
				member_forget(reg_ticket_);
				build_reg();
			}
			// a join that asked for "*" learns the room it got (for BYE)
			if (!host_ && f[3].size() == 8 && f[3].find_first_not_of("0123456789abcdef") == std::string::npos
			    && strcmp(room_, f[3].c_str()))
			{
				snprintf(room_, sizeof(room_), "%s", f[3].c_str());
				build_reg();       // keep asking for this room, not "*" (another room with the game)
			}
			// an ao486 room (SPEC.md 15.6): the server is the switch and the other
			// side of the link; no PEER, no hole punching
			if (k >= 3 && f[2] == "switch" && !switch_)
			{
				switch_ = true;
				snprintf(peer_name_, sizeof(peer_name_), "the room");
			}
			if (registered_) return;
			registered_ = true;
			// (again after an ERR during the session: nothing to tell)
			if (host_ && !session_rx_) notice("Netplay: room open on the server");
		}
		else if (k >= 3 && f[0] == "ROOM" && switch_)
		{
			// who is in the ao486 room: "ROOM count names" (names from the server, cleaned)
			int count = atoi(f[1].c_str());
			char names[64];
			size_t j = 0;
			for (size_t i = 0; i < f[2].size() && j + 1 < sizeof(names); i++)
			{
				char c = f[2][i];
				if (c >= 0x20 && c < 0x7f) names[j++] = c;
			}
			names[j] = 0;
			if (count < 1 || count > 8) return;
			if (count == 1 && room_count_ != 1) t_alone_ = now_ms();
			room_count_ = count;
			snprintf(text, sizeof(text), "Netplay: %d in the room: %s", count, names);
			notice(text);
		}
		else if (k >= 2 && f[0] == "ERR" && !f[1].compare(0, 6, "nonce ") && f[1].size() == 22
		         && f[1].find_first_not_of("0123456789abcdef", 6) == std::string::npos)
		{
			// h1's nonce for this address (the first REG, the 5 minutes gone,
			// a server started anew): the REG again with it, at once
			if (strcmp(nonce_, f[1].c_str() + 6))
			{
				snprintf(nonce_, sizeof(nonce_), "%s", f[1].c_str() + 6);
				build_reg();
				register_now(now_ms());
			}
		}
		else if (k >= 2 && f[0] == "ERR")
		{
			registered_ = false;
			// a closed server that does not know this card's ticket (a day
			// gone): the REG goes without it, and the member thread logs in
			// again within seconds; nothing to tell
			if (!f[1].compare(0, 5, "login"))
			{
				member_forget(reg_ticket_);
				build_reg();
			}
			else if (!f[1].compare(0, 12, "members only") && (!t_closed_ || now_ms() - t_closed_ < 10000))
			{
				// a closed server, and the REG went without a ticket: the card may
				// be logging in (at core load, or again after "login"); said only
				// when it lasts (a MiSTer without a card, or one turned away)
				if (!t_closed_) t_closed_ = now_ms();
			}
			else
			{
				snprintf(text, sizeof(text), "Netplay: server: %.70s", f[1].c_str());
				notice(text);
			}
		}
		else if (k >= 5 && f[0] == "PEER" && f[4].size() == 16)
		{
			bool fresh = strcmp(token_, f[4].c_str()) != 0;
			char nm[17];
			clean_name(f[1].c_str(), nm, sizeof(nm));
			// a new pairing once the session has started is someone else's
			if (!fresh || (token_[0] && session_rx_)) return;
			snprintf(token_, sizeof(token_), "%s", f[4].c_str());
			snprintf(peer_name_, sizeof(peer_name_), "%s", *nm ? nm : "player");
			ncand_ = 0;
			if (parse_addr(f[2], &cand_[ncand_]) && unicast(cand_[ncand_])) ncand_++;
			// the local address is the other player's own claim: LAN addresses only
			if (parse_addr(f[3], &cand_[ncand_]) && unicast(cand_[ncand_]) && is_private(cand_[ncand_])
			    && !(ncand_ && same_addr(cand_[0], cand_[ncand_]))) ncand_++;
			have_cand_ = ncand_ > 0;
			direct_ok_ = false;
			t_punch_start_ = now_ms();
			t_punch_ = 0;
			snprintf(text, sizeof(text), host_ ? "Netplay: %s joined" : "Netplay: joining %s", peer_name_);
			notice(text);
		}
	}

	// PUNCH / PUNCHACK from the other player, with the right token. A PUNCH is
	// answered; only a PUNCHACK (our PUNCH got there and the answer got back)
	// makes the address it came from the direct way. That address may differ
	// from what the server saw.
	void punch_packet(const char *b, size_t n, const sockaddr_in &from)
	{
		if (!direct_wanted_ || !have_cand_) return;
		std::string f[3];
		int k = split_fields(b, n, f, 3);
		if (k != 2 || (f[0] != "PUNCH" && f[0] != "PUNCHACK") || f[1] != token_) return;
		if (f[0] == "PUNCH")
		{
			char m[48];
			int l = snprintf(m, sizeof(m), "NPS1 PUNCHACK\t%s", token_);
			sendto(fd_, m, l, 0, (const sockaddr *)&from, sizeof(from));
			if (direct_ok_ && same_addr(from, direct_)) t_direct_rx_ = now_ms();
			return;
		}
		t_direct_rx_ = now_ms();
		if (direct_ok_ && same_addr(from, direct_)) return;
		direct_ = from;
		direct_ok_ = true;
		char text[96];
		snprintf(text, sizeof(text), "Netplay: direct connection to %s", peer_name_);
		notice(text);
	}

	int fd_ = -1;
	sockaddr_in peer_ {};                 // direct-IP mode
	bool have_peer_ = false, locked_ = false;

	bool server_ = false, host_ = false, registered_ = false, left_ = false;
	sockaddr_in srv_ {};
	uint64_t t_reg_ = 0;
	char reg_[600] = {}, key_[64] = {}, room_[17] = {};
	MemberServer ms_;      // the member card's server (member.cpp)
	std::string reg_ticket_;   // the ticket in reg_ ("" none)
	uint64_t t_card_ = 0;
	char name_[17] = {}, local_[32] = {}, core_[16] = {}, game_[200] = {};
	std::string md5_;
	bool session_rx_ = false;              // a session packet arrived: the pairing is settled
	bool reg_h1_ = false;                  // the REG carries h1 (the server is known over TLS)
	char nonce_[17] = "0000000000000000";  // h1's nonce, from the server ("ERR nonce"; zeros: none yet)
	static const uint64_t PROBE_MAX = 10000;   // the TLS meeting before the first REG, all its tries
	static const uint64_t HOLD_MAX = 15000;    // the first REG waits for it at most (a server only UDP reaches)
	std::shared_ptr<std::atomic<bool>> probed_ = std::make_shared<std::atomic<bool>>(false);   // the meeting over TLS is over
	uint64_t t_made_ = 0;
	uint64_t t_closed_ = 0;                // the first "ERR members only" since the last OK (0: none)

	bool direct_wanted_ = true, have_cand_ = false, direct_ok_ = false;
	sockaddr_in cand_[2] {}, direct_ {};
	int ncand_ = 0;
	char token_[17] = {}, peer_name_[17] = {};
	bool switch_ = false;                  // an ao486 room: the server is the switch
	int room_count_ = 0;                   // members of the ao486 room (its last ROOM)
	uint64_t t_alone_ = 0;
	uint64_t t_punch_ = 0, t_punch_start_ = 0, t_direct_rx_ = 0;

	char notice_[96] = {};
	uint32_t notice_seq_ = 0, notice_shown_ = 0;
};

// ---------------------------------------------------------------------------
// Recordings (.npr): "NPR2", rom md5[16], u8 delay, u32 frames, joy[frames], u32 crcs, crc[crcs]   (NES)
//                   "NPR3", rom md5[16], u8 delay, u8 system, [rom2 md5[16], u32 rtc_time], u32 frames, u16 joy[frames], u32 crcs, crc[crcs]
//                   (SNES; Game Boy 2P with the bracketed fields; arcade with u64 dip in their place)

static bool save_recording(const char *path, const Recording &r, const uint8_t *md5, const uint8_t *md5b)
{
	// the folder may not exist yet (first recording)
	std::string dir = path;
	size_t slash = dir.rfind('/');
	if (slash != std::string::npos && slash > 0) { dir.resize(slash); mkdir(dir.c_str(), 0777); }

	FILE *f = fopen(path, "wb");
	if (!f) return false;
	uint32_t n = (uint32_t)r.joy.size(), m = (uint32_t)r.crc.size();
	bool wide = r.system != SYS_NES;
	uint8_t sys = r.system;
	std::vector<uint8_t> narrow;
	if (!wide) for (uint16_t j : r.joy) narrow.push_back((uint8_t)j);
	bool ok = fwrite(wide ? "NPR3" : "NPR2", 4, 1, f) == 1 && fwrite(md5, 16, 1, f) == 1
	       && fwrite(&r.delay, 1, 1, f) == 1 && (!wide || fwrite(&sys, 1, 1, f) == 1)
	       && (r.system != SYS_GB2P || (fwrite(md5b, 16, 1, f) == 1 && fwrite(&r.rtc_time, 4, 1, f) == 1))
	       && (r.system != SYS_ARCADE || fwrite(&r.dip, 8, 1, f) == 1)
	       && fwrite(&n, 4, 1, f) == 1
	       && (!n || (wide ? fwrite(r.joy.data(), 2 * n, 1, f) : fwrite(narrow.data(), n, 1, f)) == 1)
	       && fwrite(&m, 4, 1, f) == 1 && (!m || fwrite(r.crc.data(), 4 * m, 1, f) == 1);
	fclose(f);
	return ok;
}

// Neo Geo diagnostics (neogeo_netplay.sv, DBG): per frame of the first 128,
// the Z80's writes, the machine's clocks, waits, and the CRC, to compare two
// runs of the same session (netplay/neogeo-dbg-<mode>.txt, the last one per mode)
constexpr uint32_t NEO_DBG = 0x2800, NEO_TRACE = 0x3000;
static void neo_dbg_dump(const Mailbox &mb, Mode mode, uint32_t frames)
{
	static const char *names[] = { "off", "host", "join", "record", "replay" };
	char rel[64];
	snprintf(rel, sizeof(rel), "netplay/neogeo-dbg-%s.txt", names[mode < 5 ? mode : 0]);
	FILE *f = fopen(getFullPath(rel), "w");
	if (!f) return;
	fprintf(f, "# frame zcrc ticks zwait late nz80 n68 crc (frames run: %u)\n", frames);
	for (uint32_t k = 0; k < 128 && k + 1 < frames; k++)
	{
		uint64_t w0 = mb.rd(NEO_DBG + 16 * k), w1 = mb.rd(NEO_DBG + 16 * k + 8), c = mb.rd(MB_CRC + 8 * (k & 255));
		fprintf(f, "%3u %08x %u %u %u %u %u %04x%04x\n", k, (unsigned)(w0 >> 32), (unsigned)w0, (unsigned)(w1 >> 48),
		        (unsigned)(w1 >> 32) & 0xFFFF, (unsigned)(w1 >> 16) & 0xFFFF, (unsigned)w1 & 0xFFFF,
		        (unsigned)(c >> 32) & 0xFFFF, (unsigned)c & 0xFFFF);
	}
	// the trace: the first 512 events of the session (kind 1 Z80 port write,
	// 2 port read, 3 interrupt acknowledge, 4 NMI, 5 YM2610 IRQ line, 6 sound command)
	fprintf(f, "# trace: index clock kind data address\n");
	for (uint32_t i = 0; i < 512; i++)
	{
		uint64_t t = mb.rd(NEO_TRACE + 8 * i);
		if (!t) break;
		fprintf(f, "T %3u %10u %u %02x %04x\n", i, (unsigned)(t >> 32), (unsigned)(t >> 28) & 15, (unsigned)(t >> 16) & 255, (unsigned)t & 0xFFFF);
	}
	fclose(f);
}

static bool load_recording(const char *path, Recording *r, uint8_t *md5, uint8_t *md5b)
{
	FILE *f = fopen(path, "rb");
	if (!f) return false;
	char magic[4];
	uint32_t n = 0, m = 0;
	uint8_t sys = SYS_NES;
	bool ok = fread(magic, 4, 1, f) == 1 && (!memcmp(magic, "NPR2", 4) || !memcmp(magic, "NPR3", 4));
	bool wide = ok && magic[3] == '3';
	ok = ok && fread(md5, 16, 1, f) == 1
	       && fread(&r->delay, 1, 1, f) == 1 && r->delay >= 2 && r->delay <= 15
	       && (!wide || (fread(&sys, 1, 1, f) == 1 && (sys == SYS_SNES || sys == SYS_GB2P || sys == SYS_ARCADE || sys == SYS_NEOGEO)))
	       && (sys != SYS_GB2P || (fread(md5b, 16, 1, f) == 1 && fread(&r->rtc_time, 4, 1, f) == 1))
	       && (sys != SYS_ARCADE || fread(&r->dip, 8, 1, f) == 1)
	       && fread(&n, 4, 1, f) == 1 && n < 10000000;
	if (sys != SYS_GB2P) memcpy(md5b, md5, 16);
	r->system = (System)sys;
	if (ok && wide) { r->joy.resize(n); ok = !n || fread(r->joy.data(), 2 * n, 1, f) == 1; }
	else if (ok)
	{
		std::vector<uint8_t> narrow(n);
		ok = !n || fread(narrow.data(), n, 1, f) == 1;
		r->joy.assign(narrow.begin(), narrow.end());
	}
	if (ok) ok = fread(&m, 4, 1, f) == 1 && m < 10000000;
	if (ok) { r->crc.resize(m); ok = !m || fread(r->crc.data(), 4 * m, 1, f) == 1; }
	fclose(f);
	return ok;
}

// ---------------------------------------------------------------------------
// Shared state between the main thread and the netplay thread

// Lobby state shared by the HTTP helpers below and the lobby thread

static std::atomic<bool>  dl_quit { false };
static std::string        games_root;         // the core's games folder (full path)
static std::string        core_name;          // set at core load (main thread)
static std::string        srv_core;           // the core in the server's protocol: NES, SNES, GB2P
static std::string        index_path;         // netplay/index-<core>.txt (full path)

static Config            cfg;
static pthread_t         thread;
static bool              thread_running = false;
static bool              core_armed = false; // a netplay core is loaded; the thread starts with the first netplay ROM
static System            core_sys = SYS_NES; // which one (set at core load)
static std::atomic<bool> quit { false };

// The core's game files
static bool is_game_ext(const char *ext)
{
	if (core_sys == SYS_SNES) return !strcasecmp(ext, ".sfc") || !strcasecmp(ext, ".smc");
	if (core_sys == SYS_GB2P) return !strcasecmp(ext, ".gb") || !strcasecmp(ext, ".gbc");
	return !strcasecmp(ext, ".nes");
}

// Largest game file: own copies (index) and server games
static unsigned long max_game_size(bool download)
{
	switch (core_sys)
	{
	case SYS_SNES: return download ? (8u << 20) : (16u << 20);
	case SYS_GB2P: return 8u << 20;
	default:       return 4u << 20;
	}
}

static std::mutex        info_mtx;          // guards the fields below
static LocalInfo         rom_info;
static std::string       rom_path;
static unsigned char     rom_index = 0;
static std::string       rom2_path;          // Game Boy 2P: gb2's game (= rom_path for one game)
static unsigned char     rom2_index = 0;
static char              rom_opensave = 0;
static uint32_t          rom_seq = 0;        // bumps on every user ROM load
static Mode              rom_mode = M_OFF;   // session mode for that ROM (OSD, else netplay.ini)
static std::string       rom_room;           // server join: the room's id, or "*" (same game)
static std::string       rom_rec;            // full path of this ROM's recording file
// the join takes the host's settings: the thread asks
// (the host's packed settings, for the load seq of the session refused), the
// main thread sets them (take_poll); took_seq: the session started that way
static bool              take_want = false;
static uint32_t          take_value = 0, take_for = 0, took_seq = 0;
static uint32_t          take_no = 0;        // the load seq whose session the main thread did not start again
static void read_settings(LocalInfo &li);   // the OSD's settings (main thread)

static std::atomic<bool> reload_req { false };
static std::atomic<bool> reload_done { false };
static std::atomic<uint32_t> reload_rtc { 0 };  // Game Boy 2P: the cart RTC's time for the reload
static std::atomic<uint64_t> reload_dip { 0 };  // arcade: the session's DIP switches (the host's)
// arcade: the load seq of the session whose DIP switches the core should have
// (from its reload request until it is over), 0 for none; while the applied
// ones belong to another, the player's own come back (SPEC.md 12.4)
static std::atomic<uint32_t> dip_live { 0 };
static bool              own_reload = false; // main thread only

// Neo Geo (SPEC.md 14.2): a session starts on a machine that has not run since
// the FPGA was loaded, armed before the ROM set loads.
static std::atomic<bool> neo_prearm { false };   // main -> thread: keep CTRL enabled (session 0) with a heartbeat
static std::atomic<bool> neo_armed { false };    // thread -> main: the core holds the machine (ARMED)
static Mode              ao486_mode = M_OFF;     // main thread: the room's mode as last told to the thread
static Mode              ao486_choice = M_OFF;   // main thread: Netplay Host/Join/Off as chosen in the OSD (debounced)
static bool              neo_ran = false;        // main thread: a ROM set was loaded since this core was (the machine has run)
static std::string       neo_pending;            // main thread: a ROM set to load once the core is up again

static std::mutex        msg_mtx;
static std::deque<std::string> msg_queue;    // shown one after the other, each for a while
static std::deque<std::string> log_queue;    // only for netplay.log (diagnostics), same mutex

static uint64_t now_ms()
{
	timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (uint64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

static uint64_t mono_us()
{
	timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (uint64_t)ts.tv_sec * 1000000 + ts.tv_nsec / 1000;
}

// A line for netplay.log only (any thread; the main thread writes the file)
static void log_line(const char *m)
{
	std::lock_guard<std::mutex> g(msg_mtx);
	if (log_queue.size() < 64) log_queue.push_back(m);
}

static void post_message(const char *m)
{
	std::lock_guard<std::mutex> g(msg_mtx);
	if (!msg_queue.empty() && msg_queue.back() == m) return;
	if (msg_queue.size() >= 6) msg_queue.pop_front();
	msg_queue.push_back(m);
}

static void lobby_host(const std::string &room);
static void lobby_unpin(uint32_t seq);

static uint32_t random32()
{
	uint32_t v = 0;
	int fd = open("/dev/urandom", O_RDONLY | O_CLOEXEC);
	if (fd < 0 || read(fd, &v, sizeof(v)) != (ssize_t)sizeof(v)) v = (uint32_t)(now_ms() * 2654435761u) ^ (uint32_t)getpid();
	if (fd >= 0) close(fd);
	return v;
}

// 8 random hex digits: a room id
static void random_id(char *out, size_t cap)
{
	snprintf(out, cap, "%08x", random32());
}

// The game's name for the lobby: the file name without folder and extension.
// Game Boy 2P keeps the extension: it picks GBC or DMG mode, so a join's room
// files must have the host's (SPEC.md 11.5).
static void game_name(const std::string &path, char *out, size_t cap)
{
	size_t s = path.rfind('/');
	std::string n = path.substr(s == std::string::npos ? 0 : s + 1);
	size_t d = n.rfind('.');
	if (d != std::string::npos && d && core_sys != SYS_GB2P) n.resize(d);
	size_t k = 0;
	for (unsigned char c : n)
		if (c >= 0x20 && c < 0x7F && k + 1 < cap) out[k++] = (char)c;
	out[k] = 0;
}

static void *netplay_thread(void *)
{
	volatile uint8_t *mem = (volatile uint8_t *)shmem_map(mailbox_phys(core_sys), MB_SIZE);
	if (!mem) { post_message("Netplay: cannot map DDR3 mailbox"); return nullptr; }
	Mailbox mb { mem };

	Session  *s = nullptr;
	Udp      *udp = nullptr;
	Recording rec;
	uint8_t   md5[16] = {}, md5b[16] = {};
	char      rec_path[512] = "";   // this session's recording file
	Mode      mode = M_OFF;         // this session's mode
	uint32_t  seen_rom = 0, seen_msg = 0;
	bool      saved = false, left = false;
	bool      take_asked = false;   // this session asked the main thread to take the host's settings
	bool      dbg_dumped = true;    // Neo Geo: this session's diagnostics are in their file

	while (!quit)
	{
		uint64_t now = now_ms();

		// A ROM loaded from the OSD starts a fresh session.
		uint32_t seq;
		{
			std::lock_guard<std::mutex> g(info_mtx);
			seq = rom_seq;
		}
		if (seq != seen_rom)
		{
			seen_rom = seq;
			dip_live = 0;                    // the old session (if any) is over
			if (s)
			{
				s->stop(now, "Netplay: new ROM");
				if (mode == M_RECORD && !saved && !rec.joy.empty())
					post_message(save_recording(rec_path, rec, md5, md5b) ? "Netplay: recording saved" : "Netplay: cannot save recording");
				delete s;
				s = nullptr;
			}
			// the main thread took the host's settings (take_poll): the same
			// socket, so the same place in the room and the host's direct path
			bool retake;
			{
				std::lock_guard<std::mutex> g(info_mtx);
				retake = udp && took_seq == seq;
			}
			if (!retake)
			{
				delete udp; udp = nullptr;  // leaves the server's room
				lobby_host("");
			}
			rec = Recording();
			rec.system = core_sys;
			saved = false;
			left = false;
			take_asked = false;
			reload_req = false;
			reload_done = false;

			LocalInfo li;
			std::string room, path, path2;
			{
				std::lock_guard<std::mutex> g(info_mtx);
				li = rom_info;
				mode = rom_mode;
				room = rom_room;
				path = rom_path;
				path2 = rom2_path;
				snprintf(rec_path, sizeof(rec_path), "%s", rom_rec.c_str());
			}
			memcpy(md5, li.rom_md5, 16);
			memcpy(md5b, li.rom2_md5, 16);

			bool ok = mode != M_OFF;      // OSD "Off": no session for this ROM
			if (retake)
				;                         // the join again, on the socket it had
			else if (mode == M_JOIN && !cfg.peer[0] && !cfg.server[0])
			{
				post_message("Netplay: Join needs peer= or server= in netplay.ini");
				ok = false;
			}
			else if ((mode == M_HOST || mode == M_JOIN) && cfg.server[0])
			{
				ServerReg r {};
				r.host = mode == M_HOST;
				if (r.host) random_id(r.room, sizeof(r.room));
				else snprintf(r.room, sizeof(r.room), "%s", room.empty() ? "*" : room.c_str());
				snprintf(r.core, sizeof(r.core), "%s", srv_core.c_str());
				memcpy(r.md5, li.rom_md5, 16);
				// two games (Game Boy 2P): md5 = rom_md5 + rom2_md5
				r.two = core_sys == SYS_GB2P && memcmp(li.rom_md5, li.rom2_md5, 16);
				memcpy(r.md5b, li.rom2_md5, 16);
				game_name(path, r.game, sizeof(r.game));
				if (r.two)
				{
					// "<game 1> + <game 2>" (SPEC.md 11.5)
					char g2[81];
					game_name(path2, g2, sizeof(g2));
					std::string both = std::string(r.game).substr(0, 80) + " + " + g2;
					snprintf(r.game, sizeof(r.game), "%s", both.c_str());
				}
				lobby_host(r.host ? r.room : "");
				udp = new Udp();
				if (!udp->open_server(cfg, r))
				{
					post_message("Netplay: cannot reach server (check server=)");
					ok = false;
				}
			}
			else if (mode == M_HOST || mode == M_JOIN)
			{
				udp = new Udp();
				if (!udp->open_socket(cfg.port, mode == M_JOIN ? cfg.peer : nullptr))
				{
					post_message(mode == M_JOIN ? "Netplay: cannot reach peer (check peer=)" : "Netplay: cannot open port");
					ok = false;
				}
			}
			else if (mode == M_REPLAY)
			{
				uint8_t rmd5[16], rmd5b[16];
				if (!load_recording(rec_path, &rec, rmd5, rmd5b) || rec.system != core_sys) { post_message("Netplay: cannot read recording"); ok = false; }
				else if (memcmp(rmd5, li.rom_md5, 16) || (core_sys == SYS_GB2P && memcmp(rmd5b, li.rom2_md5, 16)))
				{
					post_message("Netplay: recording is for another ROM");
					ok = false;
				}
			}

			if (ok)
			{
				uint8_t seed = (uint8_t)((now ^ (now >> 8) ^ getpid()) | 1);
				s = new Session(mode, cfg.delay, mb, udp, &rec, seed);
				s->set_local(li);
				if (core_sys == SYS_NEOGEO) for (uint32_t o = NEO_DBG; o < NEO_TRACE + 0x1000; o += 8) mb.wr(o, 0);
				dbg_dumped = false;
			}
			neo_prearm = false;              // the session's CTRL from now on (none: the machine goes)
		}

		// Neo Geo: armed before the ROM set loads; the session takes over CTRL
		// once it exists (SPEC.md 14.2)
		if (core_sys == SYS_NEOGEO && !s)
		{
			static uint16_t hb = 0;
			static bool on = false;
			static uint64_t since = 0;
			if (neo_prearm && !on) since = now;
			// a load that never finished (no ROM set): the machine must not wait forever
			if (neo_prearm && now - since > 120000) { neo_prearm = false; post_message("Netplay: no game loaded"); }
			if (neo_prearm)
			{
				mb.wr(MB_CTRL, ctrl_word(true, false, 0, false, ++hb));
				neo_armed = decode_status(mb.rd(MB_STATUS)).state == FS_ARMED;
				on = true;
			}
			else if (on)
			{
				mb.wr(MB_CTRL, ctrl_word(false, false, 0));
				neo_armed = false;
				on = false;
			}
		}

		if (udp) udp->tick(now);
		if (s)
		{
			s->step(now);
			if (s->reload_requested() && !reload_req && !reload_done)
			{
				reload_rtc = s->rtc_time();       // before the request: the main thread reads it then
				reload_dip = s->dip();
				dip_live = seen_rom;
				reload_req = true;
			}
			if (reload_done.exchange(false)) s->reload_done(now);
			if (udp)
				if (const char *n = udp->take_notice()) post_message(n);
			if (s->msg_seq() != seen_msg)
			{
				seen_msg = s->msg_seq();
				char text[96];
				if (udp && udp->via_server() && !strncmp(s->message(), "Netplay: playing", 16))
					snprintf(text, sizeof(text), "Netplay: playing with %s (delay %u, %s)", udp->peer_name(),
					         s->delay(), udp->direct() ? "direct" : "through the server");
				else snprintf(text, sizeof(text), "%s", s->message());
				post_message(text);
			}
			// refused for settings the OSD can take: the main thread takes the
			// host's and starts this game's session again (take_poll)
			uint32_t hs;
			if (s->phase() == PH_DONE && !take_asked && s->host_settings(&hs))
			{
				take_asked = true;
				std::lock_guard<std::mutex> g(info_mtx);
				take_want = true;
				take_value = hs;
				take_for = seen_rom;
			}
			// Over: free the room on the server, and let the lobby drop our room file
			// (not while the main thread takes the host's settings: the same
			// socket goes on, unless it did not start the session again).
			bool declined = false;
			if (take_asked && !left)
			{
				std::lock_guard<std::mutex> g(info_mtx);
				declined = take_no == seen_rom;
			}
			if (s->phase() == PH_DONE) dip_live = 0;
			if (udp && s->phase() == PH_DONE && !left && (!take_asked || declined))
			{
				left = true;
				udp->leave();
				lobby_host("");
				lobby_unpin(seen_rom);
			}

			// Neo Geo: the core's diagnostics of the first frames (once frame 130
			// is past, or the session ended in them)
			if (core_sys == SYS_NEOGEO && !dbg_dumped && s->frames() > 0 && (s->frames() >= 130 || s->phase() == PH_DONE))
			{
				dbg_dumped = true;
				neo_dbg_dump(mb, mode, s->frames());
			}

			// Only a recording that has frames: a session refused at the start
			// would overwrite the last good file, and hide the reason on the OSD.
			if (mode == M_RECORD && s->phase() == PH_DONE && !saved)
			{
				saved = true;
				if (!rec.joy.empty())
					post_message(save_recording(rec_path, rec, md5, md5b) ? "Netplay: recording saved" : "Netplay: cannot save recording");
			}
		}

		usleep(1000);
	}

	if (s)
	{
		s->stop(now_ms(), "Netplay: stopped");
		if (mode == M_RECORD && !saved && !rec.joy.empty()) save_recording(rec_path, rec, md5, md5b);
		delete s;
	}
	delete udp;
	mb.wr(MB_CTRL, 0);
	dip_live = 0;
	shmem_unmap((void *)mem, MB_SIZE);
	return nullptr;
}

// ---------------------------------------------------------------------------
// GBA Wireless Adapter (SPEC.md 13): not lockstep. The adapter (rfu.cpp)
// answers the core's commands through the mailbox all the time; a game loaded
// with Netplay Host or Join pairs this MiSTer with another one (server room or
// peer=, as the other cores) and the adapters' packets go over RfuLink.

constexpr uint32_t RFU_MB_PHYS = 0x3C000000;   // gba_rfu.sv MB_BASE (ddram window 0x30000000)
constexpr uint32_t RFU_MB_MAP  = 0x1000;

// /tmp/rfu_trace.txt (RAM): every adapter command, event and packet with its
// time, for finding out what a game does when it drops the link. 4 MB, then
// the old half goes to rfu_trace.1.txt.
static FILE *rfu_trace_f = nullptr;
static uint64_t rfu_trace_flushed = 0;

static void rfu_trace_open()
{
	if (rfu_trace_f) fclose(rfu_trace_f);
	rfu_trace_f = fopen("/tmp/rfu_trace.txt", "w");
}

// How long the GBA may have waited for an answer: a command can arrive just
// after the previous look at the mailbox, so the time from that look to the
// answer written is the worst case. Homebrew (gba-link-connection) gives up
// after 15 scanlines (~1.1 ms); a real adapter answers in ~40 us.
struct RfuLatency
{
	static const int NB = 8;
	uint32_t n = 0, over = 0, max_us = 0, max_cmd = 0, proc_max_us = 0;
	uint32_t bucket[NB] = {};
	void add(uint32_t us, uint32_t proc_us, uint8_t cmd)
	{
		static const uint32_t lim[NB - 1] = { 100, 200, 500, 1000, 1500, 3000, 10000 };
		int b = 0;
		while (b < NB - 1 && us >= lim[b]) b++;
		bucket[b]++;
		n++;
		if (us > 1100) over++;
		if (us > max_us) { max_us = us; max_cmd = cmd; }
		if (proc_us > proc_max_us) proc_max_us = proc_us;
	}
};

static void rfu_trace(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
static void rfu_trace(const char *fmt, ...)
{
	if (!rfu_trace_f) rfu_trace_open();
	if (!rfu_trace_f) return;
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	fprintf(rfu_trace_f, "%6ld.%03ld ", (long)ts.tv_sec, ts.tv_nsec / 1000000);
	va_list ap;
	va_start(ap, fmt);
	vfprintf(rfu_trace_f, fmt, ap);
	va_end(ap);
	fputc('\n', rfu_trace_f);
	if (ftell(rfu_trace_f) > 4 * 1024 * 1024)
	{
		fclose(rfu_trace_f);
		rfu_trace_f = nullptr;
		rename("/tmp/rfu_trace.txt", "/tmp/rfu_trace.1.txt");
	}
}

static void rfu_trace_words(char kind, uint8_t cmd, const uint32_t *in, int len, const uint32_t *out, int n)
{
	char line[600];
	int p = 0;
	if (kind == 'C') p += snprintf(line + p, sizeof(line) - p, "cmd %02x", cmd);
	else if (kind == 'E') p += snprintf(line + p, sizeof(line) - p, "evt");
	else p += snprintf(line + p, sizeof(line) - p, "reset");
	for (int i = 0; i < len && i < 24 && p < 280; i++) p += snprintf(line + p, sizeof(line) - p, " %08x", in[i]);
	if (kind == 'C') p += snprintf(line + p, sizeof(line) - p, " ->%s%d", n < 0 ? " err " : " ", n < 0 ? -n : n);
	for (int i = 0; out && i < n && i < 24 && p < (int)sizeof(line) - 12; i++) p += snprintf(line + p, sizeof(line) - p, " %08x", out[i]);
	rfu_trace("%s", line);
}

static void rfu_trace_pkt(const char *dir, const uint8_t *b, size_t n)
{
	// RFU1 header: type and h (big endian), then the first payload bytes
	if (n < 12) { rfu_trace("%s short %u", dir, (unsigned)n); return; }
	uint32_t t = (uint32_t)b[4] << 24 | (uint32_t)b[5] << 16 | (uint32_t)b[6] << 8 | b[7];
	uint32_t h = (uint32_t)b[8] << 24 | (uint32_t)b[9] << 16 | (uint32_t)b[10] << 8 | b[11];
	char hex[50];
	int p = 0;
	for (size_t i = 12; i < n && i < 28; i++) p += snprintf(hex + p, sizeof(hex) - p, "%02x", b[i]);
	hex[p] = 0;
	rfu_trace("%s type %u h %08x len %u %s", dir, t, h, (unsigned)n, hex);
}

static void *gba_wireless_thread(void *)
{
	volatile uint64_t *mem = (volatile uint64_t *)shmem_map(RFU_MB_PHYS, RFU_MB_MAP);
	if (!mem) { post_message("Netplay: cannot map DDR3 mailbox"); return nullptr; }
	RfuMailbox mbx(mem);
	mbx.trace = rfu_trace_words;
	rfu_trace_open();

	Udp *udp = nullptr;
	RfuLink *link = nullptr;
	Rfu rfu([&link](int, const uint8_t *b, size_t n) { rfu_trace_pkt(link ? "tx" : "tx-nolink", b, n); if (link) link->send(b, n); },
	        (uint32_t)(now_ms() ^ ((uint64_t)getpid() << 16)));
	uint32_t seen_rom = 0;
	Mode pair_mode = M_OFF;      // what udp was opened for
	std::string pair_room;
	bool linked = false;
	const char *told = nullptr;
	uint64_t next_frame_us = now_ms() * 1000;
	uint64_t last_busy = 0, last_stats = 0;
	bool lost_told = false;
	uint32_t restarts = 0;
	Rfu::State traced_state = Rfu::IDLE;
	RfuLatency lat;
	uint64_t last_look_us = 0, last_lat_log = 0;

	while (!quit)
	{
		uint64_t now = now_ms();

		// a game loaded: pair as the OSD (or netplay.ini) says
		uint32_t seq;
		{
			std::lock_guard<std::mutex> g(info_mtx);
			seq = rom_seq;
		}
		if (seq != seen_rom)
		{
			seen_rom = seq;
			LocalInfo li;
			Mode mode;
			std::string room, path;
			{
				std::lock_guard<std::mutex> g(info_mtx);
				li = rom_info;
				mode = rom_mode;
				room = rom_room;
				path = rom_path;
			}
			linked = false;
			lost_told = false;
			told = nullptr;
			// The same mode and room as before (the game loaded again): keep the
			// place on the server and the way to the other player; only the link
			// starts over, with a new session id, which the other side follows.
			// A new room here would leave a join that already got this one
			// asking for a room that is gone.
			if (udp && link && mode == pair_mode && room == pair_room)
			{
				delete link;
				link = new RfuLink(udp, mode == M_HOST, random32());
				restarts = 0;
				continue;   // the next round of the loop serves the mailbox
			}
			delete link; link = nullptr;
			if (udp) udp->leave();
			delete udp; udp = nullptr;
			lobby_host("");
			pair_mode = mode;
			pair_room = room;
			bool ok = mode == M_HOST || mode == M_JOIN;
			if (mode == M_JOIN && !cfg.peer[0] && !cfg.server[0])
			{
				post_message("Netplay: Join needs peer= or server= in netplay.ini");
				ok = false;
			}
			else if (ok && cfg.server[0])
			{
				ServerReg r {};
				r.host = mode == M_HOST;
				if (r.host) random_id(r.room, sizeof(r.room));
				else snprintf(r.room, sizeof(r.room), "%s", room.empty() ? "*" : room.c_str());
				snprintf(r.core, sizeof(r.core), "%s", srv_core.c_str());
				memcpy(r.md5, li.rom_md5, 16);
				memcpy(r.md5b, li.rom_md5, 16);
				game_name(path, r.game, sizeof(r.game));
				lobby_host(r.host ? r.room : "");
				udp = new Udp();
				if (!udp->open_server(cfg, r))
				{
					post_message("Netplay: cannot reach server (check server=)");
					ok = false;
				}
			}
			else if (ok)
			{
				udp = new Udp();
				if (!udp->open_socket(cfg.port, mode == M_JOIN ? cfg.peer : nullptr))
				{
					post_message(mode == M_JOIN ? "Netplay: cannot reach peer (check peer=)" : "Netplay: cannot open port");
					ok = false;
				}
			}
			if (ok)
			{
				link = new RfuLink(udp, mode == M_HOST, random32());
				restarts = 0;
				post_message(mode == M_HOST ? "Netplay: waiting for player 2 (wireless adapter)" : "Netplay: connecting (wireless adapter)");
			}
			else
			{
				delete udp;
				udp = nullptr;
			}
		}

		if (udp)
		{
			udp->tick(now);
			if (const char *n = udp->take_notice()) post_message(n);
		}
		if (link)
		{
			link->tick(now, [&rfu](const uint8_t *b, size_t n) { rfu_trace_pkt("rx", b, n); rfu.receive(0, b, n); });
			if (link->connected() && !linked && !lost_told)
			{
				linked = true;
				char text[96];
				if (udp->via_server())
					snprintf(text, sizeof(text), "Netplay: wireless adapter linked with %s (%s)", udp->peer_name(),
					         udp->direct() ? "direct" : "through the server");
				else snprintf(text, sizeof(text), "Netplay: wireless adapter linked");
				post_message(text);
			}
			if (link->restarts() != restarts)
			{
				restarts = link->restarts();
				post_message("Netplay: the other player loaded the game again");
			}
			if (link->refusal() && link->refusal() != told)
			{
				told = link->refusal();
				post_message(told);
			}
			if (linked && link->lost(now))
			{
				linked = false;
				lost_told = true;
				post_message("Netplay: connection lost");
			}
			if (lost_told && !link->lost(now)) lost_told = false;   // packets again: say "linked" once more
			// diagnostics in netplay.log every 10 s (packets each way, the path)
			if (now - last_stats >= 10000)
			{
				last_stats = now;
				char text[160];
				snprintf(text, sizeof(text), "wireless: rtt %u ms, sent %u received %u resent %u unacked %u foreign %u %s%s",
				         link->rtt_ms(), link->sent(), link->received(), link->resent(), (unsigned)link->unacked(), link->foreign(),
				         udp->via_server() ? (udp->direct() ? "direct" : "via server") : "peer=",
				         link->connected() ? "" : " (not linked)");
				log_line(text);
			}
		}

		// the adapter's own clock: timeouts and broadcasts count GBA frames
		uint64_t now_us = now * 1000;
		for (int i = 0; i < 4 && now_us >= next_frame_us; i++)
		{
			rfu.frame();
			next_frame_us += 16743;
		}
		if (now_us >= next_frame_us) next_frame_us = now_us;   // after a stall: no burst

		// the game waits for every answer: poll often while it talks to the
		// adapter (commands come in bursts), else once a millisecond (CPU)
		uint32_t cmds_before = mbx.commands();
		uint64_t t0 = mono_us();
		if (mbx.poll((uint32_t)now, rfu)) last_busy = now;
		uint64_t t1 = mono_us();
		if (mbx.commands() != cmds_before && last_look_us)
		{
			uint32_t us = (uint32_t)(t1 - last_look_us);
			lat.add(us, (uint32_t)(t1 - t0), mbx.last_cmd());
			if (us > 1100) rfu_trace("slow %02x %u us", mbx.last_cmd(), us);
		}
		last_look_us = t0;
		if (lat.n && now - last_lat_log >= 10000)
		{
			last_lat_log = now;
			char text[200];
			snprintf(text, sizeof(text),
			         "wireless latency: %u cmds, max %u us (cmd %02x), over 1.1 ms %u, work max %u us, "
			         "<0.1 %u <0.2 %u <0.5 %u <1 %u <1.5 %u <3 %u <10 %u more %u",
			         lat.n, lat.max_us, lat.max_cmd, lat.over, lat.proc_max_us, lat.bucket[0], lat.bucket[1],
			         lat.bucket[2], lat.bucket[3], lat.bucket[4], lat.bucket[5], lat.bucket[6], lat.bucket[7]);
			log_line(text);
			lat = RfuLatency();
		}
		if (rfu.state() != traced_state)
		{
			static const char *names[] = { "idle", "host", "connecting", "client" };
			traced_state = rfu.state();
			rfu_trace("state %s", names[traced_state & 3]);
		}
		if (now - rfu_trace_flushed >= 1000 && rfu_trace_f)
		{
			rfu_trace_flushed = now;
			fflush(rfu_trace_f);
		}
		usleep(now - last_busy < 50 ? 100 : 1000);
	}

	delete link;
	if (udp) udp->leave();
	delete udp;
	shmem_unmap((void *)mem, RFU_MB_MAP);
	return nullptr;
}

// ---------------------------------------------------------------------------
// ao486's network card in a room (SPEC.md 15.4): two MiSTers pair as the other
// cores do (OSD Netplay Host or Join, peer= or the server's AO486 room, hole
// punching, relay) and the card's Ethernet frames cross the pair. No lockstep
// and no game: the room is a LAN. The window is the main thread's (ne2000.cpp);
// the frames reach this thread through ne2000_room_take/give. A change of the
// mode (the OSD or Network Off/On) comes as a new rom_seq.

static void *lan_thread(void *)
{
	Udp *udp = nullptr;
	EthLink *link = nullptr;
	uint32_t seen = 0, restarts = 0;
	Mode mode = M_OFF;
	bool linked = false, lost_told = false, repair = false;
	const char *told = nullptr;
	uint64_t last_stats = 0;
	char host_room[9] = {};      // the host keeps its room while the core runs (ao486 rooms hold up to 8, SPEC.md 15.6)

	while (!quit)
	{
		uint64_t now = now_ms();
		uint32_t seq;
		{
			std::lock_guard<std::mutex> g(info_mtx);
			seq = rom_seq;
			if (seq != seen) mode = rom_mode;
		}
		// a new mode from the OSD, or the link lost: pair from the start. After
		// 10 s of silence both sides do it (a new socket, the host a new room, the
		// join asks for the open room again), so they find each other after one
		// of them toggled its option or loaded the core again.
		if (seq != seen || repair)
		{
			seen = seq;
			repair = false;
			delete link; link = nullptr;
			if (udp) udp->leave();
			delete udp; udp = nullptr;
			lobby_host("");
			linked = false;
			told = nullptr;
			restarts = 0;

			bool ok = mode == M_HOST || mode == M_JOIN;
			if (ok && mode == M_JOIN && !cfg.peer[0] && !cfg.server[0])
			{
				post_message("Netplay: Join needs peer= or server= in netplay.ini");
				ok = false;
			}
			else if (ok && cfg.server[0])
			{
				ServerReg r {};
				r.host = mode == M_HOST;
				if (r.host && !host_room[0]) random_id(host_room, sizeof(host_room));
				if (r.host) snprintf(r.room, sizeof(r.room), "%s", host_room);
				else snprintf(r.room, sizeof(r.room), "*");    // the open AO486 room (no game to match)
				snprintf(r.core, sizeof(r.core), "%s", srv_core.c_str());
				snprintf(r.game, sizeof(r.game), "LAN");
				lobby_host(r.host ? r.room : "");
				udp = new Udp();
				if (!udp->open_server(cfg, r))
				{
					post_message("Netplay: cannot reach server (check server=)");
					ok = false;
				}
			}
			else if (ok)
			{
				udp = new Udp();
				if (!udp->open_socket(cfg.port, mode == M_JOIN ? cfg.peer : nullptr))
				{
					post_message(mode == M_JOIN ? "Netplay: cannot reach peer (check peer=)" : "Netplay: cannot open port");
					ok = false;
				}
			}
			if (ok)
			{
				link = new EthLink(udp, random32());
				if (!lost_told)
					post_message(mode == M_HOST ? (cfg.server[0] ? "Netplay: waiting for players (network card)" : "Netplay: waiting for player 2 (network card)")
					                            : "Netplay: connecting (network card)");
			}
			else
			{
				delete udp;
				udp = nullptr;
			}
			if (!ok) lost_told = false;
		}

		if (udp)
		{
			udp->tick(now);
			if (const char *n = udp->take_notice()) post_message(n);
		}
		if (link)
		{
			link->tick(now, [](const uint8_t *f, size_t n) { ne2000_room_give(f, n); });
			uint8_t frame[EthLink::MAX_FRAME];
			size_t len;
			for (int i = 0; i < 64 && ne2000_room_take(frame, sizeof(frame), &len); i++) link->send(frame, len);

			if (link->connected() && !linked)
			{
				linked = true;
				lost_told = false;
				char text[96];
				if (udp->via_server())
					snprintf(text, sizeof(text), "Netplay: network linked with %s (%s)", udp->peer_name(),
					         udp->direct() ? "direct" : "through the server");
				else snprintf(text, sizeof(text), "Netplay: network linked");
				post_message(text);
			}
			if (linked && !link->connected()) linked = false;   // the other side started over: "linked" again once it is back
			if (link->restarts() != restarts)
			{
				restarts = link->restarts();
				post_message("Netplay: the other player started over");
			}
			if (link->refusal() && link->refusal() != told)
			{
				told = link->refusal();
				post_message(told);
			}
			if (link->lost(now))
			{
				if (!lost_told) post_message("Netplay: connection lost");
				lost_told = true;
				repair = true;
			}
			// a join alone in an ao486 room (the host came back with another
			// room after loading the core again): look for the open room again
			if (mode == M_JOIN && udp->alone(now))
			{
				post_message("Netplay: alone in the room, looking again");
				repair = true;
			}
			if (now - last_stats >= 10000)
			{
				last_stats = now;
				char text[160];
				snprintf(text, sizeof(text), "network card: frames sent %u received %u dropped %u foreign %u %s%s",
				         link->sent(), link->received(), link->dropped(), link->foreign(),
				         udp->via_server() ? (udp->direct() ? "direct" : "via server") : "peer=",
				         link->connected() ? "" : " (not linked)");
				log_line(text);
			}
		}
		usleep(500);
	}

	delete link;
	if (udp) udp->leave();
	delete udp;
	return nullptr;
}

// ---------------------------------------------------------------------------
// Main-thread side

static std::string url_enc(const char *in)
{
	std::string out;
	for (const unsigned char *p = (const unsigned char *)in; *p; p++)
	{
		if (isalnum(*p) || strchr("-_.~", *p)) out += (char)*p;
		else { char h[4]; snprintf(h, sizeof(h), "%%%02X", *p); out += h; }
	}
	return out;
}

static std::string md5_hex(const uint8_t *d)
{
	char h[33];
	for (int i = 0; i < 16; i++) snprintf(h + 2 * i, 3, "%02x", d[i]);
	return h;
}

// HTTP/1.0 GET to the server's TCP port, for the lobby thread only (TLS as
// every request to the server: http_req.h). Waits in 200 ms steps that check
// dl_quit, so netplay_stop() (core change, main thread) is not held up.
static bool http_get(const std::string &path, std::string *out, size_t limit)
{
	char h[128];
	uint16_t port;
	split_hostport(cfg.server, cfg.port, h, sizeof(h), &port);
	std::string body;
	if (http_request(h, port, "GET", path, "", nullptr, &body, limit, [] { return (bool)dl_quit; }) != 200 || dl_quit)
		return false;
	*out = body;
	return true;
}

// "md5 rest" lines
static void for_lines(const std::string &text, void (*fn)(const std::string &md5, const std::string &rest, void *), void *arg)
{
	size_t pos = 0;
	while (pos < text.size())
	{
		size_t end = text.find('\n', pos);
		if (end == std::string::npos) end = text.size();
		std::string line = text.substr(pos, end - pos);
		pos = end + 1;
		size_t sp = line.find(' ');
		if (sp == 32) fn(line.substr(0, 32), line.substr(33), arg);
	}
}

// Text from the server or another player that becomes a file name: printable
// ASCII without / \ : * ? " < > | , no leading dot or space, at most max bytes.
static std::string clean_file(const std::string &in, size_t max)
{
	std::string out;
	for (unsigned char c : in)
	{
		if (out.size() >= max) break;
		if (c < 0x20 || c >= 0x7F || strchr("/\\:*?\"<>|", c)) continue;
		if (out.empty() && (c == '.' || c == ' ')) continue;
		out += (char)c;
	}
	while (!out.empty() && (out.back() == ' ' || out.back() == '.')) out.pop_back();
	return out;
}

// A room's core field: NES, SNES and GB2P are the consoles; anything else is an
// arcade core (its own name, "JTBUBL"). Its game must still match one of the
// player's MRAs (SPEC.md 12.5).
static bool is_arcade_core(const std::string &c)
{
	return !c.empty() && strcasecmp(c.c_str(), "NES") && strcasecmp(c.c_str(), "SNES") && strcasecmp(c.c_str(), "GB2P") &&
	       strcasecmp(c.c_str(), "GBA");
}

static bool is_hex(const std::string &s, size_t n)
{
	return s.size() == n && s.find_first_not_of("0123456789abcdef") == std::string::npos;
}

static bool md5_of(const char *full, std::string *hex)
{
	FILE *f = fopen(full, "rb");
	if (!f) return false;
	MD5Context ctx;
	MD5Init(&ctx);
	uint8_t buf[16384];
	size_t n;
	while ((n = fread(buf, 1, sizeof(buf), f)) > 0) MD5Update(&ctx, buf, (unsigned)n);
	bool ok = !ferror(f);
	fclose(f);
	uint8_t d[16];
	MD5Final(d, &ctx);
	if (ok) *hex = md5_hex(d);
	return ok;
}

static bool copy_file(const std::string &from, const std::string &to)
{
	if (!link(from.c_str(), to.c_str())) return true;     // same tmpfs: server games
	FILE *in = fopen(from.c_str(), "rb");
	if (!in) return false;
	FILE *out = fopen(to.c_str(), "wb");
	if (!out) { fclose(in); return false; }
	char buf[16384];
	size_t n;
	bool ok = true;
	while (ok && (n = fread(buf, 1, sizeof(buf), in)) > 0) ok = fwrite(buf, 1, n, out) == n;
	ok = ok && !ferror(in);
	fclose(in);
	if (fclose(out)) ok = false;
	if (!ok) unlink(to.c_str());
	return ok;
}

// ---------------------------------------------------------------------------
// Own copies: md5 of every game file in the core's games folder, so a room's
// game can be found whatever the file is called. Cached in
// netplay/index-<core>.txt ("size\tmtime\tmd5\tpath"), rebuilt in the background.

static std::mutex                         idx_mtx;
static std::map<std::string, std::string> idx_by_md5;   // md5 -> full path
static pthread_t                          idx_thread;
static bool                               idx_running = false;

struct IdxEntry { long long size; long long mtime; std::string md5; };

// FRONTIER: with thousands of games the index is not there yet when the first
// rooms come: the lobby lists them again when it is, and meanwhile looks for a
// room's game by its file name (find_by_name, lobby thread).
static std::atomic<int>                   idx_gen { 0 };       // counts the publish()es
static std::atomic<uint64_t>              idx_done_at { 0 };   // the whole index is there since (0: not yet)
static std::map<std::string, std::vector<std::string>> name_files;   // file name without extension, lower case -> paths
static bool                               name_listed = false;
static std::map<std::string, std::string> name_md5;            // md5 -> path ("" looked for, not found)

static void index_dir(const std::string &dir, int depth, std::map<std::string, IdxEntry> &cache,
                      std::map<std::string, IdxEntry> &now)
{
	if (depth > 5 || dl_quit) return;
	DIR *d = opendir(dir.c_str());
	if (!d) return;
	std::vector<std::string> names;
	while (dirent *e = readdir(d)) names.push_back(e->d_name);
	closedir(d);
	for (const std::string &n : names)
	{
		if (dl_quit) return;
		if (n.empty() || n[0] == '.' || !strncasecmp(n.c_str(), "_Netplay", 8)) continue;
		std::string p = dir + "/" + n;
		struct stat st;
		if (stat(p.c_str(), &st)) continue;
		if (S_ISDIR(st.st_mode)) { index_dir(p, depth + 1, cache, now); continue; }
		size_t dot = n.rfind('.');
		if (!S_ISREG(st.st_mode) || dot == std::string::npos || !is_game_ext(n.c_str() + dot)) continue;
		if (st.st_size < 16 || (unsigned long)st.st_size > max_game_size(false)) continue;
		auto c = cache.find(p);
		if (c != cache.end() && c->second.size == (long long)st.st_size && c->second.mtime == (long long)st.st_mtime)
		{
			now[p] = c->second;
			continue;
		}
		std::string h;
		if (md5_of(p.c_str(), &h)) now[p] = IdxEntry { (long long)st.st_size, (long long)st.st_mtime, h };
	}
}

static std::string lower(std::string v);
// FRONTIER: the names only, no file is opened: a few seconds for a big collection
static void name_dir(const std::string &dir, int depth)
{
	if (depth > 5 || dl_quit) return;
	DIR *d = opendir(dir.c_str());
	if (!d) return;
	std::vector<std::string> dirs;
	while (dirent *e = readdir(d))
	{
		std::string n = e->d_name;
		if (n.empty() || n[0] == '.' || !strncasecmp(n.c_str(), "_Netplay", 8)) continue;
		std::string p = dir + "/" + n;
		bool is_dir = e->d_type == DT_DIR;
		if (e->d_type == DT_UNKNOWN || e->d_type == DT_LNK)
		{
			struct stat st;
			if (stat(p.c_str(), &st)) continue;
			is_dir = S_ISDIR(st.st_mode);
		}
		size_t dot = n.rfind('.');
		if (is_dir) dirs.push_back(p);
		else if (dot != std::string::npos && is_game_ext(n.c_str() + dot)) name_files[lower(clean_file(n.substr(0, dot), 80))].push_back(p);
	}
	closedir(d);
	for (const std::string &s : dirs) name_dir(s, depth + 1);
}

// FRONTIER: the player's file with the name of the room's game, if its md5 is
// the room's; used until the index is complete
static std::string find_by_name(const std::string &game, const std::string &md5)
{
	auto known = name_md5.find(md5);
	if (known != name_md5.end()) return known->second;
	if (idx_done_at || !idx_gen) return "";        // (the index knows, or its saved copy is about to come)
	if (!name_listed)
	{
		name_listed = true;
		name_dir(games_root, 0);
	}
	std::string stem = game;
	size_t dot = stem.rfind('.');
	if (dot != std::string::npos && is_game_ext(stem.c_str() + dot)) stem.resize(dot);
	std::string found;
	auto f = name_files.find(lower(stem));
	if (f != name_files.end())
	{
		for (const std::string &p : f->second)
		{
			struct stat st;
			std::string h;
			if (dl_quit) return "";
			if (stat(p.c_str(), &st) || (unsigned long)st.st_size > max_game_size(false)) continue;
			if (md5_of(p.c_str(), &h) && h == md5) { found = p; break; }
		}
	}
	return name_md5[md5] = found;
}

static void *index_thread(void *)
{
	const std::string &cache_path = index_path;
	std::map<std::string, IdxEntry> cache, now;
	if (FILE *f = fopen(cache_path.c_str(), "r"))
	{
		char line[1200];
		while (fgets(line, sizeof(line), f))
		{
			line[strcspn(line, "\r\n")] = 0;
			char *t1 = strchr(line, '\t'), *t2 = t1 ? strchr(t1 + 1, '\t') : nullptr, *t3 = t2 ? strchr(t2 + 1, '\t') : nullptr;
			if (!t3) continue;
			*t1 = *t2 = *t3 = 0;
			if (!is_hex(t2 + 1, 32)) continue;
			cache[t3 + 1] = IdxEntry { atoll(line), atoll(t1 + 1), t2 + 1 };
		}
		fclose(f);
	}
	auto publish = [](const std::map<std::string, IdxEntry> &m) {
		std::lock_guard<std::mutex> g(idx_mtx);
		idx_by_md5.clear();
		for (const auto &e : m) idx_by_md5.emplace(e.second.md5, e.first);
		idx_gen++;   // FRONTIER
	};
	auto save = [&cache_path](const std::map<std::string, IdxEntry> &m) {
		mkdir(cache_path.substr(0, cache_path.rfind('/')).c_str(), 0777);
		std::string tmp = cache_path + ".tmp";
		if (FILE *f = fopen(tmp.c_str(), "w"))
		{
			for (const auto &e : m) fprintf(f, "%lld\t%lld\t%s\t%s\n", e.second.size, e.second.mtime, e.second.md5.c_str(), e.first.c_str());
			if (!fclose(f)) rename(tmp.c_str(), cache_path.c_str());
		}
	};
	{
		std::map<std::string, IdxEntry> same;         // usable at once: unchanged files only
		for (const auto &e : cache)
		{
			struct stat st;
			if (!stat(e.first.c_str(), &st) && e.second.size == (long long)st.st_size && e.second.mtime == (long long)st.st_mtime)
				same.insert(e);
		}
		publish(same);
	}
	index_dir(games_root, 0, cache, now);
	if (dl_quit)
	{
		// FRONTIER: what is done stays for the next time (the first index of a big collection takes minutes)
		size_t had = cache.size();
		for (const auto &e : now) cache[e.first] = e.second;
		if (cache.size() != had) save(cache);
		return nullptr;
	}
	publish(now);
	idx_done_at = now_ms();   // FRONTIER
	save(now);
	return nullptr;
}

// ---------------------------------------------------------------------------
// The lobby: <games>/_Netplay is a RAM folder (tmpfs) with "Server games" (the
// server's roms folder, md5-checked) and "Rooms": one folder per waiting room,
// "<name> - <game>/<game>.nes" (.sfc for SNES; SPEC.md 7, "Server and lobby").
// The OSD file browser re-reads a folder each time it is opened. Loading a
// file from Rooms joins that room. Nothing is written to the SD card.

static std::string        np_dir, games_dir, rooms_dir;
static bool               srv_mounted = false;
static pthread_t          dl_thread;
static bool               dl_running = false;
static std::mutex         cat_mtx;                // catalog, srv_games
static std::map<std::string, std::string> catalog;    // md5 hex -> name (server games and bring-your-own)
static std::map<std::string, std::string> srv_games;  // md5 hex -> file in games_dir

// A room: its id and md5 (Game Boy 2P with two games: 64 hex digits), and the
// file names in its folder (file2 only for two games)
struct RoomFile { std::string id, md5, file1, file2; };
static std::mutex                       lobby_mtx;    // the fields below
static std::map<std::string, RoomFile>  room_files;   // file name in rooms_dir -> room
static std::string                      pinned_entry; // the room (entry in rooms_dir) of the session we joined
static uint32_t                         pinned_seq = 0;   // ... for the ROM load with this rom_seq
static std::string                      my_room;      // the room we host: not listed

// Arcade rooms (SPEC.md 12.5): _Arcade/_Netplay is a RAM folder with one MRA
// per waiting room, "<name> - <game>.mra", a copy of the player's own MRA of
// that name with the room id in a comment. Loading an MRA reloads the core and
// restarts Main, so the folder stays mounted across netplay_stop() and the room
// is read back from the file, not from room_files.
static bool                             arc_lobby = false;   // the lobby serves an arcade core
static bool                             arc_menu = false;    // ... from the main menu: rooms of every jtframe core
static bool                             menu_tried = false;  // the menu lobby was considered (once per Main start)
static std::mutex                       arc_mtx;
static std::map<std::string, std::string> arc_mras;          // lower-case MRA name (no .mra) -> path
static const char                       ARC_TAG[] = "<!-- netplay room: ";

static std::string lower(std::string v)
{
	for (char &c : v) c = (char)tolower((unsigned char)c);
	return v;
}

static bool is_mount_point(const std::string &dir)
{
	FILE *f = fopen("/proc/mounts", "r");
	if (!f) return false;
	char line[1024];
	bool found = false;
	while (!found && fgets(line, sizeof(line), f))
	{
		char dev[256], mnt[512];
		if (sscanf(line, "%255s %511s", dev, mnt) == 2 && dir == mnt) found = true;
	}
	fclose(f);
	return found;
}

// The player's MRA files by name: _Arcade and its folders (not cores, not _Netplay)
static void arc_index(const std::string &dir, int depth, std::map<std::string, std::string> *out)
{
	if (depth > 3 || dl_quit) return;
	DIR *d = opendir(dir.c_str());
	if (!d) return;
	std::vector<std::string> names;
	while (dirent *e = readdir(d)) names.push_back(e->d_name);
	closedir(d);
	for (const std::string &n : names)
	{
		if (n.empty() || n[0] == '.' || !strncasecmp(n.c_str(), "_Netplay", 8) || !strcasecmp(n.c_str(), "cores")) continue;
		std::string p = dir + "/" + n;
		struct stat st;
		if (stat(p.c_str(), &st)) continue;
		if (S_ISDIR(st.st_mode)) { arc_index(p, depth + 1, out); continue; }
		if (S_ISREG(st.st_mode) && n.size() > 4 && !strcasecmp(n.c_str() + n.size() - 4, ".mra"))
		{
			std::string key = lower(n.substr(0, n.size() - 4));
			if (!out->count(key) || depth == 0) (*out)[key] = p;   // _Arcade itself first
		}
	}
}

// The room's MRA: the player's own, with the room id after the root tag
static bool arc_room_write(const std::string &src, const std::string &dst, const std::string &id)
{
	FILE *in = fopen(src.c_str(), "rb");
	if (!in) return false;
	std::string x;
	char buf[16384];
	size_t n;
	while ((n = fread(buf, 1, sizeof(buf), in)) > 0 && x.size() < (1u << 20)) x.append(buf, n);
	fclose(in);
	size_t at = x.find("<misterromdescription");
	if (at == std::string::npos) return false;
	at = x.find('>', at);
	if (at == std::string::npos) return false;
	x.insert(at + 1, std::string("\n    ") + ARC_TAG + id + " -->");
	FILE *out = fopen(dst.c_str(), "wb");
	if (!out) return false;
	bool ok = fwrite(x.data(), 1, x.size(), out) == x.size();
	if (fclose(out)) ok = false;
	if (!ok) unlink(dst.c_str());
	return ok;
}

// The room id in a room MRA (main thread, at the MRA load)
static bool arc_room_id(const std::string &path, std::string *id)
{
	FILE *f = fopen(path.c_str(), "rb");
	if (!f) return false;
	char buf[4096];
	size_t n = fread(buf, 1, sizeof(buf) - 1, f);
	fclose(f);
	buf[n] = 0;
	const char *p = strstr(buf, ARC_TAG);
	if (!p) return false;
	std::string v(p + sizeof(ARC_TAG) - 1, strnlen(p + sizeof(ARC_TAG) - 1, 8));
	if (!is_hex(v, 8)) return false;
	*id = v;
	return true;
}

static void download_games(const std::string &key)
{
	int got = 0, offered = 0;
	std::string list;
	// the server's games for this core: roms/<core>/ (NES also roms/ itself)
	std::string core_q = "&core=" + url_enc(srv_core.c_str());
	unsigned long max_size = max_game_size(true);
	bool answer = false;   // FRONTIER: a server with no games to give is not a silent one
	if (srv_mounted && http_get("/roms?" + key + core_q, &list, 1 << 20))
	{
		answer = true;
		size_t total = 0;                                  // keep room in the 48 MB for room copies
		std::string kq = key + core_q;
		struct Ctx { int *got, *offered; const std::string *key; size_t *total; unsigned long max; } ctx { &got, &offered, &kq, &total, max_size };
		for_lines(list, [](const std::string &md5, const std::string &rest, void *a) {
			Ctx *c = (Ctx *)a;
			if (dl_quit || !is_hex(md5, 32)) return;
			size_t sp = rest.find(' ');                   // "size name"
			if (sp == std::string::npos) return;
			std::string name = rest.substr(sp + 1);
			unsigned long size = strtoul(rest.c_str(), nullptr, 10);
			if (clean_file(name, 120) != name || name.empty() || size > c->max) return;
			(*c->offered)++;
			if (*c->total + size > (32u << 20)) return;
			std::string data;
			if (!http_get("/rom?" + *c->key + "&name=" + url_enc(name.c_str()), &data, c->max)) return;
			MD5Context m;
			uint8_t d[16];
			MD5Init(&m);
			MD5Update(&m, (const unsigned char *)data.data(), (unsigned)data.size());
			MD5Final(d, &m);
			if (md5_hex(d) != md5) return;
			std::string path = games_dir + "/" + name;
			FILE *f = fopen(path.c_str(), "wb");
			if (!f) return;
			bool w = fwrite(data.data(), 1, data.size(), f) == data.size();
			if (fclose(f)) w = false;
			if (!w) { unlink(path.c_str()); return; }
			*c->total += data.size();
			(*c->got)++;
			std::lock_guard<std::mutex> g(cat_mtx);
			catalog[md5] = name;
			srv_games[md5] = path;
		}, &ctx);
	}

	std::string cat;
	if (!dl_quit && http_get("/catalog?" + key, &cat, 1 << 20))
	{
		answer = true;
		for_lines(cat, [](const std::string &md5, const std::string &rest, void *) {
			if (!is_hex(md5, 32)) return;
			std::lock_guard<std::mutex> g(cat_mtx);
			catalog[md5] = rest;
		}, nullptr);
	}

	if (dl_quit) return;
	char text[96];
	if (offered && got < offered) snprintf(text, sizeof(text), "Netplay: %d of %d server games loaded", got, offered);
	else if (!answer) snprintf(text, sizeof(text), "Netplay: no answer from server (check server=, key=)");
	else return;
	post_message(text);
}

static std::set<std::string> copy_failed;      // md5s that did not fit (lobby thread only)

// A room folder and the game in it
static void remove_entry(const std::string &full)
{
	if (DIR *d = opendir(full.c_str()))
	{
		std::vector<std::string> names;
		while (dirent *e = readdir(d)) if (strcmp(e->d_name, ".") && strcmp(e->d_name, "..")) names.push_back(e->d_name);
		closedir(d);
		for (const std::string &n : names) unlink((full + "/" + n).c_str());
		rmdir(full.c_str());
	}
	else unlink(full.c_str());
}

// Make rooms_dir match the server's list of waiting rooms.
static void update_rooms(const std::string &list)
{
	struct Want { RoomFile room; std::string src, src2; };
	std::map<std::string, Want> want;               // entry name -> what it should be
	std::string mine, pinned;
	{
		std::lock_guard<std::mutex> g(lobby_mtx);
		mine = my_room;
		pinned = pinned_entry;
	}

	size_t pos = 0;
	int count = 0;
	while (pos < list.size() && count < 100)
	{
		size_t end = list.find('\n', pos);
		if (end == std::string::npos) end = list.size();
		std::string line = list.substr(pos, end - pos);
		pos = end + 1;
		std::string f[8];
		int k = 0;
		for (char c : line)
		{
			if (c == '\t') { if (++k >= 8) break; }
			else if (f[k].size() < 200) f[k] += c;
		}
		bool two = core_sys == SYS_GB2P && is_hex(f[3], 64);
		if (k != 6 || !is_hex(f[0], 8) || f[1] != "waiting" || (arc_menu ? !is_arcade_core(f[2]) : strcasecmp(f[2].c_str(), srv_core.c_str())) || !(two || is_hex(f[3], 32))) continue;
		if (f[0] == mine) continue;
		count++;

		char nm[17];
		clean_name(f[4].c_str(), nm, sizeof(nm));
		std::string game = clean_file(f[5], two ? 170 : 80);
		if (game.empty()) game = "game";
		std::string base = clean_file(std::string(*nm ? nm : "player") + " - " + game, 70);
		// Game Boy 2P with two games: "<game 1> + <game 2>" and md5 + md5 (SPEC.md 11.5)
		std::string md5a = f[3].substr(0, 32), md5b = two ? f[3].substr(32) : "";
		std::string game1 = game, game2;
		if (two)
		{
			size_t plus = game.rfind(" + ");
			game1 = plus != std::string::npos && plus ? clean_file(game.substr(0, plus), 80) : "game 1";
			game2 = plus != std::string::npos ? clean_file(game.substr(plus + 3), 80) : "game 2";
			if (game1.empty()) game1 = "game 1";
			if (game2.empty() || game2 == game1) game2 = game1 + " (2)";
		}
		auto find_src = [](const std::string &md5, const std::string &name) {
			std::string src;
			{
				std::lock_guard<std::mutex> g(cat_mtx);
				auto s = srv_games.find(md5);
				if (s != srv_games.end()) src = s->second;
			}
			if (src.empty())
			{
				std::lock_guard<std::mutex> g(idx_mtx);
				auto s = idx_by_md5.find(md5);
				if (s != idx_by_md5.end()) src = s->second;
			}
			if (src.empty()) src = find_by_name(name, md5);   // FRONTIER
			if (!src.empty() && copy_failed.count(md5)) src.clear();
			return src;
		};
		if (core_sys == SYS_ARCADE)
		{
			// the player's own MRA of the host's MRA name; none: no room shown
			std::string mra;
			{
				std::lock_guard<std::mutex> g(arc_mtx);
				auto m = arc_mras.find(lower(game));
				if (m != arc_mras.end()) mra = m->second;
			}
			if (mra.empty()) continue;
			std::string entry;
			for (int n = 1; n < 10; n++)
			{
				entry = (n == 1 ? base : base + " (" + std::to_string(n) + ")") + ".mra";
				if (!want.count(entry)) break;
			}
			want[entry] = Want { RoomFile { f[0], f[3], entry, "" }, mra, "" };
			continue;
		}
		std::string src = find_src(md5a, game1), src2 = two ? find_src(md5b, game2) : "";
		bool missing = src.empty() || (two && src2.empty());
		// The room is a folder with the game(s) under the host's file names, so
		// the core's .sav is saves/<core>/<game>.sav on both sides.
		std::string entry;
		for (int n = 1; n < 10; n++)
		{
			std::string b = n == 1 ? base : base + " (" + std::to_string(n) + ")";
			entry = missing ? b + " (missing game)" : b;
			if (!want.count(entry)) break;
		}
		auto ext_of = [](const std::string &path) {
			size_t d = path.rfind('.');
			if (d != std::string::npos && is_game_ext(path.c_str() + d)) return path.substr(d);
			return std::string(core_sys == SYS_SNES ? ".sfc" : core_sys == SYS_GB2P ? ".gb" : ".nes");
		};
		if (missing) src.clear(), src2.clear();
		// Game Boy 2P names carry the host's extension; others get the local one
		auto file_of = [&](const std::string &g, const std::string &s) {
			size_t d = g.rfind('.');
			if (core_sys == SYS_GB2P && d != std::string::npos && d && is_game_ext(g.c_str() + d)) return g;
			return g + ext_of(s);
		};
		want[entry] = Want { RoomFile { f[0], f[3], file_of(game1, src), two ? file_of(game2, src2) : "" }, src, src2 };
	}

	// remove what is no longer wanted (or no longer the same room)
	std::map<std::string, RoomFile> have;
	{
		std::lock_guard<std::mutex> g(lobby_mtx);
		have = room_files;
	}
	DIR *d = opendir(rooms_dir.c_str());
	std::vector<std::string> present;
	if (d)
	{
		while (dirent *e = readdir(d)) if (e->d_name[0] != '.') present.push_back(e->d_name);
		closedir(d);
	}
	std::map<std::string, RoomFile> now;
	for (const std::string &n : present)
	{
		std::string full = rooms_dir + "/" + n;
		auto w = want.find(n);
		auto h = have.find(n);
		bool keep = w != want.end() && h != have.end() && h->second.id == w->second.room.id;
		if (n == pinned && h != have.end()) { now[n] = h->second; continue; }   // our session needs it
		if (n == pinned && arc_lobby) { if (w != want.end()) now[n] = w->second.room; continue; }   // loaded before Main restarted
		if (keep) { now[n] = h->second; continue; }
		remove_entry(full);
	}
	// add what is missing
	for (const auto &w : want)
	{
		if (now.count(w.first)) continue;
		std::string full = rooms_dir + "/" + w.first;
		const RoomFile &rf = w.second.room;
		if (arc_lobby)
		{
			if (arc_room_write(w.second.src, full, rf.id)) now[w.first] = rf;
			continue;
		}
		if (mkdir(full.c_str(), 0755)) continue;
		bool fail1 = !w.second.src.empty() && !copy_file(w.second.src, full + "/" + rf.file1);
		bool fail2 = !fail1 && !w.second.src2.empty() && !copy_file(w.second.src2, full + "/" + rf.file2);
		if (fail1 || fail2)
		{
			// RAM folder full: show it as missing from now on
			copy_failed.insert(rf.md5.substr(0, 32));
			if (rf.md5.size() == 64) copy_failed.insert(rf.md5.substr(32));
			remove_entry(full);
			continue;
		}
		now[w.first] = w.second.room;
	}
	std::lock_guard<std::mutex> g(lobby_mtx);
	room_files = now;
}

// ---------------------------------------------------------------------------
// The menu's Host and Join (menu_mgl.h): RAM folders in _Netplay,
// kept by the menu lobby while the main menu shows. Host has a folder per
// system with an MGL per server game, Join an MGL per waiting room; only the
// systems whose netplay core is in _Netplay/_Cores (or in _Netplay, as an
// older install has it: newest_core). Picking one loads that core, and
// its Main does the rest (menu_go, then bsx_go_poll). Nothing on the SD card
// but the two empty folders.

static std::string menu_host_dir, menu_join_dir;   // full paths; "" when not kept
static bool        menu_has[8];                     // MENU_SYSTEMS whose core is there
static std::string menu_dir[8];                     // the folder its core is in (newest_core)
static uint64_t    menu_host_at = 0;                // when the server's games were asked for

// newest_in: the newest netplay core in dir (from the SD card's root) whose
// file name begins with rbf ("_", a date, ".rbf"), as an MGL's <rbf> takes
// it: the largest name ("" none).
static std::string newest_in(const char *in, const char *rbf)
{
	std::string dir = std::string(getRootDir()) + "/" + in, best;
	size_t n = strlen(rbf);
	if (DIR *d = opendir(dir.c_str()))
	{
		while (dirent *e = readdir(d))
		{
			std::string f = e->d_name;
			if (f.size() > n + 4 && !strncasecmp(f.c_str(), rbf, n) && (f[n] == '_' || f[n] == '.') &&
			    !strcasecmp(f.c_str() + f.size() - 4, ".rbf") && f > best)
				best = f;
		}
		closedir(d);
	}
	return best;
}

// newest_core: the newest netplay core in _Netplay/_Cores (the cores' place
// since the menu's Netplay has Host and Join), else in _Netplay (an older
// install): its path from the root, and its folder ("" none).
static std::string newest_core(const char *rbf, std::string *folder = nullptr)
{
	for (const char *dir : { "_Netplay/_Cores", "_Netplay" })
	{
		std::string f = newest_in(dir, rbf);
		if (f.empty()) continue;
		if (folder) *folder = dir;
		return std::string(dir) + "/" + f;
	}
	return "";
}

static bool ram_folder(const std::string &dir, const char *opts)
{
	mkdir(dir.c_str(), 0755);
	return is_mount_point(dir) || !mount("tmpfs", dir.c_str(), "tmpfs", MS_NOSUID | MS_NODEV | MS_NOEXEC, opts);
}

// write_folder: dir holds exactly the MGL files of want (name -> text): the
// others go, a changed one is written again (whole, then renamed).
static void write_folder(const std::string &dir, const std::map<std::string, std::string> &want)
{
	if (DIR *d = opendir(dir.c_str()))
	{
		std::vector<std::string> gone;
		while (dirent *e = readdir(d))
		{
			std::string f = e->d_name;
			if (f.size() > 4 && !strcasecmp(f.c_str() + f.size() - 4, ".mgl") && !want.count(f)) gone.push_back(f);
		}
		closedir(d);
		for (const std::string &f : gone) unlink((dir + "/" + f).c_str());
	}
	for (const auto &w : want)
	{
		std::string path = dir + "/" + w.first, have;
		if (FILE *f = fopen(path.c_str(), "rb"))
		{
			char b[1024];
			size_t n = fread(b, 1, sizeof(b), f);
			fclose(f);
			have.assign(b, n);
		}
		if (have == w.second) continue;
		std::string tmp = dir + "/.new";
		if (FILE *f = fopen(tmp.c_str(), "wb"))
		{
			bool ok = fwrite(w.second.data(), 1, w.second.size(), f) == w.second.size();
			if (fclose(f) || !ok || rename(tmp.c_str(), path.c_str())) unlink(tmp.c_str());
		}
	}
}

// menu_folders_start (main thread, the menu lobby's start): which systems
// have a core, the two RAM folders and Host's system folders.
static void menu_folders_start()
{
	std::string base = std::string(getRootDir()) + "/_Netplay";
	bool any = false;
	for (int i = 0; i < MENU_SYSTEM_COUNT && i < 8; i++) any |= menu_has[i] = !newest_core(MENU_SYSTEMS[i].rbf, &menu_dir[i]).empty();
	menu_host_dir.clear();
	menu_join_dir.clear();
	if (!any) return;
	if (ram_folder(base + "/_Host", "size=2m,mode=0755")) menu_host_dir = base + "/_Host";
	if (ram_folder(base + "/_Join", "size=1m,mode=0755")) menu_join_dir = base + "/_Join";
	if (menu_host_dir.empty() || menu_join_dir.empty()) post_message("Netplay: no RAM folder for Host and Join");
	for (int i = 0; i < MENU_SYSTEM_COUNT && i < 8; i++)
		if (menu_has[i] && !menu_host_dir.empty()) mkdir((menu_host_dir + "/" + MENU_SYSTEMS[i].folder).c_str(), 0755);
	menu_host_at = 0;
}

// menu_folders_drop (main menu without server=): no empty Host and Join.
// The main menu's notices (part 3): rooms that opened while the menu shows,
// for menu.cpp (netplay_menu_notice). notify_on: netplay.ini's notify=, the
// switch in Join (netplay_menu_pick) changes it.
static std::mutex              notice_mtx;
static std::deque<std::string> notice_q;
static MenuNotices             menu_notices;    // (the lobby thread's)
static std::atomic<bool>       notify_on { true };

// ini_set: netplay.ini's key in [netplay] set to value: that line replaced (the
// others as they were), else added after [netplay], else [netplay] added at
// the end; written whole, then renamed.
static bool ini_set(const char *key, const char *value)
{
	std::string path = getFullPath("netplay.ini"), out;
	std::vector<std::string> lines;
	if (FILE *f = fopen(path.c_str(), "r"))
	{
		char l[640];
		while (fgets(l, sizeof(l), f)) lines.push_back(l);
		fclose(f);
	}
	bool in_section = false, done = false;
	int header = -1;
	size_t kl = strlen(key);
	for (size_t i = 0; i < lines.size() && !done; i++)
	{
		const char *s = lines[i].c_str();
		while (*s == ' ' || *s == '\t') s++;
		if (*s == '[') { in_section = !strncasecmp(s, "[netplay]", 9); if (in_section) header = (int)i; continue; }
		const char *t = s + kl;
		while (*t == ' ' || *t == '\t') t++;
		if (in_section && !strncasecmp(s, key, kl) && *t == '=')
		{
			lines[i] = std::string(key) + "=" + value + "\n";
			done = true;
		}
	}
	if (!done && header >= 0) lines.insert(lines.begin() + header + 1, std::string(key) + "=" + value + "\n");
	else if (!done)
	{
		if (!lines.empty() && lines.back().back() != '\n') lines.back() += "\n";
		lines.push_back("[netplay]\n");
		lines.push_back(std::string(key) + "=" + value + "\n");
	}
	for (const std::string &l : lines) out += l;
	std::string tmp = path + ".new";
	FILE *f = fopen(tmp.c_str(), "w");
	if (!f) return false;
	bool ok = fwrite(out.data(), 1, out.size(), f) == out.size();
	if (fclose(f) || !ok || rename(tmp.c_str(), path.c_str())) { unlink(tmp.c_str()); return false; }
	return true;
}

// FRONTIER: "Online play" of Frontier Settings reads and writes netplay.ini
std::string netplay_ini_get(const std::string &key)
{
	std::string out;
	FILE *f = fopen(getFullPath("netplay.ini"), "r");
	if (!f) return out;
	char line[640];
	bool in_section = false;
	while (fgets(line, sizeof(line), f))
	{
		line[strcspn(line, ";#\r\n")] = 0;
		std::string l = line;
		size_t a = l.find_first_not_of(" \t");
		if (a == std::string::npos) continue;
		l = l.substr(a, l.find_last_not_of(" \t") - a + 1);
		if (l[0] == '[') { in_section = !strcasecmp(l.c_str(), "[netplay]"); continue; }
		size_t eq = l.find('=');
		if (!in_section || eq == std::string::npos) continue;
		std::string k = l.substr(0, eq), v = l.substr(eq + 1);
		k.resize(k.find_last_not_of(" \t") + 1);
		if (strcasecmp(k.c_str(), key.c_str())) continue;
		a = v.find_first_not_of(" \t");
		out = a == std::string::npos ? "" : v.substr(a);   // (the last one counts, as in load_config)
	}
	fclose(f);
	return out;
}

bool netplay_ini_set(const std::string &key, const std::string &value)
{
	// (a ';' or '#' would start a comment, a line end another key)
	if (value.find_first_of(";#\r\n") != std::string::npos) return false;
	return ini_set(key.c_str(), value.c_str());
}

bool netplay_menu_notice(char *out, size_t cap)
{
	std::lock_guard<std::mutex> g(notice_mtx);
	if (!notify_on) notice_q.clear();
	if (notice_q.empty() || !cap) return false;
	snprintf(out, cap, "%s", notice_q.front().c_str());
	notice_q.pop_front();
	return true;
}

bool netplay_menu_pick(const char *path)
{
	std::string p = path ? path : "";
	for (const char *name : { MENU_NOTICES_ON, MENU_NOTICES_OFF })
	{
		std::string tail = std::string("_Netplay/_Join/") + name;
		if (p.size() < tail.size() || p.compare(p.size() - tail.size(), tail.size(), tail)) continue;
		bool on = !notify_on;
		notify_on = on;
		if (!ini_set("notify", on ? "on" : "off")) Info("Netplay: cannot write netplay.ini", 3000);
		if (!menu_join_dir.empty())
			rename((menu_join_dir + "/" + (on ? MENU_NOTICES_OFF : MENU_NOTICES_ON)).c_str(),
			       (menu_join_dir + "/" + (on ? MENU_NOTICES_ON : MENU_NOTICES_OFF)).c_str());
		printf("netplay: the menu's notices %s\n", on ? "on" : "off");
		return true;
	}
	return false;
}

static void menu_folders_drop()
{
	std::string base = std::string(getRootDir()) + "/_Netplay";
	for (const char *n : { "/_Host", "/_Join" })
	{
		std::string d = base + n;
		if (is_mount_point(d)) umount2(d.c_str(), MNT_DETACH);
		rmdir(d.c_str());                        // (on the SD card: only an empty one)
	}
}

// menu_host_update (lobby thread): each system's server games as MGLs.
static void menu_host_update(const std::string &key)
{
	if (menu_host_dir.empty()) return;
	for (int i = 0; i < MENU_SYSTEM_COUNT && i < 8 && !dl_quit; i++)
	{
		if (!menu_has[i]) continue;
		const MenuSystem &s = MENU_SYSTEMS[i];
		std::string list;
		if (!http_get("/roms?" + key + "&core=" + url_enc(s.core), &list, 1 << 20)) continue;   // (as it was)
		std::map<std::string, std::string> want;
		struct Ctx { const MenuSystem *s; std::map<std::string, std::string> *want; } ctx { &s, &want };
		for_lines(list, [](const std::string &md5, const std::string &rest, void *a) {
			Ctx *c = (Ctx *)a;
			size_t sp = rest.find(' ');            // "size name"
			if (!is_hex(md5, 32) || sp == std::string::npos || c->want->size() >= 500) return;
			std::string name = rest.substr(sp + 1);
			size_t dot = name.rfind('.');
			if (dot != std::string::npos && dot) name.resize(dot);
			std::string file = clean_file(name, 70);
			if (file.empty()) file = "game";
			for (int k = 2; c->want->count(file + ".mgl") && k < 100; k++) file = clean_file(name, 64) + " (" + std::to_string(k) + ")";
			(*c->want)[file + ".mgl"] = mgl_text(*c->s, "game", lower(md5), menu_dir[c->s - MENU_SYSTEMS]);
		}, &ctx);
		write_folder(menu_host_dir + "/" + s.folder, want);
	}
}

// menu_join_update (lobby thread): the waiting rooms of systems with a core,
// "<host> - <game> (<system>)" each.
static void menu_join_update(const std::string &list)
{
	if (menu_join_dir.empty()) return;
	std::map<std::string, std::string> want;
	std::vector<std::pair<std::string, std::string>> news;   // (room id, its notice)
	size_t pos = 0;
	while (pos < list.size() && want.size() < 100)
	{
		size_t end = list.find('\n', pos);
		if (end == std::string::npos) end = list.size();
		std::string line = list.substr(pos, end - pos);
		pos = end + 1;
		std::string f[8];
		int k = 0;
		for (char c : line)
		{
			if (c == '\t') { if (++k >= 8) break; }
			else if (f[k].size() < 200) f[k] += c;
		}
		const MenuSystem *s = k == 6 ? menu_system(f[2]) : nullptr;
		if (!s || !menu_has[s - MENU_SYSTEMS] || !is_hex(f[0], 8) || f[1] != "waiting") continue;
		char nm[17];
		clean_name(f[4].c_str(), nm, sizeof(nm));
		// (Game Boy keeps the extension, as its Rooms folder: it picks GBC or DMG mode)
		std::string game = f[5];
		size_t dot = game.rfind('.');
		if (dot != std::string::npos && dot && strcasecmp(s->core, "GB2P")) game.resize(dot);
		std::string label = std::string(*nm ? nm : "player") + " - " + game + " (" + s->label + ")";
		std::string file = clean_file(label, 70);
		for (int n = 2; want.count(file + ".mgl") && n < 100; n++) file = clean_file(label, 64) + " (" + std::to_string(n) + ")";
		want[file + ".mgl"] = mgl_text(*s, "room", lower(f[0]), menu_dir[s - MENU_SYSTEMS]);
		news.push_back({ f[0], std::string(*nm ? nm : "player") + " hosts " + game + " (" + s->label + ")\nNetplay > Join" });
	}
	want[notify_on ? MENU_NOTICES_ON : MENU_NOTICES_OFF] = mgl_notices_text();
	write_folder(menu_join_dir, want);
	std::vector<std::string> fresh = menu_notices.update(news);
	if (!fresh.empty() && notify_on)
	{
		std::lock_guard<std::mutex> g(notice_mtx);
		for (const std::string &n : fresh) if (notice_q.size() < 4) notice_q.push_back(n);
	}
}

// any_arcade_room: a room of a jtframe core in a /rooms answer
static bool any_arcade_room(const std::string &list)
{
	size_t pos = 0;
	while (pos < list.size())
	{
		size_t end = list.find('\n', pos);
		if (end == std::string::npos) end = list.size();
		size_t t1 = list.find('\t', pos), t2 = t1 == std::string::npos ? t1 : list.find('\t', t1 + 1),
		       t3 = t2 == std::string::npos ? t2 : list.find('\t', t2 + 1);
		if (t3 != std::string::npos && t3 < end && is_arcade_core(list.substr(t2 + 1, t3 - t2 - 1))) return true;
		pos = end + 1;
	}
	return false;
}

// The lobby: the rooms first, every 3 s (in the main menu its Join and the
// notices: after a boot the menu waited over a minute for its first rooms);
// the main menu's Host lists after the first answer and every 30 s; the
// arcade MRAs (19,000 on a full SD card) indexed only once an arcade room
// is there to be matched.
static void *lobby_thread(void *)
{
	std::string key = "key=" + url_enc(cfg.key[0] ? cfg.key : "-");
	// the server's version, once a server (SPEC.md 7, Version): a release
	// MiSTer tells its player when the server is not an official release, is
	// older or of another version
	{
		static std::string checked;
		if (checked != cfg.server)
		{
			checked = cfg.server;
			char h[128];
			uint16_t port;
			split_hostport(cfg.server, cfg.port, h, sizeof(h), &port);
			std::string body;
			int code = http_request(h, port, "GET", "/version", "", nullptr, &body, 256, [] { return (bool)dl_quit; });
			std::string note = version_note(netplay_version, code, body);
			if (!note.empty() && !dl_quit)
			{
				printf("%s\n", note.c_str());
				post_message(note.c_str());
			}
		}
	}
	if (!arc_lobby)
	{
		download_games(key);
		idx_running = pthread_create(&idx_thread, nullptr, index_thread, nullptr) == 0;
	}
	bool arc_indexed = false;
	uint64_t last = 0, started = now_ms();
	int gen = 0;
	while (!dl_quit)
	{
		uint64_t now = now_ms();
		if (gen != idx_gen) { gen = idx_gen; last = 0; }   // FRONTIER: the player's games are known now: the rooms again
		if (arc_menu && !menu_host_at && now - started >= 10000) menu_host_at = 1;   // (no rooms answer yet: the Host lists anyway)
		if (srv_mounted && (!last || now - last >= 3000))
		{
			last = now;
			std::string list;
			if (http_get("/rooms?" + key + "&core=" + url_enc(srv_core.c_str()), &list, 1 << 18) && !dl_quit)
			{
				if (arc_lobby && !arc_indexed && any_arcade_room(list))
				{
					std::map<std::string, std::string> m;
					arc_index(getFullPath("_Arcade"), 0, &m);
					std::lock_guard<std::mutex> g(arc_mtx);
					arc_mras.swap(m);
					arc_indexed = true;
				}
				update_rooms(list);
				if (arc_menu) menu_join_update(list);
				if (arc_menu && !menu_host_at) menu_host_at = 1;   // (the Host lists next)
			}
		}
		if (arc_menu && menu_host_at && (menu_host_at == 1 || now - menu_host_at >= 30000))
		{
			menu_host_at = now;
			menu_host_update(key);
		}
		usleep(100000);
	}
	return nullptr;
}

// Main thread, at core load.
static bool in_rooms(const std::string &full);

static void server_games_start(const std::string &keep = "")
{
	arc_lobby = core_sys == SYS_ARCADE;
	if (arc_lobby)
	{
		// no server games; the folder survives the restart an MRA load causes
		np_dir = std::string(getFullPath("_Arcade")) + "/_Netplay";
		games_dir.clear();
		rooms_dir = np_dir;
		mkdir(np_dir.c_str(), 0755);
		srv_mounted = is_mount_point(np_dir) ||
		              !mount("tmpfs", np_dir.c_str(), "tmpfs", MS_NOSUID | MS_NODEV | MS_NOEXEC, "size=4m,mode=0755");
		if (!srv_mounted) post_message("Netplay: no RAM folder for the lobby");
		{
			std::lock_guard<std::mutex> g(lobby_mtx);
			room_files.clear();
			my_room.clear();
			// the room MRA just loaded (if it is one) stays until its session is over
			pinned_entry = in_rooms(keep) ? keep.substr(rooms_dir.size() + 1) : "";
			pinned_seq = 0;
		}
		dl_quit = false;
		dl_running = pthread_create(&dl_thread, nullptr, lobby_thread, nullptr) == 0;
		return;
	}
	games_root = getFullPath(user_io_get_core_path(nullptr, 0));
	index_path = std::string(getFullPath("netplay")) + "/index-" + core_name + ".txt";
	// before 2026-11-02 the server games had their own folder
	std::string old = games_root + "/_Netplay server";
	umount2(old.c_str(), MNT_DETACH);
	rmdir(old.c_str());

	np_dir = games_root + "/_Netplay";
	games_dir = np_dir + "/Server games";
	rooms_dir = np_dir + "/Rooms";
	// the core's games folder may not exist yet (a core never used before,
	// e.g. GAMEBOY2P): create the whole path
	for (size_t i = 1; i < games_root.size(); i++)
		if (games_root[i] == '/') mkdir(games_root.substr(0, i).c_str(), 0755);
	mkdir(games_root.c_str(), 0755);
	mkdir(np_dir.c_str(), 0755);
	umount2(np_dir.c_str(), MNT_DETACH);          // a RAM folder left over from a crash
	srv_mounted = !mount("tmpfs", np_dir.c_str(), "tmpfs", MS_NOSUID | MS_NODEV | MS_NOEXEC, "size=48m,mode=0755");
	if (!srv_mounted) post_message("Netplay: no RAM folder for the lobby");
	else { mkdir(games_dir.c_str(), 0755); mkdir(rooms_dir.c_str(), 0755); }
	{
		std::lock_guard<std::mutex> g(cat_mtx);
		catalog.clear();
		srv_games.clear();
	}
	{
		std::lock_guard<std::mutex> g(lobby_mtx);
		room_files.clear();
		pinned_entry.clear();
		my_room.clear();
	}
	copy_failed.clear();
	idx_gen = 0;             // FRONTIER
	idx_done_at = 0;
	name_listed = false;
	name_files.clear();
	name_md5.clear();
	dl_quit = false;
	dl_running = pthread_create(&dl_thread, nullptr, lobby_thread, nullptr) == 0;
}

static void server_games_stop()
{
	dl_quit = true;
	if (dl_running) pthread_join(dl_thread, nullptr);
	if (idx_running) pthread_join(idx_thread, nullptr);
	dl_running = idx_running = false;
	// arcade: the folder stays (an MRA from it is loaded after this, SPEC.md 12.5)
	if (srv_mounted && !arc_lobby) umount2(np_dir.c_str(), MNT_DETACH);   // the games and rooms are gone with it
	srv_mounted = false;
	arc_lobby = false;
	arc_menu = false;
}

// The netplay thread tells the lobby which room it hosts (not listed), and
// when the session it joined is over (its room may go).
static void lobby_host(const std::string &room)
{
	std::lock_guard<std::mutex> g(lobby_mtx);
	my_room = room;
}

static void lobby_unpin(uint32_t seq)
{
	std::lock_guard<std::mutex> g(lobby_mtx);
	if (pinned_seq == seq) pinned_entry.clear();
}

// A file loaded from Rooms/<entry>/: which room (main thread). The room stays
// (its folder is not removed) until the session for load seq is over.
static bool in_rooms(const std::string &full)
{
	return !rooms_dir.empty() && !full.compare(0, rooms_dir.size() + 1, rooms_dir + "/");
}

// The matchmaker (support/snes/bsx.cpp): the game file of a room
// in this core's _Netplay/Rooms, by the room's id. Loading it joins the room,
// as picking it in the OSD does. False when the lobby does not list the room.
// FRONTIER: nor while its game is not in the folder ("missing game"): the room
// is listed before the player's games are known. listed: the room is there.
static bool room_listed = false;
bool netplay_room_file(const std::string &room_id, std::string *path)
{
	room_listed = false;
	if (rooms_dir.empty() || room_id.empty()) return false;
	std::lock_guard<std::mutex> g(lobby_mtx);
	for (const auto &r : room_files)
	{
		if (r.second.id == room_id && !r.second.file1.empty())
		{
			std::string dir = rooms_dir + "/" + r.first + "/";
			room_listed = true;
			struct stat st;
			if (stat((dir + r.second.file1).c_str(), &st) || (!r.second.file2.empty() && stat((dir + r.second.file2).c_str(), &st))) return false;
			*path = dir + r.second.file1;
			return true;
		}
	}
	return false;
}

bool netplay_server_game(const std::string &md5, std::string *path)
{
	if (games_dir.empty() || md5.empty()) return false;
	std::lock_guard<std::mutex> g(cat_mtx);
	auto it = srv_games.find(md5);
	if (it == srv_games.end()) return false;
	*path = it->second;                               // srv_games holds the whole path
	struct stat st;
	return !stat(path->c_str(), &st) && S_ISREG(st.st_mode);
}

static const char *BSX_GO = "/tmp/np_bsx_go";

static const char *osd_netplay_bits();

void netplay_set_host()
{
	user_io_status_set(osd_netplay_bits(), 2);   // osd_modes[2]: Host
}

void netplay_set_off()
{
	user_io_status_set(osd_netplay_bits(), 1);   // osd_modes[1]: Off
}

bool netplay_start_core(const std::string &core, const std::string &kind, const std::string &id)
{
	const MenuSystem *ms = menu_system(core);
	if (!ms || (kind != "game" && kind != "room")) return false;
	for (char c : id) if (!isalnum((unsigned char)c)) return false;
	std::string best = newest_core(ms->rbf);
	if (best.empty()) return false;
	FILE *f = fopen(BSX_GO, "w");
	if (!f) return false;
	fprintf(f, "%s %s\n", kind.c_str(), id.c_str());
	fclose(f);
	printf("BS-X: starting %s for %s %s\n", best.c_str(), kind.c_str(), id.c_str());
	fpga_load_rbf(best.c_str());
	return true;
}

// The Main started with the core: the game or room the BS-X town asked for
// (BSX_GO, written before the core load, read after Main's restart) or the
// menu's Host or Join (menu_go, this Main), loaded once the lobby has it (the
// game downloaded, the room listed), as if picked in the OSD; given up after
// 30 s.
static int         go_state = 0;       // 0 not looked yet, 1 waiting, 2 done or nothing
static std::string go_kind, go_id;
static uint64_t    go_since = 0;

static void go_begin(const std::string &kind, const std::string &id)
{
	go_kind = kind;
	go_id = id;
	go_state = 1;
	go_since = now_ms();
	Info(kind == "room" ? "Joining the room..." : "Getting the game: you host it.\nOthers join in Netplay > Join.", 3000);
}

// the index a game loads at, as the OSD sends it: slot 1, and for Game Boy 2P
// the extension's number in bits 7:6 ("GBCGB BIN": .gbc 0, .gb 1, .bin 2)
static unsigned char go_index(const std::string &path)
{
	if (core_sys != SYS_GB2P) return 1;
	size_t dot = path.rfind('.');
	std::string e = dot == std::string::npos ? "" : lower(path.substr(dot));
	return (unsigned char)(1 | (e == ".gb" ? 1 : e == ".bin" ? 2 : 0) << 6);
}

static void bsx_go_poll()
{
	if (go_state == 2) return;
	if (go_state == 0)
	{
		go_state = 2;
		FILE *f = fopen(BSX_GO, "r");
		if (!f) return;
		char k[8] = {}, i[72] = {};
		bool got = fscanf(f, "%7s %71s", k, i) == 2;
		fclose(f);
		unlink(BSX_GO);
		if (got) go_begin(k, i);
		return;
	}
	std::string path;
	bool ok = go_kind == "room" ? netplay_room_file(go_id, &path) : netplay_server_game(go_id, &path);
	if (ok)
	{
		go_state = 2;
		printf("netplay: loading %s (%s)\n", path.c_str(), go_kind == "room" ? "join" : "host");
		if (go_kind == "game") netplay_set_host();
		else user_io_status_set(osd_netplay_bits(), 3);   // osd_modes[3]: Join (a room picked, whatever the OSD said)
		user_io_file_tx(path.c_str(), go_index(path), 1, 0, 0);   // (with its save, as the OSD loads it)
	}
	else if (go_kind == "room" && room_listed)
	{
		// FRONTIER: the room is there, its game not found yet: as long as the index of the player's games takes
		static uint64_t said = 0;
		uint64_t t = now_ms(), done = idx_done_at;
		go_since = t;
		if (done && t - done > 8000)
		{
			go_state = 2;
			post_message("Netplay: you don't have the game of this room");
		}
		else if (!done && t - said > 8000)
		{
			said = t;
			Info("Looking for the game\nin your files...", 4000);
		}
	}
	else if (now_ms() - go_since > 30000)
	{
		go_state = 2;
		Info(go_kind == "room" ? "That room is gone." : "The game did not come from the server.", 4000);
	}
}

// FRONTIER: a game of the player's own chosen in Frontier to host or to join
// with: NETPLAY_FRONTIER_GO ("host" or "join", then the game's path) is written
// before the netplay core is loaded. The OSD option is set here, before the
// core runs, and the game loaded a moment later as if picked in the OSD.
static std::string fe_go_path;
static uint64_t    fe_go_at = 0;

static void fe_go_start()
{
	fe_go_path.clear();
	FILE *f = fopen(NETPLAY_FRONTIER_GO, "r");
	if (!f) return;
	char mode[16] = {}, path[1024] = {};
	bool ok = fgets(mode, sizeof(mode), f) && fgets(path, sizeof(path), f);
	fclose(f);
	unlink(NETPLAY_FRONTIER_GO);
	mode[strcspn(mode, "\r\n")] = 0;
	path[strcspn(path, "\r\n")] = 0;
	if (!ok || !path[0] || (strcmp(mode, "host") && strcmp(mode, "join"))) return;
	user_io_status_set(osd_netplay_bits(), !strcmp(mode, "host") ? 2 : 3);
	// what a session needs, whatever the core's saved settings say (not saved)
	if (core_sys == SYS_NES)
	{
		uint32_t clear = user_io_status_get("[66:65]");
		if (clear != 1 && clear != 2) user_io_status_set("[66:65]", 1);   // RAM Clear $00
	}
	if (core_sys == SYS_GB2P) user_io_status_set("[6]", 0);      // the game in both Game Boys
	if (core_sys == SYS_GBA) user_io_status_set("[44]", 1);      // Link Port: Wireless Adapter
	if (core_sys == SYS_NEOGEO) user_io_status_set("[1]", 0);    // Console (AES)
	fe_go_path = path;
	fe_go_at = now_ms() + 2000;
	printf("netplay: from Frontier, %s %s\n", mode, path);
}

static void fe_go_poll()
{
	if (fe_go_path.empty() || now_ms() < fe_go_at) return;
	std::string path;
	path.swap(fe_go_path);
	if (!core_armed) return;
	user_io_store_filename(path.c_str());
	if (core_sys == SYS_NEOGEO) neogeo_romset_tx((char *)path.c_str(), 0);
	else user_io_file_tx(path.c_str(), go_index(path), 1, 0, 0);
}

// FRONTIER: netplay.ini changed in the settings: the menu's lobby again with it
void netplay_menu_restart()
{
	if (core_armed || thread_running || !is_menu()) return;
	server_games_stop();
	menu_tried = false;
}

static bool room_of(const std::string &full, uint32_t seq, RoomFile *out)
{
	if (!in_rooms(full)) return false;
	std::string rest = full.substr(rooms_dir.size() + 1);
	size_t slash = rest.find('/');
	if (slash == std::string::npos) return false;
	std::string entry = rest.substr(0, slash);
	std::lock_guard<std::mutex> g(lobby_mtx);
	auto r = room_files.find(entry);
	if (r == room_files.end()) return false;
	*out = r->second;
	pinned_entry = entry;
	pinned_seq = seq;
	return true;
}

// Arcade (SPEC.md 12): a core loaded from an MRA whose configuration string
// has the OSD option "O[127:126],Netplay,..." (the jtframe cores built with netplay)
// The core's configuration string item by item. user_io_get_confstr() gives
// NULL for an empty item as well as past the end, and jtframe strings have an
// empty item right after the core name ("JTBUBL;;DIP;..."), so an empty item
// does not end the scan; 16 in a row do.
template <typename F> static bool confstr_any(F f)
{
	for (int i = 0, empty = 0; i < 1024 && empty < 16; i++)
	{
		char *p = user_io_get_confstr(i);
		if (!p) { empty++; continue; }
		empty = 0;
		if (f(p)) return true;
	}
	return false;
}

static bool arcade_has_netplay()
{
	if (!is_arcade()) return false;
	return confstr_any([](const char *p) { return strstr(p, "[127:126]") && strstr(p, ",Netplay,"); });
}

// GBA with the wireless adapter on its link port (SPEC.md 13.1)
static bool gba_has_wireless()
{
	return confstr_any([](const char *p) { return strstr(p, "O[44],Link Port") != nullptr; });
}

// The loaded core: SYS_NES, SYS_SNES, SYS_GB2P, SYS_ARCADE, SYS_GBA, or -1 for one without netplay
// The Neo Geo netplay core: the OSD option "Netplay" (SPEC.md 14.2)
static bool neogeo_has_netplay()
{
	return confstr_any([](const char *p) { return strstr(p, ",Netplay,netplay.ini,") != nullptr; });
}

// ao486 with the network card and its OSD option "Netplay" (SPEC.md 15.4)
static bool ao486_has_netplay()
{
	return confstr_any([](const char *p) { return strstr(p, "O[70:69],Netplay,netplay.ini,") != nullptr; });
}

// NES, SNES and Game Boy 2P: the netplay core, not the upstream core of the
// same name (which has no OSD option "Netplay" and no mailbox): Main must not
// start netplay.ini's mode for it
static bool has_netplay_option(const char *bits)
{
	char want[32];
	snprintf(want, sizeof(want), "%s,Netplay,", bits);
	return confstr_any([&](const char *p) { return strstr(p, want) != nullptr; });
}

static int netplay_system()
{
	const char *n = user_io_get_core_name();
	if (!strcasecmp(n, "GBA") && gba_has_wireless()) return SYS_GBA;
	if (!strcasecmp(n, "NEOGEO") && neogeo_has_netplay()) return SYS_NEOGEO;
	if (!strcasecmp(n, "AO486") && ao486_has_netplay()) return SYS_AO486;
	if (!strcasecmp(n, "NES")) return has_netplay_option("[89:88]") ? SYS_NES : -1;
	if (!strcasecmp(n, "SNES")) return has_netplay_option("[59:58]") ? SYS_SNES : -1;
	if (!strcasecmp(n, "GAMEBOY2P")) return has_netplay_option("[47:46]") ? SYS_GB2P : -1;
	if (arcade_has_netplay()) return SYS_ARCADE;
	return -1;
}

// OSD "Netplay": 0 netplay.ini, 1 Off, 2 Host, 3 Join
static const char *osd_netplay_bits()
{
	switch (core_sys)
	{
	case SYS_SNES:   return "[59:58]";
	case SYS_GB2P:   return "[47:46]";
	case SYS_ARCADE: return "[127:126]";
	case SYS_GBA:    return "[46:45]";
	case SYS_NEOGEO: return "[46:45]";
	case SYS_AO486:  return "[70:69]";
	default:         return "[89:88]";
	}
}

// Arcade (SPEC.md 12.2), main thread only: the md5 of each ROM index as Main
// assembled it from the MRA, the MRA loaded, and the DIP switches.
static std::map<int, std::string> arc_roms;       // rom index -> md5 (16 bytes)
static bool        arc_pending = false;           // an MRA is being parsed
static std::string arc_xml;                       // the MRA the core holds, empty before one
static bool        arc_nvram = false;             // it has NVRAM (refused, SPEC.md 12.4)
static uint32_t    arc_osd_seen = 0;              // OSD Netplay when last looked at
static bool        dip_applied = false;           // the session's DIP switches replace the player's
static uint64_t    dip_own = 0;                   // the player's, while they are replaced
static uint64_t    dip_own_saved = 0;             // what their .dip file holds (sw->dip_saved), meanwhile
static uint32_t    dip_for = 0;                   // the session (load seq) they were applied for

// md5 over {index u8, md5[16]} of each ROM index, in index order
static void arcade_md5(uint8_t out[16])
{
	MD5Context ctx;
	MD5Init(&ctx);
	for (const auto &r : arc_roms)
	{
		uint8_t i = (uint8_t)r.first;
		MD5Update(&ctx, &i, 1);
		MD5Update(&ctx, (const unsigned char *)r.second.data(), 16);
	}
	MD5Final(out, &ctx);
}

static void dip_send(uint64_t v)
{
	sw_struct *sw = arcade_sw();
	if (sw->dip_cur == v) return;
	sw->dip_cur = v;
	arcade_sw_send();
}

// SNES (SPEC.md 10.2): 1 if the cartridge needs something that cannot be the
// same on both sides: MSU-1 (streamed from the SD card), BS-X, a real-time
// clock (S-RTC, SPC7110 with RTC), or the competition carts' timers.
static uint8_t snes_refused(const char *name)
{
	const char *dot = strrchr(name, '.');
	if (dot && !strcasecmp(dot, ".bs")) return 1;
	std::string msu = name;
	size_t d = msu.rfind('.');
	if (d != std::string::npos) msu.resize(d);
	msu += ".msu";
	if (FileExists(msu.c_str())) return 1;
	fileTYPE f = {};
	if (!FileOpen(&f, name, 1)) return 1;
	uint8_t t = snes_get_header(&f)[1];     // ROM type as the core gets it
	FileClose(&f);
	uint8_t chip = t >> 4, map = t & 0x0F;
	if (t == 0x30) return 1;                          // BS-X BIOS
	if (chip == 0x0 && (map & 0x08)) return 1;        // S-RTC
	if (chip == 0x0 && map == 3) return 1;            // LoROM with a BS-X slot
	if (chip == 0xD && (map & 0x08)) return 1;        // SPC7110 with RTC
	if (chip == 0xE || chip == 0xF) return 1;         // Campus Challenge '92, PowerFest '94
	return 0;
}

static void core_build(uint8_t out[16])
{
	memset(out, 0, 16);
	confstr_any([out](const char *p) {
		if (p[0] != 'V' || p[1] != ',') return false;
		strncpy((char *)out, p + 2, 16);
		return true;
	});
}

static bool md5_file(const char *path, uint8_t out[16], uint8_t *hdr, size_t hdr_len)
{
	FILE *f = fopen(getFullPath(path), "rb");
	if (!f) return false;
	MD5Context ctx;
	MD5Init(&ctx);
	uint8_t buf[16384];
	size_t n, total = 0;
	while ((n = fread(buf, 1, sizeof(buf), f)) > 0)
	{
		if (hdr && total == 0) memcpy(hdr, buf, n < hdr_len ? n : hdr_len);
		MD5Update(&ctx, buf, (unsigned)n);
		total += n;
	}
	fclose(f);
	MD5Final(out, &ctx);
	return true;
}

static void start_thread();

// Game Boy 2P (SPEC.md 11.4), main thread only: the pair of games the core
// holds, and the boot ROMs loaded since the core was (OSD index 4, 5, 6, or
// boot*.rom at core load, index 0 with any extension bits).
static std::string               gb_rom1, gb_rom2;
static unsigned char             gb_idx1 = 0, gb_idx2 = 0;
static std::map<unsigned char, std::string> gb_boot;   // index byte -> md5 (16 bytes)

// md5 over {index, md5[16]} of each boot ROM in index order; zeros for none
static void gb_boot_md5(uint8_t out[16])
{
	memset(out, 0, 16);
	if (gb_boot.empty()) return;
	MD5Context ctx;
	MD5Init(&ctx);
	for (const auto &b : gb_boot)
	{
		uint8_t i = b.first;
		MD5Update(&ctx, &i, 1);
		MD5Update(&ctx, (const unsigned char *)b.second.data(), 16);
	}
	MD5Final(out, &ctx);
}

// The cart RTC's time as the core gets it at core load: local time, computed
// as user_io's send_rtc(2) does for this core
static uint32_t local_unix_time()
{
	time_t t = time(nullptr);
	struct tm g;
	gmtime_r(&t, &g);
	return (uint32_t)(t + (t - mktime(&g)));
}

static void send_timestamp(uint32_t t)
{
	spi_uio_cmd_cont(UIO_TIMESTAMP);
	spi_w((uint16_t)t);
	spi_w((uint16_t)(t >> 16));
	DisableIO();
}

static bool has_ext(const std::string &name, const char *ext)
{
	size_t d = name.rfind('.');
	return d != std::string::npos && !strcasecmp(name.c_str() + d, ext);
}

// The OSD index byte the core gets for a game file: slot 1, extension number
// from "FS1,GBCGB BIN" (GBC 0, GB 1, BIN 2) in bits 7:6
static unsigned char gb_index(const std::string &name)
{
	return has_ext(name, ".gbc") ? 0x01 : has_ext(name, ".bin") ? 0x81 : 0x41;
}

static void begin_session(const char *name, unsigned char index, char opensave);

// ---------------------------------------------------------------------------
// Neo Geo (SPEC.md 14)

// The ROM set's identity: the program (P ROMs) and the Z80's ROM (M1) as the
// loader sends them to the core, by where they land, and the cart's
// configuration word (protection chips, wait states). The same game gives the
// same md5 from a Darksoft folder, a MAME zip or a .neo file; the sprites and
// the ADPCM samples decide no game timing and are left out.
static std::map<uint32_t, std::vector<uint8_t>> neo_rom;   // core address -> data
static bool neo_rom_md5(uint32_t config, uint8_t out[16])
{
	if (neo_rom.empty()) return false;
	MD5Context ctx;
	MD5Init(&ctx);
	uint32_t prog = 0;
	for (auto &c : neo_rom)
	{
		if (c.first >= 0x10000000 && !prog++) MD5Update(&ctx, (const uint8_t *)"M1", 2);   // the Z80's ROM after the program
		MD5Update(&ctx, c.second.data(), (unsigned)c.second.size());
	}
	uint8_t cf[4] = { (uint8_t)config, (uint8_t)(config >> 8), (uint8_t)(config >> 16), (uint8_t)(config >> 24) };
	MD5Update(&ctx, cf, 4);
	MD5Final(out, &ctx);
	neo_rom.clear();                      // up to 10 MB: not kept
	return true;
}

// The BIOS files the loader sends (neogeo_romset_tx): the system ROM it picks,
// sfix.sfix and 000-lo.lo, from the folder they are in (the ROM set's, or a
// folder above it).
static bool neogeo_bios_md5(const char *name, uint8_t out[16])
{
	std::string dir = getFullPath(name);
	for (int up = 0; up < 3; up++)
	{
		size_t sl = dir.rfind('/');
		if (sl == std::string::npos) return false;
		dir.resize(sl);
		struct stat st;
		if (!stat((dir + "/000-lo.lo").c_str(), &st)) break;
		if (up == 2) return false;
	}
	bool orig = user_io_status_get("[22]") & 1, mvs = user_io_status_get("[1]") & 1;
	struct stat st;
	std::string sys = (!orig && !stat((dir + "/uni-bios.rom").c_str(), &st)) ? "uni-bios.rom" : mvs ? "sp-s2.sp1" : "neo-epo.sp1";
	MD5Context ctx;
	MD5Init(&ctx);
	uint8_t buf[16384];
	for (const std::string &n : { sys, std::string("sfix.sfix"), std::string("000-lo.lo") })
	{
		MD5Update(&ctx, (const uint8_t *)n.c_str(), (unsigned)n.size() + 1);
		FILE *f = fopen((dir + "/" + n).c_str(), "rb");
		if (!f) continue;                   // the loader goes on without it, so does the md5
		size_t k;
		while ((k = fread(buf, 1, sizeof(buf), f)) > 0) MD5Update(&ctx, buf, (unsigned)k);
		fclose(f);
	}
	MD5Final(out, &ctx);
	return true;
}

// The ROM set to load once the core is up again: the core reload restarts
// Main, and DDR3 keeps what is in it. Behind the mailbox's rings: magic, the
// time (CLOCK_MONOTONIC ms, which a restart of Main keeps), the path. Taken
// only within 30 s, so nothing left over ever loads a game by itself.
constexpr uint32_t NEO_PEND = 0x3000;
constexpr uint64_t NEO_PEND_MAGIC = 0x31444E4550504E4EULL;   // "NNPPEND1"

static void neo_pending_put(const char *name)
{
	volatile uint8_t *m = (volatile uint8_t *)shmem_map(mailbox_phys(SYS_NEOGEO), MB_SIZE);
	if (!m) return;
	Mailbox mb { m };
	size_t n = strlen(name);
	if (n > MB_SIZE - NEO_PEND - 24) n = MB_SIZE - NEO_PEND - 24;
	for (size_t i = 0; i <= n; i++) m[NEO_PEND + 16 + i] = i < n ? (uint8_t)name[i] : 0;
	mb.wr(NEO_PEND + 8, now_ms());
	mb.wr(NEO_PEND, NEO_PEND_MAGIC);
	shmem_unmap((void *)m, MB_SIZE);
}

static std::string neo_pending_take()
{
	std::string r;
	volatile uint8_t *m = (volatile uint8_t *)shmem_map(mailbox_phys(SYS_NEOGEO), MB_SIZE);
	if (!m) return r;
	Mailbox mb { m };
	if (mb.rd(NEO_PEND) == NEO_PEND_MAGIC && now_ms() - mb.rd(NEO_PEND + 8) < 30000)
		for (size_t i = NEO_PEND + 16; i < MB_SIZE && m[i]; i++) r += (char)m[i];
	mb.wr(NEO_PEND, 0);
	shmem_unmap((void *)m, MB_SIZE);
	return r;
}

static Mode current_mode()
{
	static const Mode osd_modes[4] = { M_OFF, M_OFF, M_HOST, M_JOIN };
	uint32_t osd = user_io_status_get(osd_netplay_bits());
	return osd ? osd_modes[osd & 3] : cfg.mode;
}

// neogeo_loader, before a ROM set loads. A session needs a machine that has
// not run since the FPGA was loaded, armed before the load (SPEC.md 14.2):
// the first load after the core gets armed here; a later one loads the core
// again first, and the ROM set after it (true: the core is being loaded).
bool netplay_neogeo_before(const char *name, int cd_en)
{
	if (own_reload || !core_armed || core_sys != SYS_NEOGEO) return false;
	neo_rom.clear();
	bool ran = neo_ran;
	neo_ran = true;                         // the machine runs after this load, with or without a session
	if (cd_en || current_mode() == M_OFF) return false;
	if (ran)
	{
		// the core again, then this ROM set (netplay_start() finds it in DDR3)
		neo_pending_put(name);
		post_message("Netplay: loading the core again for a fresh start");
		netplay_stop();
		fpga_load_rbf(get_rbf_path());      // does not return on a MiSTer (Main restarts)
		return true;
	}
	if (!thread_running) start_thread();
	neo_armed = false;
	neo_prearm = true;
	for (uint64_t t = now_ms(); !neo_armed && now_ms() - t < 1000; ) usleep(1000);
	if (!neo_armed)
	{
		neo_prearm = false;
		post_message("Netplay: the core did not respond");
	}
	return false;
}

// neogeo_loader, a piece of ROM on its way to the core: the program (P1 at
// $200000, its second 512 KB at $280000, P2 at $300000 in the core's SDRAM) and
// M1 (kept apart, above them)
void netplay_neogeo_data(int index, uint32_t offset, const uint8_t *data, uint32_t len)
{
	if (!core_armed || core_sys != SYS_NEOGEO) return;
	uint32_t at = index == 4 ? 0x200000 : index == 5 ? 0x280000 : index == 6 ? 0x300000 : index == 9 ? 0x10000000 : 0;
	if (!at || !len) return;
	neo_rom[at + offset].assign(data, data + len);
}

// neogeo_loader, after the ROM set has loaded
static uint32_t neo_config = 0;
void netplay_neogeo_loaded(const char *name, int cd_en, uint32_t config)
{
	if (own_reload || !core_armed || core_sys != SYS_NEOGEO || cd_en || !neo_prearm) return;
	neo_config = config;
	begin_session(name, 1, 0);
}

// Arcade hooks from mra_loader.cpp (SPEC.md 12.2)
void netplay_note_arcade_rom(int index, const unsigned char *md5)
{
	if (!arc_pending) { arc_roms.clear(); arc_pending = true; }
	arc_roms[index] = std::string((const char *)md5, 16);
}

void netplay_note_arcade(const char *xml, int nvram)
{
	if (!arc_pending) arc_roms.clear();   // an MRA without any ROM data
	arc_pending = false;
	if (!core_armed || core_sys != SYS_ARCADE) return;
	arc_xml = xml;
	arc_nvram = nvram != 0;
	dip_applied = false;                 // arcade_send_rom() just sent the player's own
	arc_osd_seen = user_io_status_get(osd_netplay_bits());
	// the arcade lobby starts here, with the MRA known: one loaded from the
	// room folder keeps its file there (SPEC.md 12.5)
	if (cfg.server[0] && !dl_running) server_games_start(getFullPath(arc_xml.c_str()));
	begin_session(arc_xml.c_str(), 0, 0);
}

void netplay_note_dip(void)
{
	if (own_reload || arc_pending || !core_armed || core_sys != SYS_ARCADE || arc_xml.empty()) return;
	// the player changed a DIP switch: these are now theirs, and a session
	// starts again (a join gets the host's switches once more)
	if (dip_applied) arcade_sw()->dip_saved = dip_own_saved;   // the OSD saves them against the real file
	dip_applied = false;
	if (thread_running) begin_session(arc_xml.c_str(), 0, 0);
}

// Satellaview (SPEC 16.7): a BS-X game's save before the core mounts it
// (user_io_file_tx mounts the .sav after the load): the newest BIOS record
// among the BS-X saves Main has seen (netplay/bsx_saves.txt), so money and
// progress go with the player from game to game, and netplay.ini's name, so
// the BIOS has it and never asks; a missing or blank save with nothing to
// share gets the BIOS's new-player record, made from the BIOS file as the
// BIOS makes it. Nothing with bsx=off.
static void bsx_name_to_save(const char *rom)
{
	std::string path = getFullPath(rom);
	if (!bsx_rom_is_bsx(path)) return;
	Config c;
	load_config(&c);
	if (!strcasecmp(c.bsx, "off")) return;
	// the BIOS: the game itself, or bsx_bios.rom next to a .bs game or in the
	// core's games folder (where user_io_file_tx takes it from). A game in a
	// zip: Main may boot the zip's BIOS, which this cannot read: no new record.
	std::string bios = path, low = path;
	for (char &ch : low) ch = (char)tolower((unsigned char)ch);
	const char *ext = strrchr(path.c_str(), '.');
	if (low.find(".zip/") != std::string::npos) bios.clear();
	else if (ext && !strcasecmp(ext, ".bs"))
	{
		size_t slash = path.rfind('/');
		bios = (slash == std::string::npos ? std::string(".") : path.substr(0, slash)) + "/bsx_bios.rom";
		struct stat st;
		if (stat(bios.c_str(), &st)) bios = std::string(getFullPath(user_io_get_core_path(nullptr, 0))) + "/bsx_bios.rom";
	}
	// the name the server shows: the member card's (the server's answer: it
	// is theirs alone), else name=, else MiSTer-xxxx; the BIOS never asks
	std::string who;
	MemberServer ms = member_server(c);
	MemberLogin card;
	if (!ms.host.empty() && !member_cached(ms, &card).empty()) who = card.name;
	else
	{
		char n[17];
		snprintf(n, sizeof(n), "%s", c.name);
		if (!*n) default_name(n, sizeof(n));
		who = n;
	}
	char sav[1024];
	FileGenerateSavePath(rom, sav);
	std::string full = getFullPath(sav), list = std::string(getFullPath("netplay")) + "/bsx_saves.txt";
	std::string why, did = bsx_save_prepare(full, who.c_str(), bios, list, &why);
	printf("BS-X: the BIOS's save %s: %s\n", sav, did.empty() ? why.c_str() : did.c_str());
}

void netplay_note_file(const char *name, unsigned char index, char opensave)
{
	if (own_reload) return;
	// Satellaview: the BS-X BIOS's save gets netplay.ini's name (SPEC 16.7)
	if ((index & 0x3F) == 1 && opensave && netplay_system() == SYS_SNES) bsx_name_to_save(name);
	// Game Boy 2P boot ROMs: also the ones Main loads from <core>.f4-f6 before
	// netplay_start() (parse_config), so tracked before core_armed is set.
	if (netplay_system() == SYS_GB2P)
	{
		unsigned char slot = index & 0x3F;
		if (slot == 0 || (slot >= 4 && slot <= 6))
		{
			uint8_t d[16];
			if (md5_file(name, d, nullptr, 0)) gb_boot[index] = std::string((const char *)d, 16);
			else gb_boot.erase(index);
			// a session already set up compared the old ones: start it again
			if (core_armed && thread_running && !gb_rom1.empty())
			{
				char os;
				{
					std::lock_guard<std::mutex> g(info_mtx);
					os = rom_opensave;
				}
				begin_session(gb_rom2.c_str(), gb_idx2, os);
			}
			return;
		}
	}
	// High scores (score.cpp): a NES or SNES game in the game slot
	if ((index & 0x3F) == 1 && (netplay_system() == SYS_NES || netplay_system() == SYS_SNES))
	{
		Config c;
		load_config(&c);
		uint8_t d[16];
		char h[128] = {};
		uint16_t port = c.port;
		if (c.server[0]) split_hostport(c.server, c.port, h, sizeof(h), &port);
		MemberServer ms = member_server(c);   // (the card's key and name: one identity for the server)
		if (h[0] && md5_file(name, d, nullptr, 0)) score_start(d, h, port, ms.key, ms.name);
	}
	if (!core_armed || netplay_system() != core_sys) return;
	// Only the game slot (OSD index 1) starts a session. NES: index 0 is
	// boot0.rom, 2 the FDS BIOS, 3 a custom palette. SNES: 4 is an SPC file.
	// Game Boy 2P: 3 is a palette.
	if ((index & 0x3F) != 1) return;

	// Game Boy 2P: with "Rom for second GB" ([6]) Off the game goes into both
	// Game Boys, with it On only into gb2.
	if (core_sys == SYS_GB2P)
	{
		if (!user_io_status_get("[6]")) { gb_rom1 = name; gb_idx1 = index; }
		gb_rom2 = name;
		gb_idx2 = index;
	}
	begin_session(name, index, opensave);
}

// Arcade: the core's OSD "Join room" entry (jtframe, F9 with MRA files) lists
// the room folder inside the core, as the Load menu does for NES and SNES
// (SPEC.md 12.5). jtframe does nothing with download index 9; Main never sends it.
static const unsigned char ARC_ROOMS_INDEX = 9;

const char *netplay_rooms_dir(unsigned char index)
{
	if (!core_armed || core_sys != SYS_ARCADE || (index & 0x3F) != ARC_ROOMS_INDEX) return nullptr;
	if (!cfg.server[0])
	{
		post_message("Netplay: rooms need server= in netplay.ini");
		return "";
	}
	return "_Arcade/_Netplay";
}

bool netplay_take_file(const char *name, unsigned char index)
{
	if (own_reload || !core_armed || core_sys != SYS_ARCADE || (index & 0x3F) != ARC_ROOMS_INDEX) return false;
	std::string full = getFullPath(name), id;
	if (!cfg.server[0]) post_message("Netplay: rooms need server= in netplay.ini");
	else if (arc_xml.empty()) post_message("Netplay: load the game's MRA first");
	else if (user_io_status_get(osd_netplay_bits()) == 1) post_message("Netplay: the OSD says Netplay Off");
	else if (!in_rooms(full) || !arc_room_id(full, &id)) post_message("Netplay: pick a room from _Netplay");
	else begin_session(name, 0, 0);    // joins the room in the file; the core stays as it is
	return true;
}

// A game load (or, Game Boy 2P, a boot ROM load): a new session with the current game(s)
static void begin_session(const char *name_in, unsigned char index, char opensave)
{
	// a copy: name_in may point into gb_rom2, which this function changes
	std::string name_copy = name_in;
	const char *name = name_copy.c_str();

	// OSD "Netplay" (NES [89:88], SNES [59:58], Game Boy 2P [47:46], arcade [127:126])
	static const Mode osd_modes[4] = { M_OFF, M_OFF, M_HOST, M_JOIN };
	uint32_t osd = user_io_status_get(osd_netplay_bits());
	Mode mode = osd ? osd_modes[osd & 3] : cfg.mode;
	std::string room;
	if (cfg.server[0])
	{
		// a file from _Netplay/Rooms joins that room, unless the OSD says Off
		RoomFile rf;
		std::string full = getFullPath(name);
		uint32_t seq;
		{
			std::lock_guard<std::mutex> g(info_mtx);
			seq = rom_seq + 1;               // this load's rom_seq, below
		}
		std::string arc_id;
		if (core_sys == SYS_NEOGEO)
		{
			// ROM sets are folders or zips, not single files: no room folder
			if (mode == M_JOIN) room = "*";   // the oldest waiting room with this ROM set
		}
		else if (core_sys == SYS_ARCADE)
		{
			// an MRA from _Arcade/_Netplay joins the room written into it
			if (osd != 1 && in_rooms(full) && arc_room_id(full, &arc_id))
			{
				mode = M_JOIN;
				room = arc_id;
				std::lock_guard<std::mutex> g(lobby_mtx);
				pinned_entry = full.substr(rooms_dir.size() + 1);
				pinned_seq = seq;
			}
			else if (mode == M_JOIN) room = "*";  // the oldest waiting room with this ROM
		}
		else if (osd != 1 && room_of(full, seq, &rf))
		{
			mode = M_JOIN;
			room = rf.id;
			// Game Boy 2P: whichever file was loaded, the session plays the room's pair
			if (core_sys == SYS_GB2P)
			{
				std::string dir = name_copy.substr(0, name_copy.rfind('/') + 1);
				const std::string &f2 = rf.file2.empty() ? rf.file1 : rf.file2;
				gb_rom1 = dir + rf.file1;
				gb_rom2 = dir + f2;
				gb_idx1 = gb_index(rf.file1);
				gb_idx2 = gb_index(f2);
			}
		}
		else if (osd != 1 && in_rooms(full))
		{
			post_message("Netplay: that room is gone");
			mode = M_OFF;
		}
		else if (mode == M_JOIN) room = "*";      // the oldest waiting room with this game
	}
	if (core_sys == SYS_GB2P && gb_rom1.empty() && mode != M_OFF)
	{
		post_message("Netplay: load game 1 with Rom for second GB Off");
		mode = M_OFF;
	}
	if (mode == M_OFF && !thread_running) return;   // nothing to stop, nothing to start

	LocalInfo li {};
	li.system = core_sys;
	uint8_t hdr[16] = {};
	if (core_sys == SYS_GB2P && !gb_rom1.empty())
	{
		bool ok1 = md5_file(gb_rom1.c_str(), li.rom_md5, nullptr, 0);
		if (ok1 && gb_rom2 == gb_rom1) memcpy(li.rom2_md5, li.rom_md5, 16);
		else if (!ok1 || !md5_file(gb_rom2.c_str(), li.rom2_md5, nullptr, 0))
		{
			// e.g. game 1 was in a room folder that is gone by now
			post_message(ok1 ? "Netplay: cannot read game 2" : "Netplay: cannot read game 1, load it again");
			if (!ok1) gb_rom1.clear();
			return;
		}
	}
	else if (core_sys == SYS_NEOGEO)
	{
		if (!neo_rom_md5(neo_config, li.rom_md5) || !neogeo_bios_md5(name, li.boot_md5))
		{
			post_message("Netplay: cannot read the ROM set or the BIOS");
			neo_prearm = false;
			return;
		}
	}
	else if (core_sys == SYS_ARCADE)
	{
		// no file to read: the ROM as Main assembled it from the MRA (SPEC.md 12.2)
		arcade_md5(li.rom_md5);
		// the player's own: switches still applied from a join session are not theirs
		li.dip = dip_applied ? dip_own : arcade_sw()->dip_cur;
	}
	else if (!md5_file(name, li.rom_md5, hdr, sizeof(hdr))) return;
	if (core_sys != SYS_GB2P) memcpy(li.rom2_md5, li.rom_md5, 16);
	if (cfg.server[0] && core_sys != SYS_ARCADE && core_sys != SYS_GBA && core_sys != SYS_NEOGEO)    // arcade and Neo Geo games never come from the server; GBA: each its own game
	{
		std::lock_guard<std::mutex> g(cat_mtx);
		// only for a session that starts: with Off this load just stops the one still running
		if (mode != M_OFF && !catalog.empty() && (!catalog.count(md5_hex(li.rom_md5)) || !catalog.count(md5_hex(li.rom2_md5))))
			post_message("Netplay: not the server's version of this game");
	}
	const char *dot = strrchr(name, '.');
	if (core_sys == SYS_SNES) li.rom_region = snes_refused(name);
	else if (core_sys == SYS_GB2P) li.rom_region = has_ext(gb_rom1, ".bin") || has_ext(gb_rom2, ".bin");   // MegaDuck
	else if (core_sys == SYS_ARCADE) li.rom_region = arc_nvram;
	else if (core_sys == SYS_NEOGEO) li.rom_region = 0;      // a cartridge (CDs never get here)
	else li.rom_region = rom_region_from_header(hdr, sizeof(hdr), dot ? dot + 1 : "");
	core_build(li.core_build);

	// .sav next to the other saves, same base name (Game Boy 2P: of the last
	// game loaded, gb2's, as the core mounts it)
	const char *savname = core_sys == SYS_GB2P && !gb_rom2.empty() ? gb_rom2.c_str() : name;
	const char *base = strrchr(savname, '/');
	std::string sav = std::string("saves/") + core_name + "/" + (base ? base + 1 : savname);
	size_t d = sav.rfind('.');
	if (d != std::string::npos) sav.resize(d);
	sav += ".sav";
	// Neo Geo: the memory card is unplugged in a session (SPEC.md 14.2)
	if (core_sys == SYS_ARCADE || core_sys == SYS_NEOGEO || !md5_file(sav.c_str(), li.sav_md5, nullptr, 0)) memset(li.sav_md5, 0, 16);

	if (core_sys == SYS_GB2P)
	{
		li.gb.ext1       = gb_idx1 >> 6;
		li.gb.ext2       = gb_idx2 >> 6;
		gb_boot_md5(li.boot_md5);
		li.rtc_time = local_unix_time();
	}
	read_settings(li);

	{
		std::lock_guard<std::mutex> g(info_mtx);
		rom_info = li;
		rom_path = core_sys == SYS_GB2P ? gb_rom1 : name;
		rom_index = core_sys == SYS_GB2P ? gb_idx1 : index;
		rom2_path = core_sys == SYS_GB2P ? gb_rom2 : name;
		rom2_index = core_sys == SYS_GB2P ? gb_idx2 : index;
		rom_opensave = opensave;
		rom_mode = mode;
		rom_room = room;
		char rp[512];
		recording_path(rp, sizeof(rp), cfg.file, name);
		rom_rec = getFullPath(rp);
		rom_seq++;
	}
	if (!thread_running) start_thread();   // it sees rom_seq != 0 and starts the session
}

// The OSD bits that change emulation (SPEC.md 8, 10.4, 11.5, 14), as the
// session packs them; the field list is kept once for reading (here) and
// setting (take_poll).
struct SettingBit { System sys; const char *opt; };
static const SettingBit SETTING_BITS[] = {
	// NES (Settings, in pack_settings order)
	{ SYS_NES, "[72:70]" }, { SYS_NES, "[66:65]" }, { SYS_NES, "[64]" }, { SYS_NES, "[25]" },
	{ SYS_NES, "[28:27]" }, { SYS_NES, "[68:67]" }, { SYS_NES, "[69]" },
	// SNES
	{ SYS_SNES, "[15:14]" }, { SYS_SNES, "[3:1]" }, { SYS_SNES, "[16]" }, { SYS_SNES, "[30]" },
	{ SYS_SNES, "[22:21]" }, { SYS_SNES, "[45:44]" }, { SYS_SNES, "[46]" }, { SYS_SNES, "[31]" },
	// Game Boy 2P (not the games' extensions)
	{ SYS_GB2P, "[15:14]" }, { SYS_GB2P, "[41:39]" }, { SYS_GB2P, "[44]" }, { SYS_GB2P, "[37]" },
	{ SYS_GB2P, "[42]" }, { SYS_GB2P, "[43]" }, { SYS_GB2P, "[11]" },
};

// The settings fields of a system as values, in SETTING_BITS order.
static std::vector<uint32_t> setting_values(const LocalInfo &li)
{
	switch (core_sys)
	{
	case SYS_NES: { const Settings &s = li.settings; return { s.sys_type, s.ram_clear, s.ppu_reset, s.extra_spr, s.mask_edges, s.overscan, s.debug_dots }; }
	case SYS_SNES: { const SnesSettings &s = li.snes; return { s.region, s.header, s.blend_off, s.aclk, s.wram, s.aram, s.gsu_slowrom, s.sufami_swap }; }
	case SYS_GB2P: { const GbSettings &s = li.gb; return { s.system, s.mapper, s.extra_spr, s.gba_mode, s.fast_boot, s.audio_mode, s.dupe_save }; }
	default: return {};
	}
}

// read_settings: the OSD's settings into li (main thread: they come over SPI).
static void read_settings(LocalInfo &li)
{
	if (core_sys == SYS_GB2P)
	{
		li.gb.system     = (uint8_t)user_io_status_get("[15:14]");
		li.gb.mapper     = (uint8_t)user_io_status_get("[41:39]");
		li.gb.extra_spr  = (uint8_t)user_io_status_get("[44]");
		li.gb.gba_mode   = (uint8_t)user_io_status_get("[37]");
		li.gb.fast_boot  = (uint8_t)user_io_status_get("[42]");
		li.gb.audio_mode = (uint8_t)user_io_status_get("[43]");
		li.gb.dupe_save  = (uint8_t)user_io_status_get("[11]");
	}
	if (core_sys == SYS_NEOGEO)
	{
		li.neo.sys_type  = (uint8_t)user_io_status_get("[1]");
		li.neo.video     = (uint8_t)user_io_status_get("[3]");
		li.neo.bios_orig = (uint8_t)user_io_status_get("[22]");
		li.neo.dips      = (uint8_t)user_io_status_get("[9:7]");
	}
	if (core_sys == SYS_SNES)
	{
		li.snes.region      = (uint8_t)user_io_status_get("[15:14]");
		li.snes.header      = (uint8_t)user_io_status_get("[3:1]");
		li.snes.blend_off   = (uint8_t)user_io_status_get("[16]");
		li.snes.aclk        = (uint8_t)user_io_status_get("[30]");
		li.snes.wram        = (uint8_t)user_io_status_get("[22:21]");
		li.snes.aram        = (uint8_t)user_io_status_get("[45:44]");
		li.snes.gsu_slowrom = (uint8_t)user_io_status_get("[46]");
		li.snes.sufami_swap = (uint8_t)user_io_status_get("[31]");
	}
	li.settings.sys_type   = (uint8_t)user_io_status_get("[72:70]");
	li.settings.ram_clear  = (uint8_t)user_io_status_get("[66:65]");
	li.settings.ppu_reset  = (uint8_t)user_io_status_get("[64]");
	li.settings.extra_spr  = (uint8_t)user_io_status_get("[25]");
	li.settings.mask_edges = (uint8_t)user_io_status_get("[28:27]");
	li.settings.overscan   = (uint8_t)user_io_status_get("[68:67]");
	li.settings.cheats_off = (uint8_t)user_io_status_get("[20]");
	li.settings.debug_dots = (uint8_t)user_io_status_get("[69]");
}

// take_poll (main thread): the host refused the join's settings and sent its
// own (Session::host_settings): the OSD takes them, as if picked there, and
// the same game's session starts again (a new rom_seq: the same mode, room
// and files; its ROM reload brings them into the core). Once per game
// loaded: a host that still refuses ends it.
static void take_poll()
{
	uint32_t v, seq;
	LocalInfo li;
	{
		std::lock_guard<std::mutex> g(info_mtx);
		if (!take_want) return;
		take_want = false;
		v = take_value;
		seq = take_for;
		li = rom_info;
		if (seq != rom_seq) return;           // another game came meanwhile
	}
	LocalInfo want = li;
	if (core_sys == SYS_NES) unpack_settings(v, &want.settings);
	else if (core_sys == SYS_SNES) unpack_settings(v, &want.snes);
	else if (core_sys == SYS_GB2P)
	{
		GbSettings g;
		unpack_settings(v, &g);
		g.ext1 = li.gb.ext1;                   // (the files' own: never set)
		g.ext2 = li.gb.ext2;
		want.gb = g;
	}
	if (seq == took_seq || (core_sys != SYS_NES && core_sys != SYS_SNES && core_sys != SYS_GB2P))
	{
		// refused again after taking them: the thread leaves the room
		post_message("Netplay: host refused: Different core settings");
		std::lock_guard<std::mutex> g(info_mtx);
		take_no = seq;
		return;
	}
	std::vector<uint32_t> have = setting_values(li), to = setting_values(want);
	size_t k = 0;
	for (const SettingBit &b : SETTING_BITS)
	{
		if (b.sys != core_sys) continue;
		if (k < have.size() && have[k] != to[k])
		{
			// (in netplay.log too: on the OSD the next messages may push it out)
			char line[96];
			snprintf(line, sizeof(line), "Netplay: took the host's setting %s = %u (was %u)", b.opt, to[k], have[k]);
			printf("%s\n", line);
			log_line(line);
			user_io_status_set(b.opt, to[k]);
		}
		k++;
	}
	std::lock_guard<std::mutex> g(info_mtx);
	if (seq != rom_seq) return;
	read_settings(rom_info);
	rom_seq++;
	took_seq = rom_seq;
}

// menu_go (core load): the core came from an MGL in the menu's Host or Join
// (menu_folders_start): its game to get and host, or its room to join, for
// bsx_go_poll as the BS-X town leaves them.
static void menu_go()
{
	const char *p = get_rbf_path();
	std::string path = p ? p : "", base = std::string(getRootDir()) + "/_Netplay/";
	if (path.size() < 4 || strcasecmp(path.c_str() + path.size() - 4, ".mgl")) return;
	if (path.compare(0, base.size() + 6, base + "_Host/") && path.compare(0, base.size() + 6, base + "_Join/")) return;
	std::string text;
	if (FILE *f = fopen(path.c_str(), "rb"))
	{
		char b[2048];
		size_t n = fread(b, 1, sizeof(b), f);
		fclose(f);
		text.assign(b, n);
	}
	std::string kind, id;
	if (!mgl_netplay(text, &kind, &id)) return;
	printf("netplay: from the menu, %s %s\n", kind.c_str(), id.c_str());
	unlink(BSX_GO);                     // (one the town left behind is not this pick)
	go_begin(kind, id);
}

static void start_thread()
{
	quit = false;
	reload_req = false;
	reload_done = false;
	void *(*fn)(void *) = core_sys == SYS_GBA ? gba_wireless_thread : core_sys == SYS_AO486 ? lan_thread : netplay_thread;
	if (pthread_create(&thread, nullptr, fn, nullptr) == 0) thread_running = true;
	else printf("netplay: cannot start thread\n");
}

// A core was loaded. netplay.ini is optional: without it the OSD "Netplay"
// option can still host (port 7845, delay 2); Join needs its peer=.
void netplay_start(void)
{
	// FRONTIER: only with the netplay core; the normal ao486 has no card, its DDR3 is not touched
	if (is_x86() && ao486_has_netplay()) ne2000_start();      // ao486's network card: the window before the core leaves reset (SPEC 15)
	int sys = netplay_system();
	if (thread_running || sys < 0) return;
	core_sys = (System)sys;
	cfg = Config();
	load_config(&cfg);
	core_name = user_io_get_core_name();
	// arcade: the core's own name (the OSD's title, "JTBUBL"), the same for every
	// MRA; core_name is the MRA's set name, which differs per version of a game
	srv_core = core_sys == SYS_GB2P ? "GB2P" : core_sys == SYS_ARCADE ? user_io_get_core_name(1) : core_name;
	gb_rom1.clear(); gb_rom2.clear();   // gb_boot already holds the boot ROMs of this core load
	arc_xml.clear(); arc_roms.clear(); arc_pending = false; dip_applied = false;
	core_armed = true;
	// the member card (member.cpp, SPEC.md 7, Members): one thread logs in and
	// renews for every core; the REG, the scores and BS-X read the ticket
	if (cfg.server[0]) member_start(member_server(cfg), [](const std::string &m) { post_message(m.c_str()); });
	// arcade: no games from the server, no room folder (the games are MRA files, SPEC.md 12.5);
	// Neo Geo: none either (ROM sets are folders and zips, SPEC.md 14)
	if (cfg.server[0] && core_sys != SYS_ARCADE && core_sys != SYS_NEOGEO && core_sys != SYS_AO486) server_games_start();
	// started from the menu's Host or Join: that game or room (bsx_go_poll)
	if (cfg.server[0]) menu_go();
	fe_go_start();   // FRONTIER
	// Neo Geo: the core was loaded again for a session; its ROM set follows (netplay_poll)
	neo_ran = false;
	neo_prearm = false;
	if (core_sys == SYS_NEOGEO) neo_pending = neo_pending_take();
	// GBA: the adapter answers the game from the start, paired or not (SPEC.md 13.4)
	if (core_sys == SYS_GBA && !thread_running) start_thread();
	// ao486: the room follows the OSD from the start (netplay_poll), no game load;
	// the thread starts from Off, whatever an earlier core left in rom_mode
	ao486_mode = M_OFF;
	ao486_choice = M_OFF;
	if (core_sys == SYS_AO486)
	{
		{
			std::lock_guard<std::mutex> g(info_mtx);
			rom_mode = M_OFF;
			rom_room.clear();
			rom_seq++;
		}
		if (!thread_running) start_thread();
	}
}

void netplay_stop(void)
{
	ne2000_stop();
	score_stop();
	core_armed = false;
	gb_boot.clear();                    // the next core starts without them
	arc_xml.clear();
	dip_applied = false;                // the next MRA reads its own DIP switches
	member_stop();
	server_games_stop();
	if (!thread_running) return;
	quit = true;
	pthread_join(thread, nullptr);
	thread_running = false;
}

void netplay_poll(void)
{
	ne2000_poll();
	score_poll();
	bsx_go_poll();
	fe_go_poll();   // FRONTIER
	take_poll();
	// The main menu keeps the arcade rooms in _Arcade/_Netplay up to date
	// (SPEC.md 12.5), so a player sees them before loading any MRA. Loading
	// one stops it (netplay_stop() on the core change; the folder stays).
	if (!core_armed && !thread_running && !menu_tried && is_menu())
	{
		menu_tried = true;
		cfg = Config();
		load_config(&cfg);
		if (cfg.server[0])
		{
			core_sys = SYS_ARCADE;
			core_name.clear();
			srv_core.clear();                // /rooms without core: all of them, the arcade ones kept
			arc_menu = true;
			notify_on = cfg.notify;
			menu_folders_start();            // Netplay > Host and Join
			server_games_start();
		}
		else menu_folders_drop();
	}
	if (!thread_running && !core_armed) return;   // lobby messages come before any session

	// update_all brought a newer MiSTer_online (SPEC.md 1.2, Updates): said
	// once a start, where the messages show (the size first: cheap)
	// FRONTIER: never here, netplay_on would replace Frontier with that binary
	static bool online_checked = true;
	if (!online_checked)
	{
		online_checked = true;
		char self[1024];
		ssize_t n = readlink("/proc/self/exe", self, sizeof(self) - 1);
		if (n > 0)
		{
			self[n] = 0;
			std::string note = online_note(self, getRootDir());
			if (!note.empty())
			{
				printf("%s\n", note.c_str());
				post_message(note.c_str());
			}
		}
	}

	// ao486: the network card is in a room while Netplay is Host or Join and the
	// card is on (SPEC.md 15.4); a change goes to the thread as a new rom_seq
	if (core_armed && core_sys == SYS_AO486)
	{
		// Stepping from Off to Join passes Host: the choice counts once the OSD
		// is closed, or after it has stood for 1.5 s with the OSD open (as arcade)
		static int pend = -1;
		static uint64_t pend_t = 0;
		Mode m = current_mode();
		if (m != M_HOST && m != M_JOIN) m = M_OFF;
		if (m == ao486_choice) pend = -1;
		else
		{
			uint64_t t = now_ms();
			if ((int)m != pend) { pend = (int)m; pend_t = t; }
			if (!user_io_osd_is_visible() || t - pend_t >= 1500)
			{
				pend = -1;
				ao486_choice = m;
				// Host or Join with Network Off: the card is turned on, once, when
				// the choice counts (one setting instead of two). Network turned
				// Off by hand afterwards stays off, and the room with it.
				if (m != M_OFF && !user_io_status_get("[66]"))
				{
					user_io_status_set("[66]", 1);
					Info("Netplay: network card on.\nReset the PC (OSD Reset)\nso DOS finds it.", 4000);
				}
			}
		}
		Mode eff = user_io_status_get("[66]") ? ao486_choice : M_OFF;
		if (eff != ao486_mode)
		{
			ao486_mode = eff;
			ne2000_room(eff != M_OFF);
			std::lock_guard<std::mutex> g(info_mtx);
			rom_mode = eff;
			rom_room.clear();
			rom_seq++;
		}
	}

	// Neo Geo: the ROM set the core was loaded again for (SPEC.md 14.2)
	if (core_armed && core_sys == SYS_NEOGEO && !neo_pending.empty())
	{
		std::string p = neo_pending;
		neo_pending.clear();
		neogeo_romset_tx((char *)p.c_str(), 0);
	}

	// Arcade: there is no game load to start a session after the MRA, so a
	// change of the OSD option starts (or stops) one (SPEC.md 12.2)
	if (core_armed && core_sys == SYS_ARCADE && !arc_xml.empty())
	{
		// Stepping through Off, Host, Join in the OSD must not start and stop
		// sessions: the choice counts once the OSD is closed, or after it has
		// stood for 1.5 s with the OSD open.
		static uint32_t pend = ~0u;
		static uint64_t pend_t = 0;
		uint32_t o = user_io_status_get(osd_netplay_bits());
		if (o == arc_osd_seen) pend = ~0u;
		else
		{
			uint64_t t = now_ms();
			if (o != pend) { pend = o; pend_t = t; }
			if (!user_io_osd_is_visible() || t - pend_t >= 1500)
			{
				arc_osd_seen = o;
				pend = ~0u;
				begin_session(arc_xml.c_str(), 0, 0);
			}
		}
	}

	if (reload_req)
	{
		std::string path, path2;
		unsigned char index, index2;
		char opensave;
		{
			std::lock_guard<std::mutex> g(info_mtx);
			path = rom_path;
			index = rom_index;
			path2 = rom2_path;
			index2 = rom2_index;
			opensave = rom_opensave;
		}
		own_reload = true;                 // keep netplay_note_file from starting a new session
		if (core_sys == SYS_NEOGEO)
		{
			// nothing: the machine has been held in reset since before the
			// ROM set loaded, and starts when the session does (SPEC.md 14.2)
		}
		else if (core_sys == SYS_ARCADE)
		{
			// SPEC.md 12.4: no ROM load (the core clears its RAM itself while
			// armed); the session's DIP switches, the host's, go in instead
			// sent, not saved: the OSD's save compares against dip_saved
			uint32_t live = dip_live;
			uint64_t d = reload_dip;
			sw_struct *sw = arcade_sw();
			if (live && sw->dip_cur != d)    // 0: that session is over already
			{
				if (!dip_applied) { dip_own = sw->dip_cur; dip_own_saved = sw->dip_saved; dip_applied = true; }
				dip_send(d);
				sw->dip_saved = d;
			}
			if (dip_applied) dip_for = live;
		}
		else if (core_sys == SYS_GB2P)
		{
			// SPEC.md 11.2, 11.4: the host's clock for the cart RTC before the
			// .sav loads; game 1 into both Game Boys, then game 2 into gb2, the
			// .sav of the last one mounted; "Rom for second GB" as it was.
			send_timestamp(reload_rtc);
			uint32_t second = user_io_status_get("[6]");
			bool two = path2 != path;
			user_io_status_set("[6]", 0);
			user_io_file_tx(path.c_str(), index, two ? 0 : opensave);
			if (two)
			{
				user_io_status_set("[6]", 1);
				user_io_file_tx(path2.c_str(), index2, opensave);
			}
			user_io_status_set("[6]", second);
		}
		// same opensave as the user's load, so the .sav is mounted and loaded again
		else user_io_file_tx(path.c_str(), index, opensave);
		own_reload = false;
		reload_done = true;                // before clearing the request, so the
		reload_req = false;                // thread never sees both false and asks again
	}

	// Arcade: the session the DIP switches were applied for is over, the
	// player's own come back, and their .dip file is what it was (SPEC.md 12.4)
	if (dip_applied && dip_live != dip_for)
	{
		own_reload = true;
		dip_send(dip_own);
		own_reload = false;
		arcade_sw()->dip_saved = dip_own_saved;
		dip_applied = false;
	}

	// one message at a time, each at least 1.5 s, so none is overwritten unseen
	static uint64_t t_shown = 0;
	char text[96];
	bool show = false;
	uint64_t now = now_ms();
	// a server whose TLS certificate is not the one kept (http_req.h)
	static uint64_t t_tls = 0;
	if (now - t_tls >= 1000)
	{
		t_tls = now;
		std::string tm = http_tls_message();
		if (!tm.empty()) post_message(tm.c_str());
	}
	if (now - t_shown >= 1500)
	{
		std::lock_guard<std::mutex> g(msg_mtx);
		if (!msg_queue.empty())
		{
			snprintf(text, sizeof(text), "%s", msg_queue.front().c_str());
			msg_queue.pop_front();
			show = true;
			t_shown = now;
		}
	}
	// diagnostics lines (log_line) go to the file only
	{
		std::deque<std::string> lines;
		{
			std::lock_guard<std::mutex> g(msg_mtx);
			lines.swap(log_queue);
		}
		if (!lines.empty())
		{
			std::string log = getFullPath("netplay");
			mkdir(log.c_str(), 0777);
			log += "/netplay.log";
			if (FILE *f = fopen(log.c_str(), "a"))
			{
				time_t t = time(nullptr);
				char ts[32];
				strftime(ts, sizeof(ts), "%Y-%m-%d %H:%M:%S", localtime(&t));
				for (const std::string &l : lines) fprintf(f, "%s %s\n", ts, l.c_str());
				fclose(f);
			}
		}
	}
	if (show)
	{
		printf("%s\n", text);
		if (is_menu() && frontier_enabled()) frontier_notice(text);   // FRONTIER
		else Info(text, 3000);
		// Same text in a file, so a test run can be checked without looking at the TV.
		std::string log = getFullPath("netplay");
		mkdir(log.c_str(), 0777);
		log += "/netplay.log";
		if (FILE *f = fopen(log.c_str(), "a"))
		{
			time_t t = time(nullptr);
			char ts[32];
			strftime(ts, sizeof(ts), "%Y-%m-%d %H:%M:%S", localtime(&t));
			fprintf(f, "%s %s\n", ts, text);
			fclose(f);
		}
	}
}
