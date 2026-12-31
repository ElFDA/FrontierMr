// T3: what a release MiSTer says of the server's version (SPEC.md 7, Version),
// and of a MiSTer_online update_all brought (SPEC.md 1.2, Updates).
#include <cstdio>
#include <cstdlib>
#include <string>
#include <unistd.h>
#include "../version_note.h"

static void put(const std::string &path, const std::string &text)
{
	FILE *f = fopen(path.c_str(), "wb");
	if (f) { fwrite(text.data(), 1, text.size(), f); fclose(f); }
}

static int fails = 0, checks = 0;
static void check(bool ok, const char *what)
{
	checks++;
	if (!ok) { fails++; printf("FAIL %s\n", what); }
}

int main()
{
	check(version_note("dev", 404, "") == "", "a developer's MiSTer: nothing");
	check(version_note("v0.8", -1, "") == "", "no answer: nothing here");
	check(version_note("v0.8", 200, "netplay-server v0.8 release\n") == "", "the same release: nothing");
	check(version_note("v0.8", 200, "netplay-server v0.8 release\r\n") == "", "a line end of two");
	check(version_note("v0.8", 404, "").find("older than this MiSTer (v0.8)") != std::string::npos, "an older server (no /version)");
	check(version_note("v0.8", 200, "netplay-server dev modified\n").find("modified build") != std::string::npos, "a modified build");
	check(version_note("v0.8", 200, "netplay-server v0.8 modified\n").find("modified build") != std::string::npos, "the same version, modified");
	check(version_note("v0.8", 200, "netplay-server v0.9 release\n") == "Netplay: server v0.9, this MiSTer v0.8: versions differ", "another release");
	check(version_note("v0.8", 200, "hello\n").find("does not say its version") != std::string::npos, "not an answer");
	check(version_note("v0.8", 200, "netplay-server v0.8\x1b[2J release\n").find("does not say its version") != std::string::npos, "a version with control characters");
	check(version_note("v0.8", 200, "netplay-server " + std::string(40, '9') + " release\n").find("does not say its version") != std::string::npos, "a version too long");
	check(netplay_version && *netplay_version, "this Main's version");

	// a fake /media/fat: the netplay binary running as MiSTer, update_all's MiSTer_online
	char tmpl[] = "/tmp/test_online_XXXXXX";
	const char *fat = mkdtemp(tmpl);
	check(fat != nullptr, "a folder for the test");
	std::string mister = std::string(fat) + "/MiSTer", online = std::string(fat) + "/MiSTer_online";
	put(mister, "netplay main 1");
	check(online_note(mister.c_str(), fat) == "", "no MiSTer_online: nothing");
	put(online, "netplay main 1");
	check(online_note(mister.c_str(), fat) == "", "the same binary: nothing");
	put(online, "netplay main 2");
	check(online_note(mister.c_str(), fat).find("netplay_on") != std::string::npos, "the same size, another binary: the notice");
	put(online, "netplay main 2 and more");
	check(online_note(mister.c_str(), fat).find("update_all brought a new version") != std::string::npos, "another size: the notice");
	check(online_note(online.c_str(), fat) == "", "MiSTer_online itself running (main=): nothing");
	check(online_note((std::string(fat) + "/MiSTer_satellaview").c_str(), fat) == "", "another binary running: nothing");
	check(online_note(nullptr, fat) == "" && online_note(mister.c_str(), nullptr) == "", "no paths: nothing");
	check(online_note(mister.c_str(), fat).size() < 96, "the notice fits the status line");
	unlink(mister.c_str());
	unlink(online.c_str());
	rmdir(fat);
	printf("%s test_version_note: %d checks, %d failed\n", fails ? "FAIL" : "PASS", checks, fails);
	return fails ? 1 : 0;
}
