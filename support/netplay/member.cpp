// A member card (SPEC.md 7, Members): see member.h.

#include "member.h"
#include "http_req.h"

#include <atomic>
#include <cctype>
#include <cerrno>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <fcntl.h>
#include <memory>
#include <mutex>
#include <sys/stat.h>
#include <thread>
#include <unistd.h>

#include "monocypher.h"
#include "monocypher-ed25519.h"

namespace {

std::mutex  mu;              // everything below (never held over the network or the SD card)
std::mutex  login_mu;        // one login at a time
std::string key_path = "netplay/member.key";
bool        enabled = true;   // member= in netplay.ini

struct Cache
{
	std::string host, key, name;   // what the ticket is for
	uint16_t    port = 0;
	MemberLogin login;
	time_t      until = 0;          // the ticket's end (this MiSTer's monotonic clock)
	time_t      renew = 0;          // a new login from here on
	time_t      retry = 0;          // no login before this (no members there, a refused or failed login)
	bool        stale = false;      // the server said "login"
	time_t      checked = 0;        // the last /whoami (or the login)
	bool        no_whoami = false;  // the server has none (an older one): not asked again
};
Cache       cache;
std::string message;            // for the OSD, once
std::string said;               // the last one said (not again while it stays so)

struct Runner { std::atomic<bool> stop{false}; };
std::shared_ptr<Runner> runner;  // the login thread now running

time_t now_s()
{
	timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);   // (the wall clock may be wrong without the network's time)
	return ts.tv_sec;
}

bool same(const Cache &c, const MemberServer &s)
{
	return c.host == s.host && c.port == s.port && c.key == s.key && c.name == s.name;
}

// good: a ticket that is still the server's (it may be due for renewal)
bool good(const Cache &c)
{
	return !c.login.ticket.empty() && !c.stale && now_s() < c.until;
}

bool is_hex(const std::string &s, size_t n)
{
	if (s.size() != n) return false;
	for (char c : s) if (!isxdigit((unsigned char)c)) return false;
	return true;
}

std::string hex(const uint8_t *p, size_t n)
{
	static const char d[] = "0123456789abcdef";
	std::string out;
	for (size_t i = 0; i < n; i++) { out += d[p[i] >> 4]; out += d[p[i] & 15]; }
	return out;
}

// the fields of a tab-separated line (at most max)
size_t fields(const std::string &line, std::string *f, size_t max)
{
	size_t n = 0, start = 0;
	std::string l = line.substr(0, line.find_first_of("\r\n"));
	while (n < max)
	{
		size_t t = l.find('\t', start);
		f[n++] = l.substr(start, t == std::string::npos ? std::string::npos : t - start);
		if (t == std::string::npos) break;
		start = t + 1;
	}
	return n;
}

// printable, at most n characters (a name or a number from the server)
bool printable(const std::string &s, size_t n)
{
	if (s.empty() || s.size() > n) return false;
	for (char c : s) if ((unsigned char)c < 0x20 || (unsigned char)c >= 0x7F) return false;
	return true;
}

// read_key: 1 a key (seed), 0 no file, -1 a file that is not a key or cannot be read
int read_key(const std::string &path, uint8_t seed[32])
{
	FILE *f = fopen(path.c_str(), "r");
	if (!f) return errno == ENOENT ? 0 : -1;
	char buf[80] = {};
	size_t n = fread(buf, 1, sizeof(buf) - 1, f);
	bool err = ferror(f);
	fclose(f);
	std::string s(buf, n);
	s = s.substr(0, s.find_first_of("\r\n \t"));
	if (err || !is_hex(s, 64)) return -1;
	for (int i = 0; i < 32; i++) seed[i] = (uint8_t)strtoul(s.substr(i * 2, 2).c_str(), nullptr, 16);
	return 1;
}

// sync_dir: the folder's entries to the card (a rename stays after a power cut)
void sync_dir(const std::string &file)
{
	size_t slash = file.rfind('/');
	std::string dir = slash == std::string::npos ? "." : file.substr(0, slash);
	int fd = open(dir.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
	if (fd >= 0) { fsync(fd); close(fd); }
}

// load_seed: the key's 32 bytes from member.key, made the first time (32
// random bytes; written whole to .new, then renamed, so a power cut leaves
// none or all of it; a .new without a key is one such cut: it is the key).
// A file that cannot be read or is not a key is never replaced: it is
// someone's card. Not under mu: only the login (login_mu) comes here.
bool load_seed(const std::string &path, uint8_t seed[32], std::string *why)
{
	int got = read_key(path, seed);
	if (got > 0) return true;
	if (got < 0) { *why = "netplay/member.key is damaged or cannot be read: no member card"; return false; }
	std::string tmp = path + ".new";
	if (read_key(tmp, seed) > 0 && rename(tmp.c_str(), path.c_str()) == 0)
	{
		sync_dir(path);
		return true;
	}
	int r = open("/dev/urandom", O_RDONLY | O_CLOEXEC);
	if (r < 0) { *why = "no random numbers for a member card"; return false; }
	ssize_t n = read(r, seed, 32);
	close(r);
	if (n != 32) { *why = "no random numbers for a member card"; return false; }
	int fd = open(tmp.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
	if (fd < 0) { *why = "cannot write netplay/member.key"; return false; }
	std::string text = hex(seed, 32) + "\n";
	bool ok = write(fd, text.data(), text.size()) == (ssize_t)text.size() && fsync(fd) == 0;
	close(fd);
	crypto_wipe(&text[0], text.size());
	// (still no key there: nobody else writes it, but a card is never replaced)
	struct stat st;
	if (!ok || stat(path.c_str(), &st) == 0 || errno != ENOENT || rename(tmp.c_str(), path.c_str()) != 0)
	{
		unlink(tmp.c_str());
		*why = "cannot write netplay/member.key";
		return false;
	}
	sync_dir(path);
	return true;
}

std::string enc(const std::string &s) { return http_url_enc(s); }

} // namespace

void member_set_path(const std::string &path)
{
	std::lock_guard<std::mutex> g(mu);
	if (path == key_path) return;
	key_path = path;
	cache = Cache();   // another card: its own login
}

void member_set_on(bool on)
{
	std::lock_guard<std::mutex> g(mu);
	enabled = on;
}

bool member_wanted()
{
	std::lock_guard<std::mutex> g(mu);
	return enabled && !key_path.empty();
}

void member_forget(const std::string &ticket)
{
	std::lock_guard<std::mutex> g(mu);
	if (!ticket.empty() && cache.login.ticket == ticket) { cache.stale = true; cache.retry = 0; }
}

std::string member_message()
{
	std::lock_guard<std::mutex> g(mu);
	std::string m;
	m.swap(message);
	return m;
}

std::string member_cached(const MemberServer &s, MemberLogin *out)
{
	std::lock_guard<std::mutex> g(mu);
	if (!enabled || !same(cache, s) || !good(cache)) return "";
	if (out) *out = cache.login;
	return cache.login.ticket;
}

std::string member_ticket(const MemberServer &s, const std::function<bool()> &stop, MemberLogin *out)
{
	if (s.host.empty()) return "";
	// one login at a time; a caller that has to go does not wait for another's
	std::unique_lock<std::mutex> one(login_mu, std::defer_lock);
	while (!one.try_lock())
	{
		if (stop()) return member_cached(s, out);
		std::this_thread::sleep_for(std::chrono::milliseconds(20));
	}
	std::string path;
	{
		std::lock_guard<std::mutex> g(mu);
		if (!enabled) return "";
		if (!same(cache, s)) { cache = Cache(); cache.host = s.host; cache.port = s.port; cache.key = s.key; cache.name = s.name; }
		if (good(cache) && now_s() < cache.renew)
		{
			if (out) *out = cache.login;
			return cache.login.ticket;
		}
		if (now_s() < cache.retry)
		{
			if (!good(cache)) return "";
			if (out) *out = cache.login;
			return cache.login.ticket;   // (a renewal that failed: the ticket is still good)
		}
		path = key_path;
	}
	// a failed login: asked again after sec; a ticket still good stays
	auto later = [&](int sec, const std::string &why) {
		std::lock_guard<std::mutex> g(mu);
		if (!same(cache, s)) return std::string();
		cache.retry = now_s() + sec;
		if (!why.empty() && why != said) message = said = why;
		if (!good(cache)) return std::string();
		if (out) *out = cache.login;
		return cache.login.ticket;
	};
	// a login the caller stopped is not a failed one (nothing to wait for after)
	auto stopped = [&] { return member_cached(s, out); };

	std::string q = "?key=" + enc(s.key.empty() ? "-" : s.key);
	uint8_t seed[32], secret[64], pub[32], sig[64];
	struct Wipe { uint8_t *p; ~Wipe() { crypto_wipe(p, 32); } } wipe { seed };   // the key off the stack on every way out
	bool have_seed = false, t2 = false;
	std::string f[5];
	for (int attempt = 0; attempt < 2; attempt++)
	{
		std::string body;
		int code = http_request(s.host, s.port, "GET", "/hello" + q, "", nullptr, &body, 1024, stop);
		if (stop()) return stopped();
		if (code == 404) return later(600, "");          // no member cards on this server
		if (code != 200) return later(60, "");
		if (fields(body, f, 5) < 4 || f[0] != "NPH1" || !is_hex(f[1], 32) || !is_hex(f[2], 32)) return later(600, "");
		const std::string server = f[1], nonce = f[2];
		t2 = ("," + f[3] + ",").find(",t2,") != std::string::npos;   // the capabilities: "members,required,t2"

		if (!have_seed)
		{
			std::string why;
			if (!load_seed(path, seed, &why)) return later(600, "Netplay: " + why);
			have_seed = true;
		}
		uint8_t sd[32];
		memcpy(sd, seed, 32);
		crypto_ed25519_key_pair(secret, pub, sd);   // (wipes sd)
		std::string msg = "NPID1\n" + server + "\n" + nonce + "\n" + s.name;
		crypto_ed25519_sign(sig, secret, (const uint8_t *)msg.data(), msg.size());
		crypto_wipe(secret, sizeof(secret));

		std::string form = "id=" + hex(pub, 32) + "&nonce=" + nonce + "&name=" + enc(s.name) + "&sig=" + hex(sig, 64);
		body.clear();
		code = http_request(s.host, s.port, "POST", "/login" + q, form, "application/x-www-form-urlencoded", &body, 1024, stop);
		if (stop()) return stopped();
		if (code == 403)
		{
			std::string w = body.substr(0, body.find_first_of("\r\n"));
			// the hello was gone (the server started anew, or it was too slow): once more
			if (w.find("no such hello") != std::string::npos && attempt == 0) continue;
			if (w.size() > 60) w.resize(60);
			for (char &c : w) if ((unsigned char)c < 0x20 || (unsigned char)c >= 0x7F) c = '?';
			// blocked or a bad key: not soon again; waiting for approval: a minute (approved, it plays)
			bool waits = w.find("approval") != std::string::npos;
			return later(waits ? 60 : 600, waits ? "Netplay: your member card waits for the server's approval"
			                                     : "Netplay: no member card here (" + w + ")");
		}
		if (code != 200) return later(60, "");
		if (fields(body, f, 5) < 5 || f[0] != "NPL1" || !is_hex(f[1], 32) || !printable(f[2], 16) || !printable(f[3], 16))
			return later(60, "");
		break;
	}
	long secs = strtol(f[4].c_str(), nullptr, 10);
	if (secs < 60 || secs > 86400) secs = 86400;

	std::lock_guard<std::mutex> g(mu);
	if (!same(cache, s)) return "";                   // (the settings changed meanwhile)
	bool other = f[2] != s.name;
	if (other && (cache.login.name != f[2] || cache.login.ticket.empty()))
		message = "Netplay: " + s.name + " is another member's name here: you are " + f[2];
	said.clear();
	cache.login.ticket = f[1];
	cache.login.name = f[2];
	cache.login.number = f[3];
	cache.login.t2 = t2;
	time_t now = now_s();
	cache.until = now + secs;
	cache.renew = now + (secs > 1200 ? secs - 600 : secs / 2);   // renewed well before its end
	cache.retry = 0;
	cache.stale = false;
	cache.checked = now;
	if (out) *out = cache.login;
	return cache.login.ticket;
}

void member_check(const MemberServer &s, const std::function<bool()> &stop, int min_age)
{
	std::string t;
	{
		std::lock_guard<std::mutex> g(mu);
		if (!enabled || !same(cache, s) || !good(cache) || cache.no_whoami || now_s() - cache.checked < min_age) return;
		t = cache.login.ticket;
		cache.checked = now_s();
	}
	std::string q = "?key=" + enc(s.key.empty() ? "-" : s.key) + "&t=" + t, body;
	int code = http_request(s.host, s.port, "GET", "/whoami" + q, "", nullptr, &body, 1024, stop);
	if (stop()) return;
	if (code == 404)
	{
		std::lock_guard<std::mutex> g(mu);
		if (same(cache, s)) cache.no_whoami = true;
	}
	else if (code == 403) member_forget(t);   // the server forgot it: log in again
}

void member_start(const MemberServer &s, const std::function<void(const std::string &)> &say)
{
	member_stop();
	if (s.host.empty()) return;
	auto r = std::make_shared<Runner>();
	{
		std::lock_guard<std::mutex> g(mu);
		runner = r;
	}
	std::function<void(const std::string &)> tell = say;
	std::thread([r, s, tell] {
		auto stop = [r] { return r->stop.load(); };
		while (!stop())
		{
			member_ticket(s, stop);
			member_check(s, stop, 600);   // a ticket the server forgot is noticed within 10 minutes
			std::string m = member_message();
			if (!m.empty() && !stop() && tell) tell(m);
			for (int i = 0; i < 30 && !stop(); i++) std::this_thread::sleep_for(std::chrono::milliseconds(100));   // every 3 s: cheap while the ticket is fresh
		}
	}).detach();
}

void member_stop()
{
	std::lock_guard<std::mutex> g(mu);
	if (runner) runner->stop = true;
	runner.reset();
}
