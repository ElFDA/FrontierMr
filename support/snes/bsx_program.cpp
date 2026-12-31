// The broadcast list's programs (SPEC.md 16.8): see bsx_program.h.
#include "bsx_program.h"
#include "../netplay/http_req.h"
#include <algorithm>
#include <cctype>
#include <chrono>
#include <dirent.h>
#include <fcntl.h>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <sys/stat.h>
#include <unistd.h>

static const size_t NAME_MAX_ = 120, FILES_MAX = 256, FOLDER_MAX = 60;

// a plain file name: no path, nothing hidden, nothing FAT refuses
static bool plain_name(const std::string &n)
{
	if (n.empty() || n.size() > NAME_MAX_ || n[0] == '.' || n == "..") return false;
	for (unsigned char c : n)
		if (c < 0x20 || c == 0x7F || strchr("/\\:*?\"<>|", c)) return false;
	return true;
}

static std::string ext_of(const std::string &n)
{
	size_t d = n.rfind('.');
	std::string e = d == std::string::npos ? "" : n.substr(d);
	for (auto &c : e) c = (char)tolower((unsigned char)c);
	return e;
}

bool bsx_program_manifest(const std::string &text, BsxProgramManifest *out)
{
	BsxProgramManifest m;
	size_t pos = 0;
	int line = 0;
	while (pos < text.size())
	{
		size_t end = text.find('\n', pos);
		if (end == std::string::npos) end = text.size();
		std::string l = text.substr(pos, end - pos);
		pos = end + 1;
		if (!l.empty() && l.back() == '\r') l.pop_back();
		if (line++ == 0)
		{
			if (l != "NPP1") return false;
			continue;
		}
		std::vector<std::string> f;
		size_t s = 0;
		for (;;)
		{
			size_t t = l.find('\t', s);
			f.push_back(l.substr(s, t == std::string::npos ? std::string::npos : t - s));
			if (t == std::string::npos) break;
			s = t + 1;
		}
		if (f[0] == "title" && f.size() == 2)
		{
			m.title = f[1].substr(0, 200);
		}
		else if (f[0] == "file" && f.size() == 4)
		{
			if (!plain_name(f[1]) || f[2].empty() || f[2].size() > 12 || f[3].empty() || f[3].size() > 40) return false;
			for (char c : f[2]) if (c < '0' || c > '9') return false;
			for (char c : f[3]) if (!isalnum((unsigned char)c) && c != '-') return false;
			m.files.push_back({ f[1], f[3], strtoull(f[2].c_str(), nullptr, 10) });
			if (m.files.size() > FILES_MAX) return false;
		}
	}
	if (line == 0 || m.files.empty()) return false;
	std::string e = ext_of(m.files[0].name);
	if (e != ".bs" && e != ".sfc" && e != ".smc") return false;
	for (size_t i = 1; i < m.files.size(); i++)
	{
		e = ext_of(m.files[i].name);
		if (e != ".msu" && e != ".pcm") return false;
	}
	*out = m;
	return true;
}

std::string bsx_program_folder(const std::string &title)
{
	std::string s;
	for (unsigned char c : title)
		s += (c < 0x20 || c == 0x7F || strchr("/\\:*?\"<>|", c)) ? ' ' : (char)c;
	if (s.size() > FOLDER_MAX)
	{
		size_t n = FOLDER_MAX;
		while (n > 0 && ((unsigned char)s[n] & 0xC0) == 0x80) n--;   // (not in the middle of a letter)
		s.resize(n);
	}
	size_t a = s.find_first_not_of(' ');
	if (a == std::string::npos) return "Program";
	s = s.substr(a);
	while (!s.empty() && (s.back() == ' ' || s.back() == '.')) s.pop_back();
	return s.empty() ? "Program" : s;
}

static bool file_size(const std::string &p, uint64_t *n)
{
	struct stat st;
	if (stat(p.c_str(), &st) != 0 || !S_ISREG(st.st_mode)) return false;
	*n = (uint64_t)st.st_size;
	return true;
}

static const char *TAGS = "/.netplay-tags";

static std::map<std::string, std::string> read_tags(const std::string &dir)
{
	std::map<std::string, std::string> t;
	FILE *f = fopen((dir + TAGS).c_str(), "rb");
	if (!f) return t;
	char line[512];
	while (fgets(line, sizeof(line), f))
	{
		char *tab = strchr(line, '\t'), *nl = strchr(line, '\n');
		if (!tab || !nl) continue;
		*tab = 0;
		*nl = 0;
		t[line] = tab + 1;
	}
	fclose(f);
	return t;
}

static void write_tags(const std::string &dir, const std::map<std::string, std::string> &t)
{
	std::string tmp = dir + TAGS + ".new";
	FILE *f = fopen(tmp.c_str(), "wb");
	if (!f) return;
	for (auto &kv : t) fprintf(f, "%s\t%s\n", kv.first.c_str(), kv.second.c_str());
	fclose(f);
	rename(tmp.c_str(), (dir + TAGS).c_str());
}

uint64_t BsxProgramGet::test_rate = 0;
uint64_t BsxProgramGet::test_cache = 0;
const uint64_t BsxProgramGet::HEAD;
const size_t BsxProgramGet::WRITE;
const uint64_t BsxProgramGet::AHEAD;
const uint64_t BsxProgramGet::AHEAD_LOW;
const size_t BsxProgramGet::CHUNK;
const uint64_t BsxProgramGet::CACHE;
const uint64_t BsxProgramGet::LOOP_KEEP;

static uint64_t mono_ms()
{
	return (uint64_t)std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
}

BsxProgramGet::BsxProgramGet(const std::string &host, uint16_t port, const std::string &key, const std::string &id,
                             const std::string &games, bool keep, const std::string &ram)
	: host_(host), key_(key), id_(id), games_(games), ram_(ram), port_(port), keep_(keep)
{
	thread_ = std::thread([this] { run(); });
}

BsxProgramGet::~BsxProgramGet()
{
	stop_ = true;
	if (thread_.joinable()) thread_.join();
	for (auto &r : readers_) if (r.second >= 0) close(r.second);
}

std::string BsxProgramGet::message() { std::lock_guard<std::mutex> g(mu_); return message_; }
std::string BsxProgramGet::title() { std::lock_guard<std::mutex> g(mu_); return title_; }
std::string BsxProgramGet::game_path() { std::lock_guard<std::mutex> g(mu_); return game_; }

void BsxProgramGet::fail(const std::string &why)
{
	{
		std::lock_guard<std::mutex> g(mu_);
		message_ = why;
	}
	state_ = FAILED;
}

std::string BsxProgramGet::path_of(size_t i, bool part)
{
	return dir_ + "/" + files_[i].name + (part ? ".part" : "");
}

void BsxProgramGet::write_tags()
{
	::write_tags(dir_, tags_);
}

uint64_t BsxProgramGet::head_done()
{
	if (!known_) return 0;
	uint64_t n = avail_[0];
	if (msu_ >= 0) n += std::min<uint64_t>(avail_[msu_], HEAD);
	return n;
}

uint64_t BsxProgramGet::ddr_offset(uint32_t phys, uint64_t off)
{
	// the core skips 0x22000000-0x227FFFFF (msu_data_store.sv; user_io_file_tx)
	return off + ((phys < 0x22000000u && (uint64_t)phys + off >= 0x22000000u) ? 0x800000u : 0);
}

// d (n bytes at off of the .msu) into DDR3, split at the gap; never past the
// .msu's size, the place snes.cpp mapped for it (whatever a server sends)
void BsxProgramGet::ddr_copy(uint64_t off, const char *d, size_t n)
{
	const uint64_t size = msu_ >= 0 ? files_[msu_].size : 0;
	if (off >= size) return;
	if (n > size - off) n = (size_t)(size - off);
	while (n)
	{
		size_t seg = n;
		uint64_t at = (uint64_t)ddr_phys_ + off;
		if (at < 0x22000000u && at + seg > 0x22000000u) seg = (size_t)(0x22000000u - at);
		if (d) memcpy(ddr_ + ddr_offset(ddr_phys_, off), d, seg);
		else memset(ddr_ + ddr_offset(ddr_phys_, off), 0, seg);
		off += seg;
		if (d) d += seg;
		n -= seg;
	}
}

// a track that plays needs more before anything else is fetched (not when i
// is that track)
bool BsxProgramGet::yield(size_t i)
{
	int t = want_;
	if (t < 0 || (size_t)t == i) return false;
	if (keep_) return !complete_[t] && avail_[t] < want_pos_ + AHEAD_LOW;
	const uint64_t size = files_[t].size, pos = want_pos_;
	std::lock_guard<std::mutex> g(trk_mu_);
	return pos < size && ahead(t, pos) < std::min<uint64_t>(AHEAD_LOW, size - pos);
}

// the .msu in DDR3 as far as it is on the card, then zeros to its end (a new
// place starts over); returns when done, stopped or a track needs the line
void BsxProgramGet::ddr_service()
{
	if (msu_ < 0) return;
	const uint64_t size = files_[msu_].size;
	int fd = -1;
	std::vector<char> b;
	for (;;)
	{
		if (stop_ || yield((size_t)msu_)) break;
		std::lock_guard<std::mutex> g(ddr_mu_);
		if (!ddr_) break;
		if (ddr_new_)
		{
			ddr_new_ = false;
			ddr_filled_ = 0;
			zeroed_ = 0;
		}
		uint64_t from = ddr_filled_, have = complete_[msu_] ? size : (uint64_t)avail_[msu_];
		if (from < have)
		{
			// from the card
			if (fd < 0) fd = open(path_of(msu_, false).c_str(), O_RDONLY);
			if (fd < 0) fd = open(path_of(msu_, true).c_str(), O_RDONLY);
			if (fd < 0) break;
			size_t n = (size_t)std::min<uint64_t>(have - from, 4u << 20);
			b.resize(n);
			ssize_t r = pread(fd, b.data(), n, (off_t)from);
			if (r <= 0) break;
			ddr_copy(from, b.data(), (size_t)r);
			ddr_filled_ = from + (uint64_t)r;
			continue;
		}
		// zeros past it (never over what is there)
		uint64_t z = std::max<uint64_t>(zeroed_, ddr_filled_);
		if (z >= size) break;
		size_t n = (size_t)std::min<uint64_t>(size - z, 4u << 20);
		ddr_copy(z, nullptr, n);
		zeroed_ = z + n;
	}
	if (fd >= 0) close(fd);
}

// the whole file in place: renamed, its tag kept
bool BsxProgramGet::finish(size_t i)
{
	if (rename(path_of(i, true).c_str(), path_of(i, false).c_str()) != 0) return false;
	tags_.erase(files_[i].name + ".part");
	tags_[files_[i].name] = files_[i].tag;
	write_tags();
	complete_[i] = true;
	return true;
}

// file i fetched on from what is on the card, up to to (at least), or until
// another needs the line; false when it stopped (stop_) or failed (head: the
// program FAILED, else a message in the log)
bool BsxProgramGet::fetch(size_t i, uint64_t to, bool head)
{
	const BsxProgramFile &f = files_[i];
	std::string part = path_of(i, true);
	uint64_t from = avail_[i];
	auto bad_end = [&](const std::string &why) {
		if (head) fail(why);
		else printf("BS-X program: %s: %s\n", f.name.c_str(), why.c_str());
		return false;
	};
	if (from < f.size || f.size == 0)
	{
		if (!tags_.count(f.name + ".part"))
		{
			tags_[f.name + ".part"] = f.tag;
			write_tags();
		}
		FILE *o = fopen(part.c_str(), from ? "ab" : "wb");
		if (!o) return bad_end("Cannot write " + f.name + "\non the SD card.");
		std::vector<char> wb;
		wb.reserve(WRITE);
		uint64_t got = from;
		bool first = true, bad = false, moved = false;
		auto flush = [&]() {
			if (wb.empty()) return true;
			if (fwrite(wb.data(), 1, wb.size(), o) != wb.size() || fflush(o) != 0) return false;
			avail_[i] += wb.size();
			flushes_++;
			wb.clear();
			return true;
		};
		const uint64_t t0 = mono_ms();
		uint64_t recv = 0;
		std::string q = "key=" + http_url_enc(key_) + "&id=" + http_url_enc(id_);
		std::string hd, extra = from ? "Range: bytes=" + std::to_string((unsigned long long)from) + "-\r\n" : "";
		int c = http_stream(host_, port_, "/bsx/program/file?" + q + "&name=" + http_url_enc(f.name),
			[&](const char *d, size_t n) {
				if (first)
				{
					first = false;
					int sc = 0;
					if (from && sscanf(hd.c_str(), "HTTP/1.%*d %d", &sc) == 1 && sc == 200)
					{
						// the server sent it whole: start the file over
						fclose(o);
						o = fopen(part.c_str(), "wb");
						if (!o) { bad = true; return false; }
						done_ -= got;
						avail_[i] = 0;
						got = from = 0;
						if ((int)i == msu_) { std::lock_guard<std::mutex> g(ddr_mu_); if (ddr_filled_ > 0) ddr_filled_ = 0; }
					}
					else if (from) resumed_++;
				}
				if (got + n > f.size) { bad = true; return false; }
				if ((int)i == msu_)
				{
					// straight into DDR3 when it is up to here
					std::lock_guard<std::mutex> g(ddr_mu_);
					if (ddr_ && !ddr_new_ && ddr_filled_ == got)
					{
						ddr_copy(got, d, n);
						ddr_filled_ = got + n;
					}
					else if (ddr_ && ddr_filled_ < got) moved = true;   // (behind: from the card first)
				}
				wb.insert(wb.end(), d, d + n);
				got += n;
				done_ += n;
				if (wb.size() >= WRITE && !flush()) { bad = true; return false; }
				if (test_rate)
				{
					recv += n;
					uint64_t due = t0 + recv * 1000 / test_rate;
					while (!stop_ && mono_ms() < due) std::this_thread::sleep_for(std::chrono::milliseconds(2));
				}
				if (stop_ || got >= to || moved) return false;
				if (yield(i)) { moved = true; return false; }
				return true;
			}, [this] { return stop_.load(); }, &hd, extra);
		bool flushed = o && flush();
		if (o) fclose(o);
		if (stop_) return false;
		if (bad || !flushed) return bad_end("Cannot write " + f.name.substr(0, 40) + "\non the SD card.");
		if ((c != 200 && c != 206) || (got < to && got < f.size && !moved))
			return bad_end("Getting " + f.name.substr(0, 40) + "\nstopped: pick it again\nto go on.");
		if (got < f.size) return true;          // as far as it was wanted now
		fetched_++;
	}
	if (!finish(i)) return bad_end("Cannot write " + f.name + "\non the SD card.");
	return true;
}

void BsxProgramGet::run()
{
	auto stop = [this] { return stop_.load(); };
	std::string q = "key=" + http_url_enc(key_) + "&id=" + http_url_enc(id_), body;
	int code = http_request(host_, port_, "GET", "/bsx/program?" + q, "", nullptr, &body, 1 << 16, stop);
	if (stop_) return fail("Stopped.");
	if (code == 403 && body.find("off the air") != std::string::npos)
	{
		// "off the air: on Sun 18:00 (<its start in unix ms>)": booked by bsx.cpp
		size_t on = body.find(": on ");
		std::string when = on == std::string::npos ? "" : body.substr(on + 2, 60);
		while (!when.empty() && (when.back() == '\n' || when.back() == '\r')) when.pop_back();
		size_t br = when.find(" (");
		if (br != std::string::npos)
		{
			long long ms = strtoll(when.c_str() + br + 2, nullptr, 10);
			if (ms > 1577836800000LL && ms < 32503680000000LL) on_at_ = ms;
			when.resize(br);
		}
		return fail("That program is off the air now" + (when.empty() ? std::string(".") : ":\n" + when + "."));
	}
	if (code == 403 || code == 429) return fail("The server says no:\nkey= in netplay.ini?");
	if (code == 404) return fail("That program is not\non the server any more.");
	BsxProgramManifest m;
	if (code != 200) return fail("No answer from the server.");
	if (!bsx_program_manifest(body, &m)) return fail("The server's list of\nfiles is not one I read.");
	files_ = m.files;
	{
		std::lock_guard<std::mutex> g(mu_);
		title_ = m.title;
	}
	if (keep_) run_kept(m.title);
	else run_broadcast();
}

// the .msu and the tracks by number (files_ set)
static void sort_files(const std::vector<BsxProgramFile> &files, int *msu, std::map<int, int> *tracks)
{
	std::string base = files[0].name.substr(0, files[0].name.rfind('.'));
	for (size_t i = 0; i < files.size(); i++)
	{
		const BsxProgramFile &f = files[i];
		std::string e = ext_of(f.name);
		if (e == ".msu" && i > 0 && f.name == base + ".msu") *msu = (int)i;
		if (e == ".pcm" && f.name.size() > base.size() + 5 && f.name.compare(0, base.size() + 1, base + "-") == 0)
		{
			std::string num = f.name.substr(base.size() + 1, f.name.size() - base.size() - 5);
			bool digits = !num.empty() && num.size() <= 5;
			for (char ch : num) digits = digits && ch >= '0' && ch <= '9';
			if (digits) (*tracks)[atoi(num.c_str())] = (int)i;
		}
	}
}

void BsxProgramGet::run_kept(const std::string &title)
{
	std::string dir = games_ + "/Programs";
	mkdir(dir.c_str(), 0755);
	dir += "/" + bsx_program_folder(title.empty() ? files_[0].name : title);
	mkdir(dir.c_str(), 0755);
	struct stat st;
	if (stat(dir.c_str(), &st) != 0 || !S_ISDIR(st.st_mode)) return fail("Cannot make the folder\nfor it on the SD card.");

	// what is on the card already, the .msu and the tracks by number
	dir_ = dir;
	tags_ = read_tags(dir_);
	avail_.reset(new std::atomic<uint64_t>[files_.size()]);
	complete_.reset(new std::atomic<bool>[files_.size()]);
	uint64_t total = 0, kept = 0, have;
	for (size_t i = 0; i < files_.size(); i++)
	{
		const BsxProgramFile &f = files_[i];
		total += f.size;
		bool whole = tags_[f.name] == f.tag && file_size(path_of(i, false), &have) && have == f.size;
		complete_[i] = whole;
		avail_[i] = 0;
		if (whole) avail_[i] = f.size;
		else
		{
			tags_.erase(f.name);
			if (tags_[f.name + ".part"] == f.tag && file_size(path_of(i, true), &have) && have <= f.size) avail_[i] = have;
			else tags_.erase(f.name + ".part");
		}
		kept += avail_[i];
	}
	sort_files(files_, &msu_, &tracks_);
	write_tags();
	total_ = total;
	done_ = kept;
	need_ = files_[0].size + (msu_ >= 0 ? std::min<uint64_t>(files_[msu_].size, HEAD) : 0);
	{
		std::lock_guard<std::mutex> g(mu_);
		game_ = path_of(0, false);
	}
	known_ = true;

	// the start: the game file, and the .msu's first part
	if (!complete_[0] && !fetch(0, files_[0].size, true)) return;
	if (msu_ >= 0 && !complete_[msu_])
	{
		uint64_t head = std::min<uint64_t>(files_[msu_].size, HEAD);
		do if (!fetch((size_t)msu_, head, true)) return;   // (an empty one: made here)
		while (!complete_[msu_] && avail_[msu_] < head);
	}
	state_ = READY;

	// the rest while it plays: a track asked for, the .msu, that track, the others
	unsigned fails = 0;
	for (;;)
	{
		if (stop_) return;
		ddr_service();
		if (stop_) return;
		int t = want_;
		bool ok = true, any = true;
		if (t >= 0 && !complete_[t] && avail_[t] < want_pos_ + AHEAD) ok = fetch((size_t)t, want_pos_ + AHEAD, false);
		else if (msu_ >= 0 && !complete_[msu_]) ok = fetch((size_t)msu_, files_[msu_].size, false);
		else if (t >= 0 && !complete_[t]) ok = fetch((size_t)t, files_[t].size, false);
		else
		{
			any = false;
			for (size_t i = 0; i < files_.size(); i++)
				if (!complete_[i]) { any = true; ok = fetch(i, files_[i].size, false); break; }
		}
		if (stop_) return;
		if (!ok)
		{
			// the server or the card: again in a while
			for (unsigned k = 0; k < std::min(30u, 2u << std::min(fails, 4u)) * 10 && !stop_; k++)
				std::this_thread::sleep_for(std::chrono::milliseconds(100));
			fails++;
			continue;
		}
		fails = 0;
		if (any) continue;
		state_ = DONE;
		// all on the card: the thread ends once DDR3 has the .msu too (its
		// game gives the place when it loads)
		if (msu_ < 0 || files_[msu_].size == 0) return;
		{
			std::lock_guard<std::mutex> g(ddr_mu_);
			if (ddr_ && !ddr_new_ && ddr_filled_ >= files_[msu_].size) return;
		}
		std::this_thread::sleep_for(std::chrono::milliseconds(50));
	}
}

// ---- not kept: a broadcast ----

// file i from byte from (HTTP Range): sink(data, n, its offset) as it comes,
// until it returns false; the HTTP code (0: no answer)
int BsxProgramGet::get_range(size_t i, uint64_t from, const std::function<bool(const char *, size_t, uint64_t)> &sink)
{
	const BsxProgramFile &f = files_[i];
	std::string q = "key=" + http_url_enc(key_) + "&id=" + http_url_enc(id_) + "&name=" + http_url_enc(f.name);
	std::string hd, extra = from ? "Range: bytes=" + std::to_string((unsigned long long)from) + "-\r\n" : "";
	if (from) ranges_++;
	uint64_t at = from, skip = 0, recv = 0;
	bool first = true;
	const uint64_t t0 = mono_ms();
	return http_stream(host_, port_, "/bsx/program/file?" + q,
		[&](const char *d, size_t n) {
			if (first)
			{
				first = false;
				int sc = 0;
				if (from && sscanf(hd.c_str(), "HTTP/1.%*d %d", &sc) == 1 && sc == 200) skip = from;   // (it came whole)
			}
			if (skip)
			{
				size_t k = (size_t)std::min<uint64_t>(skip, n);
				skip -= k;
				d += k;
				n -= k;
				if (!n) return !stop_.load();
			}
			if (at + n > f.size) return false;
			if (test_rate)
			{
				recv += n;
				uint64_t due = t0 + recv * 1000 / test_rate;
				while (!stop_ && mono_ms() < due) std::this_thread::sleep_for(std::chrono::milliseconds(2));
			}
			bool more = sink(d, n, at);
			at += n;
			return more && !stop_;
		}, [this] { return stop_.load(); }, &hd, extra);
}

// the .msu's first HEAD bytes into head_ (they go into DDR3 when the game
// gives the place, again at each new place)
bool BsxProgramGet::fetch_head()
{
	const uint64_t want = std::min<uint64_t>(files_[msu_].size, HEAD);
	for (unsigned tries = 0; avail_[msu_] < want; tries++)
	{
		if (tries == 4) { fail("Getting " + files_[msu_].name.substr(0, 40) + "\nstopped: pick it again\nto go on."); return false; }
		int c = get_range((size_t)msu_, avail_[msu_], [&](const char *d, size_t n, uint64_t at) {
			if (at != avail_[msu_]) return false;
			size_t k = (size_t)std::min<uint64_t>(n, want - at);
			{
				std::lock_guard<std::mutex> g(ddr_mu_);
				head_.insert(head_.end(), d, d + k);
			}
			avail_[msu_] += k;
			done_ += k;
			return avail_[msu_] < want;
		});
		if (stop_) return false;
		if (c != 200 && c != 206 && avail_[msu_] < want) { fail("No answer from the server."); return false; }
	}
	return true;
}

// a new place in DDR3: the .msu's start into it, zeros after (what is not
// there yet reads as silence and black, not an older game's data)
void BsxProgramGet::ddr_fill()
{
	const uint64_t size = files_[msu_].size;
	for (;;)
	{
		if (stop_ || yield((size_t)msu_)) return;
		std::lock_guard<std::mutex> g(ddr_mu_);
		if (!ddr_) return;
		if (ddr_new_)
		{
			ddr_new_ = false;
			ddr_copy(0, head_.data(), head_.size());
			ddr_filled_ = head_.size();
			zeroed_ = head_.size();
			avail_[msu_] = head_.size();
			complete_[msu_] = head_.size() >= size;
		}
		uint64_t z = std::max<uint64_t>(zeroed_, ddr_filled_);
		if (z >= size) return;
		size_t n = (size_t)std::min<uint64_t>(size - z, 4u << 20);
		ddr_copy(z, nullptr, n);
		zeroed_ = z + n;
	}
}

// the .msu on from what DDR3 has, straight into it, until all of it is
// there or a track needs the line; false: no answer
bool BsxProgramGet::fetch_msu()
{
	const uint64_t size = files_[msu_].size;
	uint64_t from;
	{
		std::lock_guard<std::mutex> g(ddr_mu_);
		if (!ddr_ || ddr_new_) return true;
		from = ddr_filled_;
	}
	if (from >= size) { complete_[msu_] = true; return true; }
	bool moved = false;
	int c = get_range((size_t)msu_, from, [&](const char *d, size_t n, uint64_t at) {
		{
			std::lock_guard<std::mutex> g(ddr_mu_);
			if (!ddr_ || ddr_new_ || ddr_filled_ != at) { moved = true; return false; }
			ddr_copy(at, d, n);
			ddr_filled_ = at + n;
		}
		avail_[msu_] = at + n;
		done_ += n;
		if (yield((size_t)msu_)) { moved = true; return false; }
		return true;
	});
	if (stop_) return false;
	{
		std::lock_guard<std::mutex> g(ddr_mu_);
		if (!ddr_new_ && ddr_filled_ >= size) complete_[msu_] = true;
	}
	return moved || c == 200 || c == 206;
}

// bytes of track i in memory from pos on, without a gap (to its end at most)
uint64_t BsxProgramGet::ahead(int i, uint64_t pos)
{
	const uint64_t size = files_[i].size;
	auto it = mem_.find(i);
	if (it == mem_.end() || pos >= size) return 0;
	uint64_t at = pos;
	for (uint64_t k = pos / CHUNK; at < size; k++)
	{
		auto c = it->second.chunk.find(k);
		if (c == it->second.chunk.end()) break;
		at = k * CHUNK + c->second.size();
	}
	return at > pos ? at - pos : 0;
}

bool BsxProgramGet::track_needs(int i)
{
	const uint64_t size = files_[i].size, pos = want_pos_;
	if (pos >= size) return false;
	std::lock_guard<std::mutex> g(trk_mu_);
	return ahead(i, pos) < std::min<uint64_t>(AHEAD, size - pos);
}

// memory back under CACHE: other tracks first, then what track i played
// (not its start nor from its loop point on), never what is ahead
void BsxProgramGet::evict(int i)
{
	const uint64_t cap = test_cache ? test_cache : CACHE;
	while (mem_bytes_ > cap)
	{
		bool gone = false;
		for (auto &t : mem_)
		{
			if (t.first == i || t.second.chunk.empty()) continue;
			auto c = std::prev(t.second.chunk.end());
			mem_bytes_ -= c->second.size();
			t.second.chunk.erase(c);
			gone = true;
			break;
		}
		if (gone) continue;
		TrackMem &m = mem_[i];
		const uint64_t now = want_pos_ / CHUNK, loop = m.loop / CHUNK, loop_end = (m.loop + LOOP_KEEP) / CHUNK;
		for (auto c = m.chunk.begin(); c != m.chunk.end(); ++c)
		{
			uint64_t k = c->first;
			if (k == 0 || k + 1 >= now || (m.loop && k >= loop && k <= loop_end)) continue;
			mem_bytes_ -= c->second.size();
			m.chunk.erase(c);
			gone = true;
			break;
		}
		if (!gone) return;   // (all of it wanted)
	}
}

// track i from the first piece missing where it plays on, a piece at a time,
// until AHEAD is there, it plays elsewhere (a seek: the next turn starts
// there) or another track is wanted; false: no answer
bool BsxProgramGet::fetch_track(int i)
{
	const uint64_t size = files_[i].size, pos = want_pos_;
	uint64_t from;
	{
		std::lock_guard<std::mutex> g(trk_mu_);
		TrackMem &m = mem_[i];
		uint64_t k = pos / CHUNK;
		while (k * CHUNK < size && m.chunk.count(k)) k++;
		from = k * CHUNK;
	}
	if (from >= size || from >= pos + AHEAD) return true;
	std::vector<uint8_t> cur;
	cur.reserve(CHUNK);
	uint64_t cur_at = from;
	bool moved = false;
	int c = get_range((size_t)i, from, [&](const char *d, size_t n, uint64_t) {
		while (n)
		{
			size_t k = std::min(n, CHUNK - cur.size());
			cur.insert(cur.end(), d, d + k);
			d += k;
			n -= k;
			if (cur.size() < CHUNK && cur_at + cur.size() < size) continue;
			// a whole piece
			const uint64_t idx = cur_at / CHUNK, len = cur.size();
			bool next_there;
			{
				std::lock_guard<std::mutex> g(trk_mu_);
				TrackMem &m = mem_[i];
				if (idx == 0 && cur.size() >= 8 && memcmp(cur.data(), "MSU1", 4) == 0)
					m.loop = 8 + 4 * (uint64_t)(cur[4] | cur[5] << 8 | cur[6] << 16 | (uint32_t)cur[7] << 24);
				if (!m.chunk.count(idx))
				{
					mem_bytes_ += len;
					m.chunk[idx].swap(cur);
				}
				evict(i);
				next_there = m.chunk.count(idx + 1) != 0;
			}
			done_ += len;
			cur.clear();
			cur.reserve(CHUNK);
			cur_at += len;
			// on while it is wanted here and short of AHEAD past where it plays
			const uint64_t p = want_pos_;
			if (want_ != i) { moved = true; return false; }
			{
				std::lock_guard<std::mutex> g(trk_mu_);
				if (p / CHUNK != cur_at / CHUNK && !mem_[i].chunk.count(p / CHUNK)) { moved = true; return false; }   // a seek
			}
			if (cur_at >= size || cur_at >= p + AHEAD || next_there) return false;
		}
		return true;
	});
	if (stop_) return false;
	return moved || c == 200 || c == 206;
}

void BsxProgramGet::run_broadcast()
{
	// a folder in RAM for its game file; other programs' go
	mkdir(ram_.c_str(), 0755);
	if (DIR *d = opendir(ram_.c_str()))
	{
		while (struct dirent *e = readdir(d))
		{
			std::string n = e->d_name;
			if (n == "." || n == ".." || n == id_) continue;
			std::string sub = ram_ + "/" + n;
			if (DIR *s = opendir(sub.c_str()))
			{
				while (struct dirent *f = readdir(s)) if (f->d_name[0] != '.' || strlen(f->d_name) > 2) unlink((sub + "/" + f->d_name).c_str());
				closedir(s);
			}
			rmdir(sub.c_str());
		}
		closedir(d);
	}
	dir_ = ram_ + "/" + id_;
	mkdir(dir_.c_str(), 0755);
	struct stat st;
	if (stat(dir_.c_str(), &st) != 0 || !S_ISDIR(st.st_mode)) return fail("Cannot make a folder\nin memory for it.");
	tags_ = read_tags(dir_);
	avail_.reset(new std::atomic<uint64_t>[files_.size()]);
	complete_.reset(new std::atomic<bool>[files_.size()]);
	uint64_t total = 0, have;
	for (size_t i = 0; i < files_.size(); i++)
	{
		total += files_[i].size;
		avail_[i] = 0;
		complete_[i] = false;
	}
	// the game file: there already when it is the same (played again)
	if (tags_[files_[0].name] == files_[0].tag && file_size(path_of(0, false), &have) && have == files_[0].size)
	{
		avail_[0] = have;
		complete_[0] = true;
	}
	else tags_.clear();
	sort_files(files_, &msu_, &tracks_);
	total_ = total;
	done_ = avail_[0].load();
	need_ = files_[0].size + (msu_ >= 0 ? std::min<uint64_t>(files_[msu_].size, HEAD) : 0);
	{
		std::lock_guard<std::mutex> g(mu_);
		game_ = path_of(0, false);
	}
	known_ = true;

	// the start: the game file, and the .msu's first part
	if (!complete_[0] && !fetch(0, files_[0].size, true)) return;
	if (msu_ >= 0 && !fetch_head()) return;
	state_ = READY;

	// while it plays: a track asked for first, the .msu into DDR3; done when
	// DDR3 has the .msu, the tracks still streamed
	unsigned fails = 0;
	for (;;)
	{
		if (stop_) return;
		if (msu_ >= 0) ddr_fill();
		if (stop_) return;
		int t = want_;
		bool ok = true, busy = false, attached;
		{
			std::lock_guard<std::mutex> g(ddr_mu_);
			attached = ddr_ != nullptr && !ddr_new_;
		}
		if (t >= 0)
		{
			// what was played goes as it plays on
			std::lock_guard<std::mutex> g(trk_mu_);
			evict(t);
		}
		if (t >= 0 && track_needs(t)) { busy = true; ok = fetch_track(t); }
		else if (msu_ >= 0 && attached && !complete_[msu_]) { busy = true; ok = fetch_msu(); }
		if (stop_) return;
		if (state_ == READY && (msu_ < 0 || complete_[msu_])) state_ = DONE;
		if (!ok)
		{
			for (unsigned k = 0; k < std::min(30u, 2u << std::min(fails, 4u)) * 10 && !stop_; k++)
				std::this_thread::sleep_for(std::chrono::milliseconds(100));
			fails++;
			continue;
		}
		fails = 0;
		if (!busy) std::this_thread::sleep_for(std::chrono::milliseconds(10));
	}
}

uint64_t BsxProgramGet::cached()
{
	std::lock_guard<std::mutex> g(trk_mu_);
	return mem_bytes_;
}

bool BsxProgramGet::has_msu()
{
	return known_ && msu_ >= 0;
}

uint64_t BsxProgramGet::msu_size()
{
	return has_msu() ? files_[msu_].size : 0;
}

void BsxProgramGet::attach_ddr(uint8_t *mem, uint32_t phys)
{
	std::lock_guard<std::mutex> g(ddr_mu_);
	ddr_ = mem;
	ddr_phys_ = phys;
	ddr_new_ = true;
}

bool BsxProgramGet::track(int n, uint64_t *size)
{
	if (!known_) return false;
	auto it = tracks_.find(n);
	if (it == tracks_.end()) return false;
	if (size) *size = files_[it->second].size;
	return true;
}

void BsxProgramGet::track_want(int n)
{
	if (!known_) return;
	auto it = tracks_.find(n);
	if (it == tracks_.end()) return;
	want_pos_ = 0;
	want_ = it->second;
}

bool BsxProgramGet::track_ready(int n)
{
	if (!known_) return false;
	auto it = tracks_.find(n);
	if (it == tracks_.end()) return false;
	int i = it->second;
	if (!keep_)
	{
		std::lock_guard<std::mutex> g(trk_mu_);
		return files_[i].size == 0 || ahead(i, 0) >= std::min<uint64_t>(files_[i].size, CHUNK);
	}
	return complete_[i] || avail_[i] >= std::min<uint64_t>(files_[i].size, WRITE);
}

size_t BsxProgramGet::track_read(int n, uint64_t off, uint8_t *buf, size_t len)
{
	if (!known_) return 0;
	auto it = tracks_.find(n);
	if (it == tracks_.end()) return 0;
	int i = it->second;
	const uint64_t size = files_[i].size;
	if (want_ == i) want_pos_ = off;
	if (off >= size)
	{
		memset(buf, 0, len);
		return len;
	}
	uint64_t end = std::min<uint64_t>(off + len, size);
	if (!keep_)
	{
		std::lock_guard<std::mutex> g(trk_mu_);
		auto m = mem_.find(i);
		if (m == mem_.end()) return 0;
		for (uint64_t at = off; at < end; )
		{
			auto c = m->second.chunk.find(at / CHUNK);
			if (c == m->second.chunk.end()) return 0;
			uint64_t in = at % CHUNK, n = std::min<uint64_t>(end - at, c->second.size() - std::min<uint64_t>(in, c->second.size()));
			if (!n) return 0;
			memcpy(buf + (at - off), c->second.data() + in, (size_t)n);
			at += n;
		}
		if (end - off < len) memset(buf + (end - off), 0, len - (size_t)(end - off));
		return len;
	}
	bool whole = complete_[i];
	if (!whole && avail_[i] < end) return 0;
	int &fd = readers_.emplace(i, -1).first->second;
	if (fd < 0) fd = open(path_of(i, !whole).c_str(), O_RDONLY);
	if (fd < 0 && !whole) fd = open(path_of(i, false).c_str(), O_RDONLY);   // (renamed meanwhile)
	if (fd < 0) return 0;
	size_t want = (size_t)(end - off);
	ssize_t r = pread(fd, buf, want, (off_t)off);
	if (r != (ssize_t)want) return 0;
	if (want < len) memset(buf + want, 0, len - want);
	return len;
}

// the program whose game plays now; the one before lives on until the next
// game's snes_msu_init lets go of it (bsx_program_playing)
static BsxProgramGet *playing, *previous;

void bsx_program_play(BsxProgramGet *p)
{
	if (p == playing) return;
	if (previous != playing) delete previous;
	previous = playing;
	playing = p;
}

BsxProgramGet *bsx_program_playing(const char *game)
{
	if (previous != playing) delete previous;
	previous = nullptr;
	if (playing && game && playing->game_path() == game) return playing;
	delete playing;
	playing = nullptr;
	return nullptr;
}
