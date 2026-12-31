// T3: the member card (member.cpp, SPEC.md 7, Members) against a real
// netplay-server (NP_BSX_SERVER=<a netplay-server binary>, started here with
// members=on; without one, or one without member cards, the test says so and
// passes): the key made once (64 hex digits, 0600) and the
// same card after that; a login with a ticket, kept; forgotten and given
// anew; another card asking for the same name gets another; a damaged key
// is never replaced; member=off.
#include "../member.h"

#include <chrono>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <fstream>
#include <string>
#include <sys/stat.h>
#include <sys/wait.h>
#include <mutex>
#include <thread>
#include <unistd.h>

#include "../http_req.h"

static int fails = 0;
#define CHECK(c, ...) do { if (!(c)) { printf("FAIL %s:%d: ", __FILE__, __LINE__); printf(__VA_ARGS__); printf("\n"); fails++; } } while (0)

static std::string read_file(const std::string &p)
{
	FILE *f = fopen(p.c_str(), "r");
	if (!f) return "";
	char b[256] = {};
	size_t n = fread(b, 1, sizeof(b) - 1, f);
	fclose(f);
	return std::string(b, n);
}

static pid_t run_server(const char *bin, const std::string &ini)
{
	fflush(stdout);   // (the child would print what is buffered once more)
	pid_t pid = fork();
	if (pid == 0)
	{
		if (!freopen("/dev/null", "w", stdout) || !freopen("/dev/null", "w", stderr)) _exit(126);
		execl(bin, bin, "-config", ini.c_str(), (char *)nullptr);
		_exit(127);
	}
	return pid;
}

static int test(MemberServer ms);

int main()
{
	const char *bin = getenv("NP_BSX_SERVER");
	struct stat sb;
	if (!bin || stat(bin, &sb))
	{
		printf("SKIP test_member: NP_BSX_SERVER not set or missing\n");
		return 0;
	}
	char tmpl[] = "/tmp/test_member.XXXXXX";
	if (!mkdtemp(tmpl)) { printf("FAIL: no temp folder\n"); return 1; }
	std::string sdir = tmpl;
	std::ofstream(sdir + "/netplay-server.ini") << "port=47876\nkey=k\nmembers=on\nbsx=off\n";
	pid_t pid = run_server(bin, sdir + "/netplay-server.ini");
	// up to 10 s for the server (a slow start), then /hello: 404 is a server without member cards
	auto never = [] { return false; };
	int code = -1;
	std::string body;
	for (int i = 0; i < 100 && code < 0; i++)
	{
		std::this_thread::sleep_for(std::chrono::milliseconds(100));
		code = http_request("127.0.0.1", 47876, "GET", "/hello?key=k", "", nullptr, &body, 1024, never);
	}
	int r = 0;
	if (code != 200) printf("SKIP test_member: %s has no member cards (/hello: %d)\n", bin, code);
	else
	{
		MemberServer ms;
		ms.host = "127.0.0.1";
		ms.port = 47876;
		ms.key = "k";
		r = test(ms);
		// a ticket the server forgot (its tickets gone, the server started
		// anew): member_check notices, the next login gives a new one
		member_set_on(true);
		member_set_path(sdir + "/c.key");
		ms.name = "Checker";
		MemberLogin l1, l2;
		std::string t1 = member_ticket(ms, never, &l1);
		member_check(ms, never, 0);
		bool kept = !t1.empty() && member_cached(ms) == t1;
		std::string wb;
		bool whoami = http_request("127.0.0.1", 47876, "GET", "/whoami?key=k&t=" + t1, "", nullptr, &wb, 1024, never) == 200;
		kill(pid, SIGTERM);
		waitpid(pid, nullptr, 0);
		unlink((sdir + "/data/tickets.json").c_str());
		unlink((sdir + "/data/tickets.json.bak").c_str());
		pid = run_server(bin, sdir + "/netplay-server.ini");
		int up = -1;
		for (int i = 0; i < 100 && up < 0; i++)
		{
			std::this_thread::sleep_for(std::chrono::milliseconds(100));
			up = http_request("127.0.0.1", 47876, "GET", "/hello?key=k", "", nullptr, &body, 1024, never);
		}
		member_check(ms, never, 0);
		bool dropped = member_cached(ms).empty();
		std::string t2 = member_ticket(ms, never, &l2);
		if (!whoami) printf("SKIP test_member: %s has no /whoami (an older server: the ticket stays)\n", bin);
		else if ((!kept || !dropped || t2.size() != 32 || t2 == t1 || l2.number != l1.number))
		{
			printf("FAIL test_member: the forgotten ticket: kept %d dropped %d %s/%s %s/%s\n", kept, dropped, t1.c_str(), t2.c_str(), l1.number.c_str(), l2.number.c_str());
			r = 1;
		}
	}
	kill(pid, SIGTERM);
	waitpid(pid, nullptr, 0);
	// members=approve (a server that has it): a new card waits, said once on the OSD
	if (code == 200)
	{
		std::ofstream(sdir + "/approve.ini") << "port=47877\nkey=k\nmembers=approve\nbsx=off\ndata_dir=approve-data\n";
		pid = run_server(bin, sdir + "/approve.ini");
		code = -1;
		for (int i = 0; i < 100 && code < 0; i++)
		{
			std::this_thread::sleep_for(std::chrono::milliseconds(100));
			code = http_request("127.0.0.1", 47877, "GET", "/hello?key=k", "", nullptr, &body, 1024, never);
		}
		MemberServer ms;
		ms.host = "127.0.0.1";
		ms.port = 47877;
		ms.key = "k";
		ms.name = "Waiting";
		member_set_on(true);
		member_set_path(sdir + "/w.key");
		std::string t = member_ticket(ms, never), m = member_message();
		if (m.find("approval") == std::string::npos && !t.empty()) printf("SKIP test_member approve: %s has no members=approve\n", bin);
		else
		{
			CHECK(t.empty() && m.find("waits for the server's approval") != std::string::npos, "approve: %s / %s", t.c_str(), m.c_str());
			member_ticket(ms, never);   // (not before a minute: nothing more said)
			CHECK(member_message().empty(), "the waiting said again");
			if (fails) r = 1;
		}
		kill(pid, SIGTERM);
		waitpid(pid, nullptr, 0);
	}
	if (system(("rm -rf " + sdir).c_str())) printf("test_member: %s left\n", sdir.c_str());
	return r;
}

static int test(MemberServer ms)
{
	// a name of its own each run (the server may have seen earlier runs)
	char nm[13];
	snprintf(nm, sizeof(nm), "T%06x", (unsigned)(getpid() ^ time(nullptr)) & 0xFFFFFF);
	ms.name = nm;
	char dir[] = "/tmp/np-member-XXXXXX";
	if (!mkdtemp(dir)) { printf("FAIL: no temp folder\n"); return 1; }
	std::string a = std::string(dir) + "/a.key", b = std::string(dir) + "/b.key";
	auto never = [] { return false; };

	// the first login makes the key
	member_set_on(true);
	member_set_path(a);
	MemberLogin l1;
	std::string t1 = member_ticket(ms, never, &l1);
	CHECK(t1.size() == 32 && l1.name == ms.name && l1.number.compare(0, 3, "NP-") == 0, "login: %s %s %s", t1.c_str(), l1.name.c_str(), l1.number.c_str());
	std::string k = read_file(a);
	struct stat st {};
	stat(a.c_str(), &st);
	CHECK(k.size() == 65 && k[64] == '\n' && (st.st_mode & 0777) == 0600, "the key file: %zu bytes, mode %o", k.size(), st.st_mode & 0777);
	// kept: the same ticket without asking again
	CHECK(member_ticket(ms, never) == t1 && member_cached(ms) == t1, "the ticket kept");
	// a "login" for another (older) ticket: this one stays
	member_forget("0123456789abcdef0123456789abcdef");
	CHECK(member_cached(ms) == t1, "an older ticket's login forgot this one");
	// forgotten (the server said "login" to a REG with it): a new one, the same card
	member_forget(t1);
	CHECK(member_cached(ms).empty(), "forgotten, still cached");
	MemberLogin l2;
	std::string t2 = member_ticket(ms, never, &l2);
	CHECK(t2.size() == 32 && t2 != t1 && l2.number == l1.number, "again: %s %s", t2.c_str(), l2.number.c_str());
	CHECK(read_file(a) == k, "the key changed");
	member_message();
	// a caller that has to go is not kept waiting, and its stop is not a failed login
	member_forget(t2);
	CHECK(member_ticket(ms, [] { return true; }).empty(), "a stopped login gave a ticket");
	CHECK(member_ticket(ms, never) .size() == 32, "a stopped login held the next one back");

	// a key file that cannot be read (not missing): no card, and never replaced
	std::string u = std::string(dir) + "/u.key", n = std::string(dir) + "/n.key";
	member_set_path(u);
	{
		FILE *kf = fopen(u.c_str(), "w");
		fputs(k.c_str(), kf);
		fclose(kf);
		chmod(u.c_str(), 0);
		if (access(u.c_str(), R_OK) != 0)   // (root reads it anyway)
		{
			CHECK(member_ticket(ms, never).empty(), "an unreadable key gave a ticket");
			CHECK(member_message().find("cannot be read") != std::string::npos, "no message about the unreadable key");
			chmod(u.c_str(), 0600);
			CHECK(read_file(u) == k, "the unreadable key was replaced");
		}
		chmod(u.c_str(), 0600);
		unlink(u.c_str());
	}
	// a power cut after the first key was written but before its name: the .new is the key
	member_set_path(n);
	{
		FILE *kf = fopen((n + ".new").c_str(), "w");
		fputs(k.c_str(), kf);
		fclose(kf);
		MemberLogin lb;
		CHECK(member_ticket(ms, never, &lb).size() == 32 && lb.number == l1.number, "the .new key was not taken: %s", lb.number.c_str());
		struct stat sn;
		CHECK(read_file(n) == k && stat((n + ".new").c_str(), &sn) != 0, "the .new key was not renamed");
		unlink(n.c_str());
	}
	member_message();

	// the member thread: logs in by itself; member_stop does not wait
	{
		member_set_path(a);
		std::string said;
		std::mutex said_mu;
		member_start(ms, [&](const std::string &m) { std::lock_guard<std::mutex> g(said_mu); said += m; });
		std::string got;
		for (int i = 0; i < 100 && got.empty(); i++) { std::this_thread::sleep_for(std::chrono::milliseconds(50)); got = member_cached(ms); }
		CHECK(got.size() == 32, "the member thread did not log in");
		auto t0 = std::chrono::steady_clock::now();
		member_stop();
		CHECK(std::chrono::steady_clock::now() - t0 < std::chrono::milliseconds(200), "member_stop waited");
		// a server that does not answer: stopping is still at once
		MemberServer far = ms;
		far.host = "10.255.255.1";   // (nothing answers there)
		far.name = "Far";
		member_start(far, nullptr);
		std::this_thread::sleep_for(std::chrono::milliseconds(300));
		t0 = std::chrono::steady_clock::now();
		member_stop();
		CHECK(std::chrono::steady_clock::now() - t0 < std::chrono::milliseconds(200), "member_stop waited for a login");
		std::this_thread::sleep_for(std::chrono::milliseconds(200));
	}

	// another card asking for the same name: another one, said once
	member_set_path(b);
	MemberServer ms2 = ms;
	MemberLogin l3;
	std::string t3 = member_ticket(ms2, never, &l3);
	std::string msg = member_message();
	CHECK(!t3.empty() && l3.name == ms.name + "2" && l3.number != l1.number, "a second %s: %s %s", ms.name.c_str(), l3.name.c_str(), l3.number.c_str());
	CHECK(msg.find(ms.name + "2") != std::string::npos, "no message: %s", msg.c_str());

	// a damaged key: no card, and the file stays as it was
	member_set_path(a);
	FILE *f = fopen(a.c_str(), "w");
	fputs("not a key\n", f);
	fclose(f);
	MemberServer ms3 = ms;
	ms3.name = "Damaged";
	CHECK(member_ticket(ms3, never).empty(), "a damaged key gave a ticket");
	CHECK(read_file(a) == "not a key\n", "the damaged key was replaced");
	CHECK(member_message().find("damaged") != std::string::npos, "no message about the damaged key");

	// member=off
	member_set_on(false);
	MemberServer ms4 = ms;
	ms4.name = "Off";
	CHECK(member_ticket(ms4, never).empty() && member_cached(ms).empty(), "member=off gave a ticket");

	unlink(a.c_str());
	unlink(b.c_str());
	rmdir(dir);
	printf(fails ? "test_member: %d FAILED\n" : "test_member: all passed\n", fails);
	return fails ? 1 : 0;
}
