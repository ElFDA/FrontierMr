// T3h (SPEC 16.6): high scores in Main. score_logic.cpp (the description, the
// arithmetic, when a score is due) and, with NP_BSX_SERVER (a netplay-server
// with /scoredef and /score), the requests score.cpp makes, against the real
// server: the description comes back for the game's md5, a posted score lands
// in the server's list, and a score above the description's max is refused.
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>
#include <chrono>
#include <fstream>
#include <sstream>
#include <thread>
#include "../score_logic.h"
#include "../http_req.h"

static int checks, failed;
static void check(bool ok, const char *what)
{
	checks++;
	if (!ok) { failed++; printf("FAIL %s\n", what); }
}

static const char *DEF =
	"game=Test Game\ncore=NES\nmd5=00112233445566778899aabbccddeeff\n"
	"addr=0x0010, 0x0011,0x0012\nformat=digits\ndigitbase=0x30\nmultiply=10\nmax=9000\n";

static void test_parse()
{
	ScoreDef d;
	std::string why;
	check(score_parse(DEF, &d, &why) && d.game == "Test Game" && d.addr.size() == 3 && d.addr[2] == 0x12 &&
	      d.format == ScoreDef::DIGITS && d.digitbase == 0x30 && d.multiply == 10 && d.max == 9000 && !d.has_active, "parse: a description");
	ScoreDef a;
	check(score_parse(std::string(DEF) + "active=0x0040==0x01\n", &a, &why) && a.has_active && a.active_addr == 0x40 &&
	      a.active_val == 1 && a.slots().size() == 4 && a.slots()[3] == 0x40, "parse: active");
	const char *bad[] = {
		"addr=0x10\nformat=bcd\nmax=10\n",                                   // no game
		"game=x\nformat=bcd\nmax=10\n",                                      // no addr
		"game=x\naddr=0x10,zz\nformat=bcd\nmax=10\n",                        // bad addr
		"game=x\naddr=1,2,3,4,5,6,7,8,9\nformat=digits\nmax=10\n",           // too many
		"game=x\naddr=1,2,3,4,5,6,7,8\nformat=digits\nmax=10\nactive=9==1\n", // 9 slots with active
		"game=x\naddr=0x10\nformat=float\nmax=10\n",
		"game=x\naddr=0x10\nformat=bcd\nmax=0\n",
		"game=x\naddr=0x10\nformat=bcd\nmax=10\nactive=0x40\n",
	};
	for (const char *b : bad) check(!score_parse(b, &d, &why), b);
}

static void test_value()
{
	ScoreDef d;
	std::string why;
	score_parse(DEF, &d, &why);
	check(score_value(d, {0x31, 0x32, 0x33}) == 1230, "digits with digitbase");
	check(score_value(d, {0x31, 0x3A, 0x33}) == -1, "digits: not a digit");
	check(score_value(d, {0x31, 0x32}) == -1, "digits: too few bytes");
	ScoreDef b; score_parse("game=x\naddr=1,2\nformat=bcd\nmultiply=1\nmax=9999\n", &b, &why);
	check(score_value(b, {0x12, 0x34}) == 1234, "bcd");
	check(score_value(b, {0x1A, 0x34}) == -1, "bcd: not a digit");
	ScoreDef le; score_parse("game=x\naddr=1,2,3\nformat=le\nmultiply=10\nmax=99999999\n", &le, &why);
	check(score_value(le, {0x34, 0x12, 0x00}) == 0x1234 * 10, "le (SMW keeps score/10 like this)");
	ScoreDef be; score_parse("game=x\naddr=1,2\nformat=be\nmax=99999\n", &be, &why);
	check(score_value(be, {0x12, 0x34}) == 0x1234, "be");
}

static void test_tracker()
{
	ScoreDef d;
	std::string why;
	score_parse(DEF, &d, &why);
	ScoreTracker t(d);
	uint64_t ms = 1000;
	uint8_t c = 0;   // the game rewrites the score every poll (as Kung Fu and SMW do)
	auto step = [&](std::vector<uint8_t> v, bool rewrite = true) {
		if (rewrite) c++;
		int64_t r = t.poll(ms, v, {c, c, c});
		ms += 100;
		return r;
	};
	check(t.poll(ms, {0x30, 0x30, 0x30}, {0, 0, 0}) == -1, "tracker: nothing written");
	for (int i = 0; i < 15; i++) check(step({0x30, 0x31, 0x35}) == -1, "tracker: 150 waits 2 s while rewritten");
	int64_t r = -1;
	for (int i = 0; i < 10 && r < 0; i++) r = step({0x30, 0x31, 0x35});
	check(r == 150, "tracker: rewritten with the same value, due after 2 s");
	for (int i = 0; i < 30; i++) check(step({0x30, 0x31, 0x35}) == -1, "tracker: not twice");
	for (int i = 0; i < 30; i++) check(step({0x30, 0x31, 0x30}) == -1, "tracker: lower than sent, not sent");
	r = -1;
	for (int i = 0; i < 30 && r < 0; i++) r = step({0x31, 0x30, 0x30});
	check(r == 1000 && t.best() == 1000, "tracker: higher, sent");
	r = -1;
	for (int i = 0; i < 30 && r < 0; i++) r = step({0x39, 0x39, 0x39});
	check(r == -1, "tracker: above max (9000)");
	for (int i = 0; i < 30; i++) check(step({0x31, 0x3A, 0x30}) == -1, "tracker: not a digit (an add in progress)");

	ScoreTracker partial(d);
	check(partial.poll(1000, {0x30, 0x30, 0x35}, {0, 0, 3}) == -1 && partial.poll(5000, {0x30, 0x30, 0x35}, {0, 0, 9}) == -1,
	      "tracker: not every digit written yet");
	ScoreTracker first(d);
	first.poll(1000, {0x30, 0x32, 0x30}, {1, 1, 1});
	check(first.poll(3100, {0x30, 0x32, 0x30}, {1, 1, 1}) == 200, "tracker: already written at the first look");

	ScoreDef a;
	score_parse(std::string(DEF) + "active=0x0040==0x01\n", &a, &why);
	ScoreTracker ta(a);
	ta.poll(1000, {0x30, 0x32, 0x30, 0x00}, {1, 1, 1, 1});
	check(ta.poll(3500, {0x30, 0x32, 0x30, 0x00}, {2, 2, 2, 1}) == -1, "tracker: active condition false (attract mode)");
	check(ta.poll(4000, {0x30, 0x32, 0x30, 0x01}, {3, 3, 3, 2}) == 200, "tracker: the same score, once the condition holds");
}

static int run_server(const char *bin, const std::string &ini)
{
	pid_t pid = fork();
	if (pid == 0)
	{
		if (!freopen("/dev/null", "w", stdout) || !freopen("/dev/null", "w", stderr)) _exit(126);
		execl(bin, bin, "-config", ini.c_str(), (char *)nullptr);
		_exit(127);
	}
	return pid;
}

static void test_server(const char *bin)
{
	char tmpl[] = "/tmp/test_score.XXXXXX";
	std::string dir = mkdtemp(tmpl);
	std::ofstream(dir + "/netplay-server.ini") << "port=47873\nkey=k3y\n";
	mkdir((dir + "/bsx").c_str(), 0755);
	mkdir((dir + "/bsx/scores").c_str(), 0755);
	std::ofstream(dir + "/bsx/scores/test.ini") << DEF;
	pid_t srv = run_server(bin, dir + "/netplay-server.ini");
	// up to 10 s for the server (a fixed half second lost the race on a busy machine)
	auto never = [] { return false; };
	std::string body;
	int code = -1;
	for (int i = 0; i < 100 && code < 0; i++)
	{
		std::this_thread::sleep_for(std::chrono::milliseconds(100));
		code = http_request("127.0.0.1", 47873, "GET", "/scoredef?key=k3y&md5=00112233445566778899aabbccddeeff", "", nullptr, &body, 8192, never);
	}
	if (code == 404 && body.find("not found") != std::string::npos && body.find("description") == std::string::npos)
	{
		printf("SKIP server part: %s has no /scoredef (a server without high scores)\n", bin);
	}
	else
	{
		ScoreDef d;
		std::string why;
		check(code == 200 && score_parse(body, &d, &why) && d.game == "Test Game", "server: the description for the md5");
		check(http_request("127.0.0.1", 47873, "GET", "/scoredef?key=k3y&md5=ffff", "", nullptr, &body, 8192, never) == 404, "server: no description, 404");
		code = http_request("127.0.0.1", 47873, "POST", "/score?key=k3y", "md5=00112233445566778899aabbccddeeff&name=Alex&score=1230",
		                    "application/x-www-form-urlencoded", &body, 4096, never);
		check(code == 200 && body.find("record=true") != std::string::npos, "server: a score lands, the first is the record");
		std::this_thread::sleep_for(std::chrono::milliseconds(1100));
		code = http_request("127.0.0.1", 47873, "POST", "/score?key=k3y", "md5=00112233445566778899aabbccddeeff&name=Alex&score=99999",
		                    "application/x-www-form-urlencoded", &body, 4096, never);
		check(code == 400, "server: above max refused");
		std::ifstream f(dir + "/bsx/scores.json");
		std::stringstream ss;
		ss << f.rdbuf();
		check(ss.str().find("\"Alex\"") != std::string::npos && ss.str().find("1230") != std::string::npos, "server: scores.json has it");
	}
	kill(srv, SIGTERM);
	waitpid(srv, nullptr, 0);
	std::string rm = "rm -rf '" + dir + "'";
	if (system(rm.c_str())) {}
}

// NP_SCORE_REPLAY=log NP_SCORE_DEF=file: a nes_sim/snes_sim --watch log
// ("frame F watch AAAA = VV (count N)") through ScoreTracker at 60 frames a
// second; prints what would be sent
static void replay(const char *log, const char *deffile)
{
	std::ifstream df(deffile);
	std::stringstream ds;
	ds << df.rdbuf();
	ScoreDef d;
	std::string why;
	if (!score_parse(ds.str(), &d, &why)) { printf("replay: %s\n", why.c_str()); failed++; return; }
	std::vector<uint32_t> slots = d.slots();
	std::vector<uint8_t> values(8, 0), counts(8, 0);
	ScoreTracker t(d);
	std::ifstream f(log);
	std::string line;
	int last_frame = -1, sent = 0;
	auto run_to = [&](int frame) {
		int64_t s = t.poll((uint64_t)frame * 1000 / 60, values, counts);
		if (s > 0) { printf("replay: frame %d sends %lld\n", frame, (long long)s); sent++; }
	};
	while (std::getline(f, line))
	{
		int fr; unsigned a, v, n;
		if (sscanf(line.c_str(), "frame %d watch %x = %x (count %u)", &fr, &a, &v, &n) != 4 &&
		    sscanf(line.c_str(), "  watch %x = %x (count %u)", &a, &v, &n) != 3) continue;
		if (fr != last_frame) { for (int k = last_frame + 1; last_frame >= 0 && k <= fr; k++) run_to(k); last_frame = fr; }
		for (size_t i = 0; i < slots.size(); i++) if (slots[i] == a) { values[i] = v; counts[i] = n; }
	}
	for (int k = last_frame + 1; k < last_frame + 200; k++) run_to(k);
	printf("replay: %d scores sent, best %lld\n", sent, (long long)t.best());
}

int main()
{
	test_parse();
	test_value();
	test_tracker();
	if (getenv("NP_SCORE_REPLAY") && getenv("NP_SCORE_DEF")) replay(getenv("NP_SCORE_REPLAY"), getenv("NP_SCORE_DEF"));
	const char *srv = getenv("NP_BSX_SERVER");
	struct stat sb;
	if (srv && !stat(srv, &sb)) test_server(srv);
	else printf("SKIP server part: NP_BSX_SERVER not set or missing\n");
	printf("%s test_score: %d checks, %d failed\n", failed ? "FAIL" : "PASS", checks, failed);
	return failed ? 1 : 0;
}
