#include "fe_netplay.h"

#include <algorithm>
#include <dirent.h>
#include <stdio.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <unistd.h>

#include "fe_games.h"
#include "file_io.h"
#include "support/netplay/netplay.h"

#define FE_NET_LAUNCH_DIR "frontier/launch/_Online"

// games/ folder -> netplay core and the files it plays online
struct net_system
{
	const char *folder;
	const char *rbf;    // file name before its date
	const char *exts;
	int romsets;        // also zip files and folders
};

static const net_system net_systems[] = {
	{ "NES",       "NES_netplay",       "nes",         0 },
	{ "SNES",      "SNES_netplay",      "sfc smc bin", 0 },
	{ "GAMEBOY",   "GAMEBOY2P_netplay", "gb gbc",      0 },
	{ "GBC",       "GAMEBOY2P_netplay", "gb gbc",      0 },
	{ "GAMEBOY2P", "GAMEBOY2P_netplay", "gb gbc",      0 },
	{ "GBA",       "GBA_netplay",       "gba",         0 },
	{ "NEOGEO",    "NeoGeo_netplay",    "neo",         1 },
};

static const char *core_dirs[] = { "_Netplay/_Cores", "_Netplay" };
static int cores_read = 0;
static std::vector<std::string> cores[2]; // file names in core_dirs

static int ends_with(const std::string &s, const char *end)
{
	size_t n = strlen(end);
	return s.size() > n && !strcasecmp(s.c_str() + s.size() - n, end);
}

void fe_net_reset()
{
	cores_read = 0;
}

static void read_cores()
{
	if (cores_read) return;
	cores_read = 1;
	for (int i = 0; i < 2; i++)
	{
		cores[i].clear();
		DIR *d = opendir((std::string(getRootDir()) + "/" + core_dirs[i]).c_str());
		if (!d) continue;
		while (struct dirent *de = readdir(d))
			if (de->d_name[0] != '.' && ends_with(de->d_name, ".rbf")) cores[i].push_back(de->d_name);
		closedir(d);
	}
}

// "_Netplay/_Cores/NES_netplay", as the <rbf> of an MGL wants it (Main takes the newest); "" none
static std::string core_of(const char *rbf)
{
	read_cores();
	size_t n = strlen(rbf);
	for (int i = 0; i < 2; i++)
		for (auto &f : cores[i])
			if (!strncasecmp(f.c_str(), rbf, n) && (f[n] == '_' || f[n] == '.')) return std::string(core_dirs[i]) + "/" + rbf;
	return "";
}

int fe_net_cores()
{
	read_cores();
	return !cores[0].empty() || !cores[1].empty();
}

int fe_net_server()
{
	return !netplay_ini_get("server").empty();
}

static const net_system *system_of(const std::string &path)
{
	if (strncasecmp(path.c_str(), "games/", 6)) return 0;
	size_t end = path.find('/', 6);
	if (end == std::string::npos) return 0;
	std::string folder = path.substr(6, end - 6), rest = path.substr(end + 1);
	for (auto &s : net_systems)
	{
		if (strcasecmp(folder.c_str(), s.folder)) continue;
		if (strcasestr(rest.c_str(), ".zip/")) return 0;
		std::string name = rest.substr(rest.rfind('/') + 1);
		size_t dot = name.rfind('.');
		std::string ext = (dot == std::string::npos) ? std::string() : name.substr(dot + 1);
		if (s.romsets)
		{
			// a CD is not a cartridge; a folder of a romset may have dots in its name
			return (!strcasecmp(ext.c_str(), "cue") || !strcasecmp(ext.c_str(), "chd") || !strcasecmp(ext.c_str(), "mgl")) ? 0 : &s;
		}
		std::string list = std::string(" ") + s.exts + " ";
		return (!ext.empty() && strcasestr(list.c_str(), (" " + ext + " ").c_str())) ? &s : 0;
	}
	return 0;
}

int fe_net_playable(const std::string &path)
{
	const net_system *s = system_of(path);
	return s && !core_of(s->rbf).empty();
}

static int write_text(const std::string &path, const std::string &text)
{
	FILE *fp = fopen(path.c_str(), "w");
	if (!fp) return 0;
	int ok = fputs(text.c_str(), fp) >= 0;
	return !fclose(fp) && ok;
}

std::string fe_net_game(const std::string &path, const std::string &label, int join)
{
	const net_system *s = system_of(path);
	std::string core = s ? core_of(s->rbf) : std::string();
	if (core.empty()) return "";

	std::string name;
	for (char c : label) name += strchr("/\\:*?\"<>|", c) ? '_' : c;
	if (name.empty()) name = "game";
	std::string dir = fe_root() + "/" FE_NET_LAUNCH_DIR;
	mkdir((fe_root() + "/frontier/launch").c_str(), 0777);
	mkdir(dir.c_str(), 0777);
	std::string mgl = dir + "/" + name + ".mgl";

	// the game is not in the MGL: the engine loads it, after the Netplay option of the core is set
	if (!write_text(mgl, "<mistergamedescription>\n\t<rbf>" + core + "</rbf>\n</mistergamedescription>\n") ||
		!write_text(NETPLAY_FRONTIER_GO, std::string(join ? "join" : "host") + "\n" + fe_games_file(path) + "\n"))
	{
		fprintf(stderr, "frontier: can't write %s\n", mgl.c_str());
		fe_net_cancel();
		return "";
	}
	fprintf(stderr, "frontier: %s %s online with %s\n", join ? "join" : "host", path.c_str(), core.c_str());
	return fe_root() == getRootDir() ? FE_NET_LAUNCH_DIR "/" + name + ".mgl" : mgl;
}

void fe_net_cancel()
{
	unlink(NETPLAY_FRONTIER_GO);
}

std::vector<fe_entry> fe_net_rooms()
{
	std::vector<fe_entry> out;
	// NES, SNES and Game Boy rooms; those of the arcade cores with netplay
	static const char *dirs[][2] = { { "_Netplay/_Join", ".mgl" }, { "_Arcade/_Netplay", ".mra" } };
	for (auto &r : dirs)
	{
		DIR *d = opendir((std::string(getRootDir()) + "/" + r[0]).c_str());
		if (!d) continue;
		while (struct dirent *de = readdir(d))
		{
			std::string f = de->d_name;
			// "+ Notices on.mgl" is a switch of the engine's own menu
			if (f[0] == '.' || f[0] == '+' || !ends_with(f, r[1])) continue;
			fe_entry e;
			e.name = std::string(r[0]) + "/" + f;
			e.label = f.substr(0, f.size() - 4);
			e.dir = 0;
			out.push_back(e);
		}
		closedir(d);
	}
	std::sort(out.begin(), out.end(), [](const fe_entry &a, const fe_entry &b) {
		int c = strcasecmp(a.label.c_str(), b.label.c_str());
		return c ? c < 0 : a.name < b.name;
	});
	return out;
}
