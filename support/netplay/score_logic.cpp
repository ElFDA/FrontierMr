// High scores: the description and the arithmetic; see score_logic.h.
#include "score_logic.h"

#include <cstdlib>
#include <cstring>
#include <strings.h>

std::vector<uint32_t> ScoreDef::slots() const
{
	std::vector<uint32_t> s = addr;
	if (has_active) s.push_back(active_addr);
	return s;
}

static std::string trim(const std::string &s)
{
	size_t a = s.find_first_not_of(" \t\r"), b = s.find_last_not_of(" \t\r");
	return a == std::string::npos ? std::string() : s.substr(a, b - a + 1);
}

bool score_parse(const std::string &text, ScoreDef *out, std::string *why)
{
	ScoreDef d;
	size_t pos = 0;
	while (pos < text.size())
	{
		size_t end = text.find('\n', pos);
		if (end == std::string::npos) end = text.size();
		std::string line = text.substr(pos, end - pos);
		pos = end + 1;
		size_t c = line.find_first_of(";#");
		if (c != std::string::npos) line = line.substr(0, c);
		size_t eq = line.find('=');
		if (eq == std::string::npos) continue;
		std::string k = trim(line.substr(0, eq)), v = trim(line.substr(eq + 1));
		if (!strcasecmp(k.c_str(), "game")) d.game = v;
		else if (!strcasecmp(k.c_str(), "addr"))
		{
			size_t p = 0;
			while (p <= v.size())
			{
				size_t q = v.find(',', p);
				if (q == std::string::npos) q = v.size();
				std::string a = trim(v.substr(p, q - p));
				char *e = nullptr;
				unsigned long n = strtoul(a.c_str(), &e, 0);
				if (a.empty() || *e || n > 0xFFFFFF) { *why = "addr: " + a; return false; }
				d.addr.push_back((uint32_t)n);
				p = q + 1;
			}
		}
		else if (!strcasecmp(k.c_str(), "format"))
		{
			if (!strcasecmp(v.c_str(), "digits")) d.format = ScoreDef::DIGITS;
			else if (!strcasecmp(v.c_str(), "bcd")) d.format = ScoreDef::BCD;
			else if (!strcasecmp(v.c_str(), "le")) d.format = ScoreDef::LE;
			else if (!strcasecmp(v.c_str(), "be")) d.format = ScoreDef::BE;
			else { *why = "format: " + v; return false; }
		}
		else if (!strcasecmp(k.c_str(), "digitbase")) d.digitbase = (int)strtol(v.c_str(), nullptr, 0);
		else if (!strcasecmp(k.c_str(), "multiply")) d.multiply = strtoll(v.c_str(), nullptr, 10);
		else if (!strcasecmp(k.c_str(), "max")) d.max = strtoll(v.c_str(), nullptr, 10);
		else if (!strcasecmp(k.c_str(), "active"))
		{
			size_t e2 = v.find("==");
			if (e2 == std::string::npos) { *why = "active: " + v; return false; }
			d.active_addr = (uint32_t)strtoul(trim(v.substr(0, e2)).c_str(), nullptr, 0);
			d.active_val = (uint8_t)strtoul(trim(v.substr(e2 + 2)).c_str(), nullptr, 0);
			d.has_active = true;
		}
	}
	if (d.game.empty()) { *why = "no game="; return false; }
	if (d.addr.empty() || d.slots().size() > 8) { *why = "addr: 1 to 8 slots in all"; return false; }
	if ((d.format == ScoreDef::LE || d.format == ScoreDef::BE) && d.addr.size() > 7) { *why = "le/be: at most 7 bytes"; return false; }
	if (d.multiply < 1 || d.max < 1) { *why = "multiply and max must be at least 1"; return false; }
	*out = d;
	return true;
}

int64_t score_value(const ScoreDef &d, const std::vector<uint8_t> &b)
{
	if (b.size() < d.addr.size()) return -1;
	int64_t v = 0;
	size_t n = d.addr.size();
	switch (d.format)
	{
	case ScoreDef::DIGITS:
		for (size_t i = 0; i < n; i++)
		{
			int dg = (int)b[i] - d.digitbase;
			if (dg < 0 || dg > 9) return -1;
			v = v * 10 + dg;
		}
		break;
	case ScoreDef::BCD:
		for (size_t i = 0; i < n; i++)
		{
			if ((b[i] >> 4) > 9 || (b[i] & 15) > 9) return -1;
			v = v * 100 + (b[i] >> 4) * 10 + (b[i] & 15);
		}
		break;
	case ScoreDef::BE:
		for (size_t i = 0; i < n; i++) v = (v << 8) | b[i];
		break;
	case ScoreDef::LE:
		for (size_t i = n; i-- > 0; ) v = (v << 8) | b[i];
		break;
	}
	return v * d.multiply;
}

int64_t ScoreTracker::poll(uint64_t now_ms, const std::vector<uint8_t> &values, const std::vector<uint8_t> &counts)
{
	size_t n = def.slots().size();
	if (values.size() < n || counts.size() < n) return -1;
	if (last_counts.size() != n)
	{
		// the first look: a slot already written since SCORE_SET counts as written
		last_counts.assign(counts.begin(), counts.begin() + n);
		written.assign(n, false);
		for (size_t i = 0; i < n; i++) written[i] = counts[i] != 0;
	}
	for (size_t i = 0; i < n; i++)
	{
		if (counts[i] != last_counts[i]) { last_counts[i] = counts[i]; written[i] = true; }
	}
	// games rewrite their score often with the same value: the wait starts
	// again only when the score itself changes
	bool all = true;
	for (size_t i = 0; i < def.addr.size(); i++) all = all && written[i];
	int64_t cur = all ? score_value(def, values) : -1;
	if (cur != last_score) { last_score = cur; changed_at = now_ms; pending = true; }
	if (!pending || now_ms - changed_at < SETTLE_MS) return -1;
	if (def.has_active && values[def.addr.size()] != def.active_val) return -1;   // kept until it holds
	pending = false;
	if (cur <= 0 || cur > def.max || cur <= sent) return -1;
	sent = cur;
	return cur;
}
