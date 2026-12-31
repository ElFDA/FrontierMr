// A small HTTP/1.0 client for Main's own threads, with TLS to the netplay
// server: see http_req.h.
#include "http_req.h"

#include <bearssl.h>
#include <ctype.h>
#include <errno.h>
#include <netdb.h>
#include <netinet/in.h>
#include <poll.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

#include <map>
#include <memory>
#include <mutex>

std::string http_url_enc(const std::string &in)
{
	std::string out;
	for (unsigned char c : in)
	{
		if (isalnum(c) || strchr("-_.~", c)) out += (char)c;
		else { char h[4]; snprintf(h, sizeof(h), "%%%02X", c); out += h; }
	}
	return out;
}

static bool wait_fd(int fd, short ev, int ms, const std::function<bool()> &stop)
{
	for (int t = 0; t < ms; t += 200)
	{
		if (stop && stop()) return false;
		pollfd pf { fd, ev, 0 };
		int r = poll(&pf, 1, 200);
		if (r > 0) return true;
		if (r < 0 && errno != EINTR) return false;
	}
	return false;
}

static uint64_t mono_ms()
{
	timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (uint64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

// ---------------------------------------------------------------------------
// What is kept per server: its TLS fingerprint, whether it answered plain
// HTTP, its address

namespace {

std::mutex mu;                                  // the maps below (never held over a file or the network)
std::mutex file_mu;                             // servers.txt being written
std::string pins_file;                          // "": kept in memory only
std::map<std::string, std::string> pins;        // "host:port" -> fingerprint (64 hex digits)
std::string ini_hp, ini_pin;                    // netplay.ini's server_pin=, for its server
std::map<std::string, uint64_t> plain_until;    // answered plain HTTP: TLS asked again after this
std::map<std::string, std::pair<sockaddr_in, uint64_t>> dns;   // looked up, until
std::string note;                               // http_tls_message's, once

const uint64_t PLAIN_AGAIN = 30 * 60 * 1000;
const int HANDSHAKE_WAIT = 3000;   // ms without a byte while meeting a server not yet known over TLS
const uint64_t DNS_KEEP = 5 * 60 * 1000;
const uint64_t REQUEST_MAX = 60 * 1000;   // a whole request (the radio: until its stream starts)
const char *const BAD_PIN = "!";           // a server_pin= that is not a fingerprint: nothing matches it

std::string hostport(const std::string &host, uint16_t port) { return host + ":" + std::to_string(port); }

// 64 hex digits in lower case (spaces and colons dropped), "" if it is not one
std::string clean_print(const std::string &in)
{
	std::string out;
	for (char c : in)
	{
		if (c == ' ' || c == ':' || c == '\t') continue;
		if (!isxdigit((unsigned char)c)) return "";
		out += (char)tolower((unsigned char)c);
	}
	return out.size() == 64 ? out : "";
}

// a pins file's lines (outside mu)
std::map<std::string, std::string> load_pins(const std::string &file)
{
	std::map<std::string, std::string> out;
	FILE *f = file.empty() ? nullptr : fopen(file.c_str(), "r");
	if (!f) return out;
	char line[300];
	while (fgets(line, sizeof(line), f))
	{
		char hp[200], fp[100];
		if (line[0] == '#' || sscanf(line, "%199s %99s", hp, fp) != 2) continue;
		std::string c = clean_print(fp);
		if (!c.empty() && !out.count(hp)) out[hp] = c;
	}
	fclose(f);
	return out;
}

// the pins file anew from a copy of the map (outside mu; one writer at a
// time); a write that fails leaves the old file
void save_pins(const std::string &file, const std::map<std::string, std::string> &all)
{
	if (file.empty()) return;
	std::lock_guard<std::mutex> g(file_mu);
	std::string tmp = file + ".new";
	FILE *f = fopen(tmp.c_str(), "w");
	if (!f) return;
	fprintf(f, "# The netplay servers' TLS certificates, kept the first time Main met each\n"
	           "# (SPEC.md 7, Encryption). Remove a server's line only if you trust its new one.\n");
	for (auto &p : all) fprintf(f, "%s %s\n", p.first.c_str(), p.second.c_str());
	bool ok = !ferror(f) && !fflush(f) && !fsync(fileno(f));
	if (fclose(f) || !ok) { unlink(tmp.c_str()); return; }
	rename(tmp.c_str(), file.c_str());
}

// the fingerprint a server must show ("" none yet)
std::string pin_of(const std::string &hp)  // mu held
{
	if (hp == ini_hp && !ini_pin.empty()) return ini_pin;
	auto it = pins.find(hp);
	return it == pins.end() ? "" : it->second;
}

// ---------------------------------------------------------------------------
// The certificate check: the server's certificate is taken by its
// fingerprint (SHA-256 of its DER), not by a chain to an authority. The first
// time no fingerprint is expected and the one seen is kept after.

struct PinCheck
{
	const br_x509_class *vtable;    // first: BearSSL calls through it
	br_sha256_context sha;
	br_x509_decoder_context dec;
	int certs;                      // in the chain so far
	bool key_ok;                    // the first one's public key decoded
	char want[65];                  // expected ("" none yet)
	char got[65];                   // the server's
	bool mismatch;
};

PinCheck *pin_ctx(const br_x509_class **ctx) { return (PinCheck *)(void *)ctx; }

void pc_start_chain(const br_x509_class **ctx, const char *)
{
	PinCheck *p = pin_ctx(ctx);
	p->certs = 0;
	p->key_ok = false;
	p->got[0] = 0;
	p->mismatch = false;
}

void pc_start_cert(const br_x509_class **ctx, uint32_t)
{
	PinCheck *p = pin_ctx(ctx);
	if (p->certs) return;
	br_sha256_init(&p->sha);
	br_x509_decoder_init(&p->dec, nullptr, nullptr);
}

void pc_append(const br_x509_class **ctx, const unsigned char *buf, size_t len)
{
	PinCheck *p = pin_ctx(ctx);
	if (p->certs) return;
	br_sha256_update(&p->sha, buf, len);
	br_x509_decoder_push(&p->dec, buf, len);
}

void pc_end_cert(const br_x509_class **ctx)
{
	PinCheck *p = pin_ctx(ctx);
	if (!p->certs)
	{
		unsigned char h[32];
		br_sha256_out(&p->sha, h);
		for (int i = 0; i < 32; i++) snprintf(p->got + 2 * i, 3, "%02x", h[i]);
		p->key_ok = br_x509_decoder_last_error(&p->dec) == 0 && br_x509_decoder_get_pkey(&p->dec);
	}
	p->certs++;
}

unsigned pc_end_chain(const br_x509_class **ctx)
{
	PinCheck *p = pin_ctx(ctx);
	if (!p->certs) return BR_ERR_X509_EMPTY_CHAIN;
	if (!p->key_ok) return BR_ERR_X509_NOT_TRUSTED;
	if (p->want[0] && strcmp(p->want, p->got))
	{
		p->mismatch = true;
		return BR_ERR_X509_NOT_TRUSTED;
	}
	return 0;
}

const br_x509_pkey *pc_get_pkey(const br_x509_class *const *ctx, unsigned *usages)
{
	PinCheck *p = (PinCheck *)(void *)ctx;
	if (usages) *usages = BR_KEYTYPE_KEYX | BR_KEYTYPE_SIGN;
	return br_x509_decoder_get_pkey(&p->dec);
}

const br_x509_class pin_vtable = {
	sizeof(PinCheck), pc_start_chain, pc_start_cert, pc_append, pc_end_cert, pc_end_chain, pc_get_pkey,
};

// ---------------------------------------------------------------------------
// A connection: plain, or TLS over it

struct Tls
{
	br_ssl_client_context sc;
	br_x509_minimal_context xm;     // (client_init_full sets it up; PinCheck takes its place)
	PinCheck pin;
	br_sslio_context io;
	unsigned char buf[BR_SSL_BUFSIZE_BIDI];
};

struct Link
{
	int fd = -1;
	std::unique_ptr<Tls> tls;
	int wait_ms = 5000;
	uint64_t deadline = 0;                  // the whole request (0: none, the radio's stream)
	const std::function<bool()> *stop = nullptr;

	bool late() const { return deadline && mono_ms() >= deadline; }

	~Link() { if (fd >= 0) close(fd); }

	static int low_read(void *ctx, unsigned char *buf, size_t len)
	{
		Link *l = (Link *)ctx;
		for (;;)
		{
			ssize_t n = ::recv(l->fd, buf, len, 0);
			if (n > 0) return (int)n;
			if (n == 0) return -1;
			if (errno == EINTR) continue;
			if ((errno == EAGAIN || errno == EWOULDBLOCK) && !l->late() && wait_fd(l->fd, POLLIN, l->wait_ms, *l->stop)) continue;
			return -1;
		}
	}

	static int low_write(void *ctx, const unsigned char *buf, size_t len)
	{
		Link *l = (Link *)ctx;
		for (;;)
		{
			ssize_t n = ::send(l->fd, buf, len, MSG_NOSIGNAL);
			if (n > 0) return (int)n;
			if (n < 0 && errno == EINTR) continue;
			if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK) && !l->late() && wait_fd(l->fd, POLLOUT, 5000, *l->stop)) continue;
			return -1;
		}
	}

	bool write_all(const std::string &s)
	{
		if (tls) return br_sslio_write_all(&tls->io, s.data(), s.size()) == 0 && br_sslio_flush(&tls->io) == 0;
		for (size_t sent = 0; sent < s.size(); )
		{
			int n = low_write(this, (const unsigned char *)s.data() + sent, s.size() - sent);
			if (n < 0) return false;
			sent += (size_t)n;
		}
		return true;
	}

};

// bytes read, 0 at the end, -1 broken. TLS: the end must be the server's
// close_notify, not a cut connection.
int plain_read(Link &l, char *buf, size_t n)
{
	for (;;)
	{
		ssize_t r = ::recv(l.fd, buf, n, 0);
		if (r >= 0) return (int)r;
		if (errno == EINTR) continue;
		if ((errno == EAGAIN || errno == EWOULDBLOCK) && !l.late() && wait_fd(l.fd, POLLIN, l.wait_ms, *l.stop)) continue;
		return -1;
	}
}

int link_read(Link &l, char *buf, size_t n)
{
	if (!l.tls) return plain_read(l, buf, n);
	int r = br_sslio_read(&l.tls->io, buf, n);
	if (r > 0) return r;
	return br_ssl_engine_last_error(&l.tls->sc.eng) == BR_ERR_OK ? 0 : -1;
}

// the server's address, looked up at most every DNS_KEEP
bool lookup(const std::string &host, uint16_t port, sockaddr_in *out)
{
	std::string hp = hostport(host, port);
	{
		std::lock_guard<std::mutex> g(mu);
		auto it = dns.find(hp);
		if (it != dns.end() && mono_ms() < it->second.second) { *out = it->second.first; return true; }
	}
	addrinfo hints {}, *res = nullptr;
	hints.ai_family = AF_INET;
	hints.ai_socktype = SOCK_STREAM;
	char ps[8];
	snprintf(ps, sizeof(ps), "%u", port);
	if (getaddrinfo(host.c_str(), ps, &hints, &res) || !res) return false;
	memcpy(out, res->ai_addr, sizeof(*out));
	freeaddrinfo(res);
	std::lock_guard<std::mutex> g(mu);
	if (dns.size() > 64) dns.clear();
	dns[hp] = { *out, mono_ms() + DNS_KEEP };
	return true;
}

// a connected socket (-1: none)
int tcp_connect(const std::string &host, uint16_t port, const std::function<bool()> &stop)
{
	sockaddr_in a;
	if (!lookup(host, port, &a)) return -1;
	int fd = socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
	if (fd < 0) return -1;
	bool ok = true;
	if (connect(fd, (sockaddr *)&a, sizeof(a)) < 0)
	{
		int err = 0;
		socklen_t el = sizeof(err);
		ok = errno == EINPROGRESS && wait_fd(fd, POLLOUT, 3000, stop)
		  && !getsockopt(fd, SOL_SOCKET, SO_ERROR, &err, &el) && !err;
	}
	if (!ok)
	{
		close(fd);
		std::lock_guard<std::mutex> g(mu);
		dns.erase(hostport(host, port));   // (looked up again next time)
		return -1;
	}
	return fd;
}

enum Opened { OPEN_OK, OPEN_FAIL, OPEN_NOT_TRUSTED };

// the suites taken: the server's certificate is ECDSA P-256 (its own), so
// ECDHE with ECDSA and AEAD only. ChaCha20-Poly1305 first: the MiSTer's
// Cortex-A9 has no AES instructions, and BearSSL's constant-time AES-GCM there
// went at about 300 KB/s with a whole core busy (a program of the broadcast
// list, 2026-11-25); a Go server takes the client's first choice of the two.
const uint16_t SUITES[] = {
	BR_TLS_ECDHE_ECDSA_WITH_CHACHA20_POLY1305_SHA256,
	BR_TLS_ECDHE_ECDSA_WITH_AES_128_GCM_SHA256,
	BR_TLS_ECDHE_ECDSA_WITH_AES_256_GCM_SHA384,
};

const char *const NOT_KEPT = "Netplay: the server's certificate is not the one kept (netplay/servers.txt)";

// open: a connection with the request sent: TLS when the server speaks it
// (always when its fingerprint is kept), else plain HTTP: a server never met
// over TLS whose handshake failed (an older one) gets plain HTTP, and TLS is
// asked again after PLAIN_AGAIN. The handshake comes first: the request (and
// its key) goes only once the certificate is the one kept, or kept now. (A
// first meeting is trust on first use: on a network that blocks TLS then,
// the key goes plain as before TLS.)
Opened open_link(Link &l, const std::string &host, uint16_t port, const std::string &req,
                 const std::function<bool()> &stop)
{
	std::string hp = hostport(host, port);
	std::string want;
	bool try_tls;
	{
		std::lock_guard<std::mutex> g(mu);
		want = pin_of(hp);
		auto it = plain_until.find(hp);
		try_tls = !want.empty() || it == plain_until.end() || mono_ms() >= it->second;
	}
	l.stop = &stop;
	if (try_tls)
	{
		// an older server may not answer a TLS handshake at all: not long
		// for one not known over TLS
		int wait = l.wait_ms;
		if (want.empty()) l.wait_ms = HANDSHAKE_WAIT;
		l.fd = tcp_connect(host, port, stop);
		if (l.fd < 0) return OPEN_FAIL;
		l.tls.reset(new Tls());
		Tls *t = l.tls.get();
		br_ssl_client_init_full(&t->sc, &t->xm, nullptr, 0);
		t->pin.vtable = &pin_vtable;
		snprintf(t->pin.want, sizeof(t->pin.want), "%s", want.c_str());
		br_ssl_engine_set_x509(&t->sc.eng, &t->pin.vtable);
		br_ssl_engine_set_versions(&t->sc.eng, BR_TLS12, BR_TLS12);
		br_ssl_engine_set_suites(&t->sc.eng, SUITES, sizeof(SUITES) / sizeof(SUITES[0]));
		br_ssl_engine_add_flags(&t->sc.eng, BR_OPT_NO_RENEGOTIATION);
		br_ssl_engine_set_buffer(&t->sc.eng, t->buf, sizeof(t->buf), 1);
		// (no random numbers here is this MiSTer's trouble, not the server's:
		// never a reason for plain HTTP)
		if (!br_ssl_client_reset(&t->sc, nullptr, 0)) return OPEN_FAIL;
		br_sslio_init(&t->io, &t->sc.eng, Link::low_read, &l, Link::low_write, &l);
		bool met = br_sslio_flush(&t->io) == 0;   // the handshake, nothing sent yet
		l.wait_ms = wait;
		if (met)
		{
			// a first meeting keeps the fingerprint (another thread may have
			// kept one meanwhile: it must be this one)
			std::map<std::string, std::string> copy;
			std::string file;
			{
				std::lock_guard<std::mutex> g(mu);
				std::string kept = pin_of(hp);
				if (kept.empty())
				{
					pins[hp] = t->pin.got;
					copy = pins;
					file = pins_file;
				}
				else if (kept != t->pin.got)
				{
					note = NOT_KEPT;
					return OPEN_NOT_TRUSTED;
				}
				plain_until.erase(hp);
			}
			if (!copy.empty()) save_pins(file, copy);
			return l.write_all(req) ? OPEN_OK : OPEN_FAIL;
		}
		bool mismatch = t->pin.mismatch;
		l.tls.reset();
		close(l.fd);
		l.fd = -1;
		std::lock_guard<std::mutex> g(mu);
		if (mismatch)
		{
			note = want == BAD_PIN ? "Netplay: server_pin= in netplay.ini is not a fingerprint" : NOT_KEPT;
			return OPEN_NOT_TRUSTED;
		}
		// a server met over TLS never gets plain HTTP (no way down for
		// someone on the way), also when another thread met it while this
		// handshake failed
		if (!want.empty() || !pin_of(hp).empty() || (stop && stop())) return OPEN_FAIL;
		plain_until[hp] = mono_ms() + PLAIN_AGAIN;
	}
	l.fd = tcp_connect(host, port, stop);
	if (l.fd < 0) return OPEN_FAIL;
	return l.write_all(req) ? OPEN_OK : OPEN_FAIL;
}

} // namespace

void http_tls_setup(const std::string &file, const std::string &host, uint16_t port, const std::string &pin)
{
	std::map<std::string, std::string> loaded = load_pins(file);   // (the file outside mu)
	bool blank = pin.find_first_not_of(" \t") == std::string::npos;
	std::string cp = clean_print(pin);
	std::lock_guard<std::mutex> g(mu);
	pins_file = file;
	pins = loaded;
	ini_hp = host.empty() ? "" : hostport(host, port);
	// a server_pin= that is not a fingerprint takes nothing (never trust on
	// first use in its place: its owner thinks the server is pinned)
	ini_pin = blank ? "" : cp.empty() ? BAD_PIN : cp;
	if (!blank && cp.empty()) note = "Netplay: server_pin= in netplay.ini is not a fingerprint";
}

bool http_tls_known(const std::string &host, uint16_t port)
{
	std::lock_guard<std::mutex> g(mu);
	return !pin_of(hostport(host, port)).empty();
}

std::string http_tls_message()
{
	std::lock_guard<std::mutex> g(mu);
	std::string m;
	m.swap(note);
	return m;
}

std::string http_h1(const std::string &key, const std::string &nonce, const std::string &msg)
{
	br_hmac_key_context kc;
	br_hmac_context hc;
	br_hmac_key_init(&kc, &br_sha256_vtable, key.data(), key.size());
	br_hmac_init(&hc, &kc, 0);
	std::string in = nonce + "\t" + msg;
	br_hmac_update(&hc, in.data(), in.size());
	unsigned char out[32];
	br_hmac_out(&hc, out);
	char hex[33];
	for (int i = 0; i < 16; i++) snprintf(hex + 2 * i, 3, "%02x", out[i]);
	return "h1:" + nonce + ":" + hex;
}

static std::string sha256_hex(const std::string &in)
{
	br_sha256_context c;
	br_sha256_init(&c);
	br_sha256_update(&c, in.data(), in.size());
	unsigned char out[32];
	br_sha256_out(&c, out);
	char hex[65];
	for (int i = 0; i < 32; i++) snprintf(hex + 2 * i, 3, "%02x", out[i]);
	return std::string(hex, 64);
}

std::string http_t2(const std::string &ticket, const std::string &nonce, const std::string &msg)
{
	std::string th = sha256_hex("NPT1" + ticket);   // what the server keeps of the ticket
	std::string mac = http_h1(th, nonce, msg);       // "h1:<nonce>:<mac>"
	return sha256_hex("NPI1" + th).substr(0, 16) + ":" + mac.substr(mac.rfind(':') + 1);
}

int http_request(const std::string &host, uint16_t port, const char *method, const std::string &path,
                 const std::string &body, const char *ctype, std::string *out, size_t limit,
                 const std::function<bool()> &stop)
{
	std::string req = std::string(method) + " " + path + " HTTP/1.0\r\nHost: " + host + "\r\nConnection: close\r\n";
	if (!body.empty() || !strcmp(method, "POST"))
	{
		char cl[64];
		snprintf(cl, sizeof(cl), "Content-Length: %zu\r\n", body.size());
		req += std::string("Content-Type: ") + (ctype ? ctype : "application/octet-stream") + "\r\n" + cl;
	}
	req += "\r\n" + body;
	Link l;
	l.deadline = mono_ms() + REQUEST_MAX;   // (a server that sends a byte now and then holds nothing for long)
	if (open_link(l, host, port, req, stop) != OPEN_OK) return -1;
	std::string resp;
	char buf[4096];
	bool ok = true;
	for (;;)
	{
		int n = link_read(l, buf, sizeof(buf));
		if (n == 0) break;
		if (n < 0) { ok = false; break; }
		if (resp.size() + n > limit + 4096) { ok = false; break; }
		resp.append(buf, n);
	}
	size_t hdr = resp.find("\r\n\r\n");
	int code = 0;
	if (!ok || hdr == std::string::npos || sscanf(resp.c_str(), "HTTP/1.%*d %d", &code) != 1) return -1;
	if (out)
	{
		resp.erase(0, hdr + 4);                    // (no copy: a broadcast is up to 17 MiB)
		out->swap(resp);
	}
	return code;
}

int http_stream(const std::string &host, uint16_t port, const std::string &path,
                const std::function<bool(const char *, size_t)> &on_data,
                const std::function<bool()> &stop, std::string *head_out, const std::string &extra)
{
	Link l;
	l.wait_ms = 10000;
	l.deadline = mono_ms() + REQUEST_MAX;   // until the stream starts (its body may go on for hours)
	if (open_link(l, host, port, "GET " + path + " HTTP/1.0\r\nHost: " + host + "\r\nConnection: close\r\n" + extra + "\r\n", stop) != OPEN_OK)
		return -1;
	std::string head;
	int code = -1;
	char buf[8192];
	for (;;)
	{
		int n = link_read(l, buf, sizeof(buf));
		if (n <= 0) break;
		if (code < 0)
		{
			head.append(buf, n);
			size_t hdr = head.find("\r\n\r\n");
			if (hdr == std::string::npos)
			{
				if (head.size() > 16384) break;
				continue;
			}
			if (sscanf(head.c_str(), "HTTP/1.%*d %d", &code) != 1) { code = -1; break; }
			if (code != 200 && code != 206) break;
			if (head_out) *head_out = head.substr(0, hdr);
			l.deadline = 0;
			if (head.size() > hdr + 4 && !on_data(head.data() + hdr + 4, head.size() - hdr - 4)) break;
			head.clear();
			continue;
		}
		if (!on_data(buf, (size_t)n)) break;
	}
	return code;
}
