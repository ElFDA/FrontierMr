// T3: the BS-X BIOS's save gets netplay.ini's name (support/snes/bsx_save.cpp,
// SPEC 16.7): the name as the BIOS keeps it, the record's checksum and copy,
// a new record built from a BIOS (a made-up one with the BIOS's code where
// the real one has it), another BIOS refused, a valid record's name changed
// and left alone when it is the same, a damaged record or another size never
// touched, the BS-X games found.
// With NP_BSX_BIOS=<the real BIOS> and NP_BSX_REF=<the record the BIOS made
// itself for a name, NP_BSX_REF_NAME> also: Main's new record is that one.
#include "../../snes/bsx_save.h"
#include "fake_bsx_bios.h"

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#include <vector>

static int checks = 0, fails = 0;
#define CHECK(c, ...) do { checks++; if (!(c)) { printf("FAIL %s:%d: ", __FILE__, __LINE__); printf(__VA_ARGS__); printf("\n"); fails++; } } while (0)

static std::vector<uint8_t> slurp(const std::string &p)
{
	std::vector<uint8_t> d;
	if (FILE *f = fopen(p.c_str(), "rb"))
	{
		uint8_t b[4096];
		size_t n;
		while ((n = fread(b, 1, sizeof(b), f)) > 0) d.insert(d.end(), b, b + n);
		fclose(f);
	}
	return d;
}

static void spit(const std::string &p, const std::vector<uint8_t> &d)
{
	FILE *f = fopen(p.c_str(), "wb");
	if (!f) return;
	if (!d.empty()) fwrite(d.data(), 1, d.size(), f);
	fclose(f);
}

// reseal: the checksum and the copy again after the test changed a byte (as the BIOS does)
static void reseal(std::vector<uint8_t> &d)
{
	uint16_t s = bsx_sram_sum(d.data());
	d[2] = (uint8_t)~s;
	d[3] = (uint8_t)(~s >> 8);
	d[4] = (uint8_t)s;
	d[5] = (uint8_t)(s >> 8);
	memcpy(d.data() + BSX_REC_SIZE, d.data(), BSX_REC_SIZE);
}

static size_t lorom(unsigned bank, unsigned addr) { return fake_bsx_lorom(bank, addr); }

int main()
{
	char dir[] = "/tmp/np-bsxsave-XXXXXX";
	if (!mkdtemp(dir)) { printf("FAIL: no temp folder\n"); return 1; }
	std::string sav = std::string(dir) + "/game.sav", bios = std::string(dir) + "/bsx_bios.rom";
	uint8_t code[BSX_NAME_FIELD];

	// the name as the BIOS keeps it: full-width Shift-JIS (Ａ 8260, ａ 8281, ０ 824F, space 8140, ． 8144, − 817C)
	size_t n = bsx_name_code("Ab 0.-_x", code);
	static const uint8_t want[] = { 0x82, 0x60, 0x82, 0x82, 0x81, 0x40, 0x82, 0x4F, 0x81, 0x44, 0x81, 0x7C, 0x81, 0x7C, 0x82, 0x98 };
	CHECK(n == sizeof(want) && !memcmp(code, want, n) && code[n] == 0, "the name's bytes (%zu)", n);
	// at most 10 characters (the BIOS's own name entry), zeros to the end of the field
	n = bsx_name_code("Christopher1", code);
	CHECK(n == 20 && code[20] == 0 && code[21] == 0 && code[18] == 0x82 && code[19] == 0x85, "10 characters: %zu", n);
	CHECK(bsx_name_code("", code) == 0 && bsx_name_code("åäö", code) == 0, "nothing to write");

	// a new record from a made-up BIOS: the BIOS's defaults, the name, sealed, the copy
	std::vector<uint8_t> rom = fake_bsx_bios(), s(BSX_SRAM_SIZE, 0x55);
	CHECK(bsx_sram_new(s.data(), rom, "Alex"), "a new record from the BIOS");
	CHECK(bsx_sram_valid(s.data()) && s[0] == 'S' && s[1] == 'G', "the new record is not valid");
	CHECK(!memcmp(s.data(), s.data() + BSX_REC_SIZE, BSX_REC_SIZE), "the copy differs");
	bsx_name_code("Alex", code);
	CHECK(!memcmp(s.data() + BSX_NAME_AT, code, BSX_NAME_FIELD), "the name");
	CHECK(s[0x1E] == 0x88 && s[0x1F] == 0x13, "the money: %02X %02X", s[0x1E], s[0x1F]);
	CHECK(s[0x96A] == 0xD9 && s[0x96B] == 0x98 && s[0x96C] == 0x94 && s[0x96D] == 0x31 && s[0x96E] == 0xA4 && s[0x96F] == 0x94, "the pointers");
	bool words = true;
	for (size_t a = 0x974; a <= 0x988; a += 4) words = words && s[a] == 0x6B && s[a + 1] == 0x08 && s[a + 2] == 0 && s[a + 3] == 0;
	CHECK(words, "the six words");
	CHECK(!memcmp(s.data() + 0xCA0, rom.data() + lorom(0x81, 0xC5E9), 0x202) && !memcmp(s.data() + 0x98C, rom.data() + lorom(0x80, 0xC5D0), 0x314), "the tables");
	size_t other = 0;
	for (size_t i = 0; i < BSX_REC_SIZE; i++)
	{
		bool known = i < 0x1C || (i >= 0x1E && i < 0x20) || (i >= 0x96A && i < 0x98A) || (i >= 0x98C && i < 0xCA0 + 0x202);
		if (!known && s[i]) other++;
	}
	CHECK(other == 0 && std::vector<uint8_t>(s.begin() + 0x6000, s.end()) == std::vector<uint8_t>(0x2000, 0), "%zu other bytes set", other);
	// the checksum by hand: bytes 2..5 as FF FF 00 00
	unsigned sum = 0x1FE;
	for (size_t i = 0; i < BSX_REC_SIZE; i++) if (i < 2 || i > 5) sum += s[i];
	CHECK((uint16_t)sum == (s[4] | s[5] << 8) && (uint16_t)~sum == (s[2] | s[3] << 8), "the checksum by hand");
	// a copier's 512 bytes first: the same record
	std::vector<uint8_t> hdr(0x200, 0), t(BSX_SRAM_SIZE);
	hdr.insert(hdr.end(), rom.begin(), rom.end());
	CHECK(bsx_sram_new(t.data(), hdr, "Alex") && t == s, "with a copier's header");
	// another BIOS (one byte of its code otherwise): no record
	std::vector<uint8_t> other_rom = rom;
	other_rom[lorom(0x81, 0xC5D7) + 9] ^= 1;
	CHECK(!bsx_sram_new(t.data(), other_rom, "Alex"), "another BIOS made a record");
	CHECK(!bsx_sram_new(t.data(), std::vector<uint8_t>(0x8000, 0), "Alex"), "a short file made a record");

	// any byte changed: not valid
	t = s;
	t[0x100] ^= 1;
	CHECK(!bsx_sram_valid(t.data()), "a changed byte still valid");
	t = s;
	t[2] ^= 0x10;
	CHECK(!bsx_sram_valid(t.data()), "a wrong complement still valid");

	// the name changed in a valid record: the rest stays, the copy follows
	t = s;
	t[0x1E] = 0x34;   // the BIOS's own (the money)
	reseal(t);
	CHECK(bsx_sram_put_name(t.data(), t.size(), "Robin-2"), "put_name");
	bsx_name_code("Robin-2", code);
	CHECK(bsx_sram_valid(t.data()) && !memcmp(t.data() + BSX_NAME_AT, code, BSX_NAME_FIELD) && t[0x1E] == 0x34 &&
	      !memcmp(t.data(), t.data() + BSX_REC_SIZE, BSX_REC_SIZE), "the name, the money or the copy");
	t[0x200] ^= 1;
	std::vector<uint8_t> before = t;
	CHECK(!bsx_sram_put_name(t.data(), t.size(), "Alex") && t == before, "put_name on a damaged record");

	// the save file: none -> a new record from the BIOS file
	spit(bios, rom);
	unlink(sav.c_str());
	std::string why;
	CHECK(bsx_save_prepare(sav, "Alex", bios, "", &why) == "new", "no save: %s", why.c_str());
	CHECK(slurp(sav) == s, "the new save is not the record");
	struct stat st {};
	CHECK(stat((sav + ".new").c_str(), &st) != 0, "a .new left behind");
	// the same name: not written again
	struct stat a {}, b {};
	stat(sav.c_str(), &a);
	CHECK(bsx_save_prepare(sav, "Alex", bios, "") == "same", "the same name");
	stat(sav.c_str(), &b);
	CHECK(a.st_ino == b.st_ino && slurp(sav) == s, "the same name wrote the file");
	// another name: the record keeps the rest (the BIOS's money)
	std::vector<uint8_t> d = s;
	d[0x1E] = 0x99;
	reseal(d);
	spit(sav, d);
	CHECK(bsx_save_prepare(sav, "Kim", bios, "", &why) == "name", "another name: %s", why.c_str());
	std::vector<uint8_t> e = slurp(sav);
	bsx_name_code("Kim", code);
	CHECK(e.size() == BSX_SRAM_SIZE && bsx_sram_valid(e.data()) && !memcmp(e.data() + BSX_NAME_AT, code, BSX_NAME_FIELD) && e[0x1E] == 0x99,
	      "the name changed, the money kept");
	// a shorter name over a longer one: the old letters gone
	CHECK(bsx_save_prepare(sav, "Christopher", bios, "") == "name" && bsx_save_prepare(sav, "Al", bios, "") == "name", "a long name, then a short one");
	e = slurp(sav);
	CHECK(e[BSX_NAME_AT + 4] == 0 && e[BSX_NAME_AT + 19] == 0 && bsx_sram_valid(e.data()), "the old letters stayed");
	// blank saves (the core's $FF, an empty file, zeros): a new record
	spit(sav, std::vector<uint8_t>(BSX_SRAM_SIZE, 0xFF));
	CHECK(bsx_save_prepare(sav, "Alex", bios, "") == "new" && slurp(sav) == s, "an all-$FF save");
	spit(sav, std::vector<uint8_t>());
	CHECK(bsx_save_prepare(sav, "Alex", bios, "") == "new" && slurp(sav) == s, "an empty save");
	spit(sav, std::vector<uint8_t>(BSX_SRAM_SIZE, 0x00));
	CHECK(bsx_save_prepare(sav, "Alex", bios, "") == "new", "an all-zero save");
	// blank, but no BIOS file or another BIOS: nothing (the BIOS asks as always)
	unlink(sav.c_str());
	CHECK(bsx_save_prepare(sav, "Alex", std::string(dir) + "/none.rom", "", &why) == "" && stat(sav.c_str(), &st) != 0, "no BIOS made a save");
	spit(bios, other_rom);
	CHECK(bsx_save_prepare(sav, "Alex", bios, "", &why) == "" && stat(sav.c_str(), &st) != 0, "another BIOS made a save: %s", why.c_str());
	// a damaged record: left alone (the BIOS takes its copy)
	d = s;
	d[0x300] ^= 0x55;
	spit(sav, d);
	CHECK(bsx_save_prepare(sav, "Kim", bios, "") == "" && slurp(sav) == d, "a damaged record was touched");
	// another size: left alone
	std::vector<uint8_t> odd(8192, 0x12);
	spit(sav, odd);
	CHECK(bsx_save_prepare(sav, "Kim", bios, "") == "" && slurp(sav) == odd, "another size was touched");
	// no name: nothing
	unlink(sav.c_str());
	CHECK(bsx_save_prepare(sav, "", bios, "") == "" && stat(sav.c_str(), &st) != 0, "no name made a save");

	// a save that cannot be read (not missing): never taken for a new one
	spit(sav, d);
	chmod(sav.c_str(), 0);
	if (access(sav.c_str(), R_OK) != 0)   // (root reads it anyway: then nothing to show)
	{
		CHECK(bsx_save_prepare(sav, "Kim", bios, "", &why) == "" && why.find("cannot read") != std::string::npos, "an unreadable save: %s", why.c_str());
		chmod(sav.c_str(), 0644);
		CHECK(slurp(sav) == d, "an unreadable save was replaced");
	}
	chmod(sav.c_str(), 0644);

	// the progress goes with the player: the newest valid record among the
	// BS-X saves in the list goes into the loaded one (the rest of it stays)
	{
		std::string list = std::string(dir) + "/bsx_saves.txt", a = std::string(dir) + "/a.sav", b = std::string(dir) + "/b.sav",
		            c = std::string(dir) + "/c.sav", odd2 = std::string(dir) + "/odd.sav";
		auto at = [](const std::string &p, time_t t) { struct timespec ts[2] = { { t, 0 }, { t, 0 } }; utimensat(AT_FDCWD, p.c_str(), ts, 0); };
		std::vector<uint8_t> ra = s, rb = s;
		ra[0x1E] = 0x10; ra[0x7000] = 0xAA; reseal(ra);   // a: money 0x1310, its own byte past the record
		rb[0x1E] = 0x20; rb[0x7000] = 0xBB; reseal(rb);   // b: newer, money 0x1320
		spit(a, ra); spit(b, rb);
		at(a, 1000000); at(b, 2000000);
		// a first time: it joins the list; nothing newer known
		CHECK(bsx_save_prepare(a, "Alex", bios, list, &why) == "same", "a alone: %s", why.c_str());
		// b loaded: it joins too; it is the newest, so it keeps its own
		CHECK(bsx_save_prepare(b, "Alex", bios, list, &why) == "same", "b newest: %s", why.c_str());
		std::string both = a + "\n" + b + "\n";
		CHECK(slurp(list) == std::vector<uint8_t>(both.begin(), both.end()), "the list");
		// a loaded again: b's record (newer) comes in, a's byte past the record stays
		at(a, 1000000);
		CHECK(bsx_save_prepare(a, "Alex", bios, list, &why) == "shared", "a after b: %s", why.c_str());
		std::vector<uint8_t> ga = slurp(a);
		CHECK(ga.size() == BSX_SRAM_SIZE && bsx_sram_valid(ga.data()) && ga[0x1E] == 0x20 && ga[0x7000] == 0xAA &&
		      !memcmp(ga.data(), rb.data(), 2 * BSX_REC_SIZE), "a has b's record and its own rest");
		// with another name: shared and named
		at(a, 1000000);
		CHECK(bsx_save_prepare(a, "Kim", bios, list, &why) == "name", "a renamed: %s", why.c_str());
		at(b, 3000000);
		at(a, 1000000);
		std::vector<uint8_t> before_a = slurp(a);
		CHECK(bsx_save_prepare(a, "Robin", bios, list, &why) == "shared+name", "shared and named: %s", why.c_str());
		ga = slurp(a);
		bsx_name_code("Robin", code);
		CHECK(bsx_sram_valid(ga.data()) && ga[0x1E] == 0x20 && !memcmp(ga.data() + BSX_NAME_AT, code, BSX_NAME_FIELD), "shared, then the name");
		// a blank new game: the newest record, not a new one from the BIOS
		spit(c, std::vector<uint8_t>(BSX_SRAM_SIZE, 0xFF));
		CHECK(bsx_save_prepare(c, "Robin", bios, list, &why) == "shared", "a blank game gets the record: %s", why.c_str());
		std::vector<uint8_t> gc = slurp(c);
		CHECK(gc.size() == BSX_SRAM_SIZE && bsx_sram_valid(gc.data()) && gc[0x1E] == ga[0x1E] && gc[0x7000] == 0xFF, "c's record");
		// no name: shared all the same (the record has one)
		unlink(c.c_str());
		CHECK(bsx_save_prepare(c, "", bios, list, &why) == "shared" && bsx_sram_valid(slurp(c).data()), "no name, shared: %s", why.c_str());
		// newer but not a record (another game's 32 KB, a damaged one): not taken
		std::vector<uint8_t> junk(BSX_SRAM_SIZE, 0x42);
		spit(odd2, junk);
		std::string ltext = a + "\n" + b + "\n" + c + "\n" + odd2 + "\n";
		spit(list, std::vector<uint8_t>(ltext.begin(), ltext.end()));
		at(odd2, 9000000);
		at(a, 1000000); at(b, 1000000); at(c, 5000000);
		std::vector<uint8_t> gb_before = slurp(b);
		CHECK(bsx_save_prepare(b, "", bios, list, &why) == "shared" && !memcmp(slurp(b).data(), slurp(c).data(), 2 * BSX_REC_SIZE), "the newest valid one (not the junk): %s", why.c_str());
		// a save gone from the card: off the list
		unlink(odd2.c_str());
		bsx_save_prepare(a, "", bios, list, &why);
		std::string lt;
		for (uint8_t ch : slurp(list)) lt += (char)ch;
		CHECK(lt.find("odd.sav") == std::string::npos && lt.find("a.sav") != std::string::npos, "a gone save stays on the list: %s", lt.c_str());
		(void)before_a; (void)gb_before;
		for (const std::string &p : { list, a, b, c }) unlink(p.c_str());
	}

	// the BS-X games: .bs, or the BIOS's header (with or without a copier's 512 bytes)
	std::string bs = std::string(dir) + "/game.BS", rom1 = std::string(dir) + "/bios1.rom", smc = std::string(dir) + "/bios.smc";
	spit(bs, std::vector<uint8_t>(16, 0));
	std::vector<uint8_t> r(0x10000, 0);
	memcpy(r.data() + 0x7FC0, "Satellaview BS-X     ", 21);
	spit(rom1, r);
	std::vector<uint8_t> h(0x200, 0);
	h.insert(h.end(), r.begin(), r.end());
	spit(smc, h);
	CHECK(bsx_rom_is_bsx(bs) && bsx_rom_is_bsx(rom1) && bsx_rom_is_bsx(smc), "a BS-X game not found");
	r[0x7FC0] = 'X';
	spit(rom1, r);
	CHECK(!bsx_rom_is_bsx(rom1) && !bsx_rom_is_bsx(std::string(dir) + "/none.sfc"), "another game taken for BS-X");

	// the real BIOS (local only): Main's new record is the BIOS's own
	const char *rb = getenv("NP_BSX_BIOS"), *ref = getenv("NP_BSX_REF");
	if (rb && *rb && ref && *ref)
	{
		std::vector<uint8_t> real = slurp(rb), want_rec = slurp(ref), got(BSX_SRAM_SIZE);
		const char *nm = getenv("NP_BSX_REF_NAME") ? getenv("NP_BSX_REF_NAME") : "AB";
		CHECK(bsx_sram_new(got.data(), real, nm), "the real BIOS: no record");
		CHECK(want_rec.size() >= 0x6000 && !memcmp(got.data(), want_rec.data(), 0x6000), "the real BIOS: not the BIOS's own record");
	}
	else printf("test_bsx_save: no NP_BSX_BIOS/NP_BSX_REF, the real BIOS skipped\n");

	for (const std::string &p : { sav, bios, bs, rom1, smc }) unlink(p.c_str());
	rmdir(dir);
	printf("%s test_bsx_save: %d checks, %d failed\n", fails ? "FAIL" : "PASS", checks, fails);
	return fails ? 1 : 0;
}
