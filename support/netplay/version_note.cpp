#include "version_note.h"
#include <cctype>
#include <cstdio>
#include <cstring>
#include <sys/stat.h>

#ifndef NETPLAY_VERSION
#define NETPLAY_VERSION "dev"
#endif
const char *const netplay_version = NETPLAY_VERSION;

// a version as a server gives it: letters, digits, '.', '-', at most 16
static bool clean_version(const std::string &v)
{
	if (v.empty() || v.size() > 16) return false;
	for (unsigned char c : v)
		if (!isalnum(c) && c != '.' && c != '-') return false;
	return true;
}

std::string version_note(const char *mine, int code, const std::string &body)
{
	if (!mine || !strcmp(mine, "dev") || code == -1) return "";
	if (code != 200) return std::string("Netplay: the server is older than this MiSTer (") + mine + "): update it";
	std::string line = body.substr(0, body.find('\n'));
	if (!line.empty() && line.back() == '\r') line.pop_back();
	const std::string head = "netplay-server ";
	size_t sp = line.find(' ', head.size());
	if (line.compare(0, head.size(), head) || sp == std::string::npos)
		return "Netplay: the server does not say its version: not an official release";
	std::string ver = line.substr(head.size(), sp - head.size()), kind = line.substr(sp + 1);
	if (!clean_version(ver)) return "Netplay: the server does not say its version: not an official release";
	if (kind != "release") return "Netplay: the server is a modified build, not an official release";
	if (ver != mine) return "Netplay: server " + ver + ", this MiSTer " + mine + ": versions differ";
	return "";
}

// two files' contents differ (or one cannot be read)
static bool files_differ(const std::string &a, const std::string &b)
{
	FILE *fa = fopen(a.c_str(), "rb"), *fb = fopen(b.c_str(), "rb");
	bool differ = !fa || !fb;
	static char ba[65536], bb[65536];
	while (!differ)
	{
		size_t na = fread(ba, 1, sizeof(ba), fa), nb = fread(bb, 1, sizeof(bb), fb);
		if (na != nb || memcmp(ba, bb, na)) differ = true;
		else if (na == 0) break;
	}
	if (fa) fclose(fa);
	if (fb) fclose(fb);
	return differ;
}

std::string online_note(const char *self, const char *fat)
{
	if (!self || !fat) return "";
	std::string mister = std::string(fat) + "/MiSTer", online = std::string(fat) + "/MiSTer_online";
	if (mister != self) return "";
	struct stat sm, so;
	if (stat(mister.c_str(), &sm) != 0 || stat(online.c_str(), &so) != 0 || !S_ISREG(so.st_mode)) return "";
	if (sm.st_size == so.st_size && !files_differ(mister, online)) return "";
	return "Netplay: update_all brought a new version: run Scripts > netplay_on";
}
