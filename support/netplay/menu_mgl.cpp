// The main menu's matchmaker: the MGL files (menu_mgl.h).
#include "menu_mgl.h"

#include <ctype.h>
#include <strings.h>

const MenuSystem MENU_SYSTEMS[] = {
	{ "NES",  "NES_netplay",       "_NES",         "NES" },
	{ "SNES", "SNES_netplay",      "_SNES",        "SNES" },
	{ "GB2P", "GAMEBOY2P_netplay", "_Game Boy 2P", "Game Boy" },
};
const int MENU_SYSTEM_COUNT = sizeof(MENU_SYSTEMS) / sizeof(MENU_SYSTEMS[0]);

const MenuSystem *menu_system(const std::string &core)
{
	for (int i = 0; i < MENU_SYSTEM_COUNT; i++)
		if (!strcasecmp(core.c_str(), MENU_SYSTEMS[i].core)) return &MENU_SYSTEMS[i];
	return nullptr;
}

static bool hex_id(const std::string &s)
{
	if (s.empty() || s.size() > 64) return false;
	for (char c : s) if (!isxdigit((unsigned char)c)) return false;
	return true;
}

std::string mgl_text(const MenuSystem &s, const char *kind, const std::string &id, const std::string &folder)
{
	// (the id is hex, the rest ours: nothing here needs escaping)
	return std::string("<mistergamedescription>\n"
	                   "\t<rbf>") + folder + "/" + s.rbf + "</rbf>\n"
	       "\t<netplay kind=\"" + kind + "\" id=\"" + id + "\"/>\n"
	       "</mistergamedescription>\n";
}

// the value of attribute name in an element's text ("" none)
static std::string attr(const std::string &el, const char *name)
{
	std::string key = std::string(" ") + name + "=\"";
	size_t at = el.find(key);
	if (at == std::string::npos) return "";
	at += key.size();
	size_t end = el.find('"', at);
	return end == std::string::npos ? "" : el.substr(at, end - at);
}

const char *const MENU_NOTICES_ON = "+ Notices on.mgl";
const char *const MENU_NOTICES_OFF = "+ Notices off.mgl";

std::string mgl_notices_text()
{
	return "<mistergamedescription>\n\t<netplay kind=\"notices\"/>\n</mistergamedescription>\n";
}

std::vector<std::string> MenuNotices::update(const std::vector<std::pair<std::string, std::string>> &rooms)
{
	std::vector<std::string> out;
	std::set<std::string> now;
	for (const auto &r : rooms)
	{
		now.insert(r.first);
		if (primed && !seen.count(r.first)) out.push_back(r.second);
	}
	seen.swap(now);
	primed = true;
	return out;
}

bool mgl_netplay(const std::string &text, std::string *kind, std::string *id)
{
	size_t at = text.find("<netplay ");
	if (at == std::string::npos) return false;
	size_t end = text.find('>', at);
	if (end == std::string::npos) return false;
	std::string el = text.substr(at, end - at);
	std::string k = attr(el, "kind"), i = attr(el, "id");
	if ((k != "game" && k != "room") || !hex_id(i)) return false;
	if (k == "room" && i.size() != 8) return false;            // a room's id: 8 hex digits
	if (k == "game" && i.size() != 32) return false;           // a game: its md5
	*kind = k;
	*id = i;
	return true;
}
