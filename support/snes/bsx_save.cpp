// The BS-X BIOS's save (SPEC 16.7): see bsx_save.h.

#include "bsx_save.h"

#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <strings.h>
#include <sys/stat.h>
#include <unistd.h>
#include <algorithm>

uint16_t bsx_sram_sum(const uint8_t *rec)
{
	// the BIOS ($80:C9AA) sums with FF FF 00 00 at 2..5; a sealed record's
	// complement and checksum there add up to the same
	static const uint8_t at[4] = { 0xFF, 0xFF, 0x00, 0x00 };
	uint16_t s = 0;
	for (size_t i = 0; i < BSX_REC_SIZE; i++)
		s = (uint16_t)(s + ((i >= 2 && i <= 5) ? at[i - 2] : rec[i]));
	return s;
}

bool bsx_sram_valid(const uint8_t *rec)
{
	if (rec[0] != 'S' || rec[1] != 'G') return false;
	uint16_t s = bsx_sram_sum(rec);
	uint16_t sum = rec[4] | rec[5] << 8, inv = rec[2] | rec[3] << 8;
	return sum == s && inv == (uint16_t)~s;
}

// seal: the checksum and its complement, and the copy at 3000h ($80:C9AA, $80:CA1B)
static void seal(uint8_t *sram)
{
	uint16_t s = bsx_sram_sum(sram);
	sram[2] = (uint8_t)~s;
	sram[3] = (uint8_t)(~s >> 8);
	sram[4] = (uint8_t)s;
	sram[5] = (uint8_t)(s >> 8);
	memcpy(sram + BSX_REC_SIZE, sram, BSX_REC_SIZE);
}

size_t bsx_name_code(const char *name, uint8_t out[BSX_NAME_FIELD])
{
	// the BIOS's name entry ($94:BAE1): full-width Shift-JIS; no underscore
	// there, so _ becomes the minus sign
	memset(out, 0, BSX_NAME_FIELD);
	size_t n = 0, chars = 0;
	for (const char *p = name; *p && chars < BSX_NAME_MAX; p++)
	{
		char c = *p;
		uint8_t hi = 0x82, lo;
		if (c >= 'A' && c <= 'Z') lo = (uint8_t)(0x60 + (c - 'A'));
		else if (c >= 'a' && c <= 'z') lo = (uint8_t)(0x81 + (c - 'a'));
		else if (c >= '0' && c <= '9') lo = (uint8_t)(0x4F + (c - '0'));
		else if (c == ' ') { hi = 0x81; lo = 0x40; }
		else if (c == '.') { hi = 0x81; lo = 0x44; }
		else if (c == '-' || c == '_') { hi = 0x81; lo = 0x7C; }
		else continue;
		out[n++] = hi;
		out[n++] = lo;
		chars++;
	}
	return n;
}

bool bsx_sram_put_name(uint8_t *sram, size_t size, const char *name)
{
	if (size < 2 * BSX_REC_SIZE || !bsx_sram_valid(sram)) return false;
	bsx_name_code(name, sram + BSX_NAME_AT);
	seal(sram);
	return true;
}

// The BIOS's code that makes a new record, as Main knows it (the BIOS file
// is LoROM: $bb:aaaa is at (bb & 7F) * 8000h + (aaaa & 7FFFh)). "??" are the
// values Main reads there. Another BIOS (its code elsewhere or otherwise):
// no new record from Main.
struct Code { uint8_t bank; uint16_t addr; const char *bytes; };
static const Code new_record[] = {
	// $80:C957, a blank SRAM: zeros, the defaults, six words, "SG", two tables, sealed
	{ 0x80, 0xC957, "22 8F C9 80 22 FF BC 94 AD 8E C9 8F 74 59 10 8F 78 59 10 8F 7C 59 10 8F 80 59 10 "
	                "8F 84 59 10 8F 88 59 10 A9 53 47 8F 00 50 10 22 D7 C5 81 22 BC C5 80 22 AA C9 80" },
	// $80:C98F: 0..2FFFh zero
	{ 0x80, 0xC98F, "08 C2 30 A9 00 00 A2 FE 0F 9F 00 50 10 9F 00 50 11 9F 00 50 12 CA CA 10 F0 28 6B" },
	// $94:BCFF: 6..973h zero, the money at 1Eh, a pointer at 96Ah and one at 96Dh, sealed
	{ 0x94, 0xBCFF, "08 8B F4 00 10 AB AB E2 20 C2 10 A2 6D 09 A9 00 9D 06 50 CA 10 FA "
	                "A2 ?? ?? 8E 1E 50 A2 ?? ?? 8E 6A 59 A9 ?? 8D 6C 59 A2 ?? ?? 8E 6D 59 A9 ?? 8D 6F 59 "
	                "AB 22 AA C9 80 28 6B" },
	// $81:C5D7: 202h bytes from $81:C5E9 to 0CA0h
	{ 0x81, 0xC5D7, "DA A2 00 02 BF E9 C5 81 9F A0 5C 10 CA CA 10 F4 FA 6B" },
	// $80:C5BC: 314h bytes from $80:C5D0 to 098Ch
	{ 0x80, 0xC5BC, "08 C2 30 A2 12 03 BF D0 C5 80 9F 8C 59 10 CA CA 10 F4 28 6B" },
};

static size_t lorom(uint8_t bank, uint16_t addr) { return ((size_t)(bank & 0x7F) << 15) | (addr & 0x7FFF); }

// matches: the BIOS has these bytes at bank:addr; the "??" bytes appended to got
static bool matches(const std::vector<uint8_t> &rom, const Code &c, std::vector<uint8_t> *got)
{
	size_t at = lorom(c.bank, c.addr);
	for (const char *p = c.bytes; *p; )
	{
		while (*p == ' ') p++;
		if (!*p) break;
		if (at >= rom.size()) return false;
		if (p[0] == '?') got->push_back(rom[at]);
		else if (rom[at] != (uint8_t)strtoul(std::string(p, 2).c_str(), nullptr, 16)) return false;
		at++;
		p += 2;
	}
	return true;
}

bool bsx_sram_new(uint8_t *sram, const std::vector<uint8_t> &bios, const char *name)
{
	// (a copier's 512 bytes first)
	std::vector<uint8_t> cut;
	const std::vector<uint8_t> *rom = &bios;
	if ((bios.size() & 0x3FF) == 0x200) { cut.assign(bios.begin() + 0x200, bios.end()); rom = &cut; }
	std::vector<uint8_t> v;
	for (const Code &c : new_record) if (!matches(*rom, c, &v)) return false;
	const size_t words = lorom(0x80, 0xC98E), tab1 = lorom(0x81, 0xC5E9), tab2 = lorom(0x80, 0xC5D0);
	if (v.size() != 8 || rom->size() < words + 2 || rom->size() < tab1 + 0x202 || rom->size() < tab2 + 0x314) return false;

	memset(sram, 0, BSX_SRAM_SIZE);
	sram[0x1E] = v[0];                     // the money (5000)
	sram[0x1F] = v[1];
	sram[0x96A] = v[2];                    // two long pointers
	sram[0x96B] = v[3];
	sram[0x96C] = v[4];
	sram[0x96D] = v[5];
	sram[0x96E] = v[6];
	sram[0x96F] = v[7];
	for (size_t a = 0x974; a <= 0x988; a += 4)   // LDA $C98E: the BIOS's own two bytes there (bank $80 at the start)
		memcpy(sram + a, rom->data() + words, 2);
	sram[0] = 'S';
	sram[1] = 'G';
	memcpy(sram + 0xCA0, rom->data() + tab1, 0x202);
	memcpy(sram + 0x98C, rom->data() + tab2, 0x314);
	bsx_name_code(name, sram + BSX_NAME_AT);   // the name entry ($94:BA82)
	seal(sram);
	return true;
}

// read_file: false when it cannot be read; a missing file (and only that) is
// read as none (*exists false): an unreadable save is never taken for a new one
static bool read_file(const std::string &path, std::vector<uint8_t> *d, size_t max, bool *exists)
{
	d->clear();
	*exists = false;
	FILE *f = fopen(path.c_str(), "rb");
	if (!f) return errno == ENOENT;
	*exists = true;
	struct stat st {};
	bool ok = fstat(fileno(f), &st) == 0 && st.st_size >= 0 && (size_t)st.st_size <= max;
	if (ok)
	{
		d->resize((size_t)st.st_size);
		ok = d->empty() || fread(d->data(), 1, d->size(), f) == d->size();
	}
	fclose(f);
	return ok;
}

static bool blank(const std::vector<uint8_t> &d)
{
	if (d.empty()) return true;
	for (uint8_t b : d) if (b != d[0]) return false;
	return d[0] == 0x00 || d[0] == 0xFF;
}

// sync_dir: the folder's entries to the card (the rename stays after a power cut)
static void sync_dir(const std::string &file)
{
	size_t slash = file.rfind('/');
	std::string dir = slash == std::string::npos ? "." : file.substr(0, slash);
	int fd = open(dir.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
	if (fd >= 0) { fsync(fd); close(fd); }
}

// written whole to .new, flushed, then renamed: a power cut leaves the old
// save or the new one, never half of it
static bool write_whole(const std::string &path, const std::vector<uint8_t> &d)
{
	std::string tmp = path + ".new";
	int fd = open(tmp.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
	if (fd < 0) return false;
	bool ok = write(fd, d.data(), d.size()) == (ssize_t)d.size() && fsync(fd) == 0;
	close(fd);
	if (!ok || rename(tmp.c_str(), path.c_str()) != 0)
	{
		unlink(tmp.c_str());
		return false;
	}
	sync_dir(path);
	return true;
}

// the list of the BS-X saves Main has seen (one path a line)
static std::vector<std::string> read_list(const std::string &list)
{
	std::vector<std::string> out;
	std::vector<uint8_t> d;
	bool have;
	if (list.empty() || !read_file(list, &d, 1 << 20, &have) || !have) return out;
	std::string text(d.begin(), d.end()), line;
	for (size_t i = 0; i <= text.size(); i++)
	{
		if (i == text.size() || text[i] == '\n')
		{
			if (!line.empty() && line.back() == '\r') line.pop_back();
			if (!line.empty() && std::find(out.begin(), out.end(), line) == out.end()) out.push_back(line);
			line.clear();
		}
		else line += text[i];
	}
	return out;
}

static void write_list(const std::string &list, const std::vector<std::string> &paths)
{
	std::string text;
	for (const std::string &p : paths) text += p + "\n";
	write_whole(list, std::vector<uint8_t>(text.begin(), text.end()));
}

static time_t mtime_of(const std::string &path)
{
	struct stat st;
	return stat(path.c_str(), &st) == 0 && S_ISREG(st.st_mode) ? st.st_mtime : -1;
}

std::string bsx_save_prepare(const std::string &sav, const char *name, const std::string &bios, const std::string &list, std::string *why)
{
	std::string w;
	if (!why) why = &w;
	why->clear();
	uint8_t code[BSX_NAME_FIELD];
	size_t n = name ? bsx_name_code(name, code) : 0;

	std::vector<uint8_t> d;
	bool exists;
	if (!read_file(sav, &d, 1 << 20, &exists)) { *why = "cannot read the save"; return ""; }
	bool empty = blank(d);
	if (!empty && d.size() != BSX_SRAM_SIZE) { *why = "not a BS-X save (its size)"; return ""; }
	// the BIOS takes the copy when the record is damaged: only a valid one is changed
	if (!empty && !bsx_sram_valid(d.data())) { *why = "the record is damaged (the BIOS mends it)"; return ""; }

	// the newest valid record among the BS-X saves Main knows (a game played
	// since, with Autosave or Save Backup RAM): progress goes with the player
	std::vector<std::string> paths = read_list(list);
	bool listed = std::find(paths.begin(), paths.end(), sav) != paths.end();
	time_t mine = empty ? -1 : mtime_of(sav);
	std::vector<uint8_t> best;
	time_t best_t = mine;
	std::vector<std::string> kept;
	for (const std::string &p : paths)
	{
		time_t t = mtime_of(p);
		if (t < 0) continue;                        // gone: off the list
		kept.push_back(p);
		if (p == sav || t <= best_t) continue;
		std::vector<uint8_t> o;
		bool have;
		if (read_file(p, &o, 1 << 20, &have) && have && o.size() == BSX_SRAM_SIZE && bsx_sram_valid(o.data()))
		{
			best.swap(o);
			best_t = t;
		}
	}
	if (!listed) kept.push_back(sav);
	if (kept != paths && !list.empty()) write_list(list, kept);

	std::string did;
	// (a blank 32 KB save keeps its own bytes past the record, as the core would)
	std::vector<uint8_t> out = d.size() == BSX_SRAM_SIZE ? d : std::vector<uint8_t>(BSX_SRAM_SIZE, 0);
	if (!best.empty() && (empty || memcmp(out.data(), best.data(), 2 * BSX_REC_SIZE)))
	{
		memcpy(out.data(), best.data(), 2 * BSX_REC_SIZE);   // the record and its copy; 6000h- stays the game's
		did = "shared";
	}
	else if (empty)
	{
		if (!n) { *why = "no name, no record to share"; return ""; }
		std::vector<uint8_t> rom;
		bool have;
		if (bios.empty() || !read_file(bios, &rom, 8 << 20, &have) || !have) { *why = "no BIOS file to make a record from"; return ""; }
		if (!bsx_sram_new(out.data(), rom, name)) { *why = "not a BIOS whose new record Main knows"; return ""; }
		if (!write_whole(sav, out)) { *why = "cannot write the save"; return ""; }
		return "new";
	}
	if (n && memcmp(out.data() + BSX_NAME_AT, code, n + 1))
	{
		bsx_sram_put_name(out.data(), out.size(), name);
		did += did.empty() ? "name" : "+name";
	}
	if (did.empty() || (!empty && out == d)) return "same";
	if (!write_whole(sav, out)) { *why = "cannot write the save"; return ""; }
	return did;
}

bool bsx_rom_is_bsx(const std::string &path)
{
	const char *ext = strrchr(path.c_str(), '.');
	if (ext && !strcasecmp(ext, ".bs")) return true;
	FILE *f = fopen(path.c_str(), "rb");
	if (!f) return false;
	struct stat st {};
	char hdr[21] = {};
	bool yes = false;
	if (fstat(fileno(f), &st) == 0)
	{
		long at = 0x7FC0 + ((st.st_size & 0x3FF) == 0x200 ? 0x200 : 0);
		yes = st.st_size > at + 21 && fseek(f, at, SEEK_SET) == 0 && fread(hdr, 1, 21, f) == 21 &&
		      !memcmp(hdr, "Satellaview BS-X     ", 21);
	}
	fclose(f);
	return yes;
}
