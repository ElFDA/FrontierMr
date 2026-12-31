// The main menu's matchmaker: the systems it lists, the MGL it writes and
// reading our element back (menu_mgl.h).
#include <stdio.h>
#include <string>
#include "../menu_mgl.h"

static int fails = 0, checks = 0;
#define CHECK(c, ...) do { checks++; if (!(c)) { printf("FAIL %s:%d: ", __FILE__, __LINE__); printf(__VA_ARGS__); printf("\n"); fails++; } } while (0)

int main()
{
	const MenuSystem *nes = menu_system("nes"), *gb = menu_system("GB2P");
	CHECK(nes && std::string(nes->rbf) == "NES_netplay" && std::string(nes->folder) == "_NES", "nes");
	CHECK(gb && std::string(gb->rbf) == "GAMEBOY2P_netplay" && gb->folder[0] == '_', "gb2p");
	CHECK(!menu_system("GBA") && !menu_system("JTBUBL") && !menu_system(""), "not listed");

	std::string t = mgl_text(*nes, "room", "a1b2c3d4", "_Netplay/_Cores");
	CHECK(t.find("<mistergamedescription>") == 0 && t.find("<rbf>_Netplay/_Cores/NES_netplay</rbf>") != std::string::npos &&
	      t.find("<netplay kind=\"room\" id=\"a1b2c3d4\"/>") != std::string::npos, "room MGL: %s", t.c_str());
	std::string kind, id;
	CHECK(mgl_netplay(t, &kind, &id) && kind == "room" && id == "a1b2c3d4", "room back: %s %s", kind.c_str(), id.c_str());
	std::string md5 = "0123456789abcdef0123456789abcdef";
	std::string g = mgl_text(*gb, "game", md5, "_Netplay");      // an older install: the cores in _Netplay
	CHECK(g.find("<rbf>_Netplay/GAMEBOY2P_netplay</rbf>") != std::string::npos && mgl_netplay(g, &kind, &id) && kind == "game" && id == md5,
	      "game back");

	// not ours, or not well formed: nothing
	const char *bad[] = {
		"<mistergamedescription><rbf>_Console/NES</rbf></mistergamedescription>",
		"<netplay kind=\"room\" id=\"a1b2c3d\"/>",                       // 7 digits
		"<netplay kind=\"room\" id=\"a1b2c3dz\"/>",                      // not hex
		"<netplay kind=\"host\" id=\"a1b2c3d4\"/>",                      // another kind
		"<netplay kind=\"game\" id=\"a1b2c3d4\"/>",                      // a game is an md5
		"<netplay kind=\"room\" id=\"a1b2c3d4\"",                        // no end
		"<netplay id=\"a1b2c3d4\"/>",
	};
	for (const char *b : bad) CHECK(!mgl_netplay(b, &kind, &id), "taken: %s", b);

	// the notices (part 3): the first answer primes; a room that opens is news
	// once; one that went and came back (a new id) is news again
	MenuNotices mn;
	CHECK(mn.update({ { "aaaaaaaa", "Al hosts Contra (NES)" } }).empty(), "the first answer is no news");
	std::vector<std::string> n = mn.update({ { "aaaaaaaa", "Al hosts Contra (NES)" }, { "bbbbbbbb", "Bo hosts F-Zero (SNES)" } });
	CHECK(n.size() == 1 && n[0] == "Bo hosts F-Zero (SNES)", "a new room: %zu", n.size());
	CHECK(mn.update({ { "bbbbbbbb", "Bo hosts F-Zero (SNES)" } }).empty(), "a room that went is no news");
	n = mn.update({ { "bbbbbbbb", "x" }, { "aaaaaaaa", "Al hosts Contra (NES)" } });
	CHECK(n.size() == 1 && n[0] == "Al hosts Contra (NES)", "back again: %zu", n.size());
	// the switch: sorts before rooms, no core in its MGL, not ours to load
	CHECK(std::string(MENU_NOTICES_ON) < "0" && std::string(MENU_NOTICES_OFF) < "0", "the switch sorts first");
	CHECK(mgl_notices_text().find("<rbf>") == std::string::npos && !mgl_netplay(mgl_notices_text(), &kind, &id), "the switch's MGL");

	if (fails) { printf("FAIL test_menu_mgl: %d of %d\n", fails, checks); return 1; }
	printf("PASS test_menu_mgl: %d checks\n", checks);
	return 0;
}
