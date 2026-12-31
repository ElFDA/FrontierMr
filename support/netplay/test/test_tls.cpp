// T3: TLS to the netplay server (http_req.cpp, SPEC.md 7, Encryption) against
// real netplay-servers (NP_BSX_SERVER=<a netplay-server binary>, started here;
// without one, or one without TLS, the test says so and passes):
//   - the first meeting keeps the certificate's fingerprint (servers.txt) and
//     the requests go over TLS, the radio's stream too; kept over a restart;
//   - another certificate at the same address is refused, with no plain HTTP
//     either, and said once for the OSD; server_pin= (with spaces, as the
//     admin page shows it) takes it; one that is not a fingerprint takes
//     nothing and says so;
//   - a server without TLS gets plain HTTP and is not kept, but a server met
//     over TLS never gets plain HTTP;
//   - h1's HMAC against a vector made with Python's hmac.
#include "../http_req.h"

#include <chrono>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <sstream>
#include <string>
#include <sys/stat.h>
#include <sys/wait.h>
#include <thread>
#include <unistd.h>

static int fails = 0, checks = 0;
#define CHECK(c, ...) do { checks++; if (!(c)) { printf("FAIL %s:%d: ", __FILE__, __LINE__); printf(__VA_ARGS__); printf("\n"); fails++; } } while (0)

static std::string read_all(const std::string &p)
{
	std::ifstream f(p);
	std::stringstream s;
	s << f.rdbuf();
	return s.str();
}

// a server in its own folder, its log (the fingerprint) in server.log
static pid_t run_server(const char *bin, const std::string &dir, const std::string &ini)
{
	mkdir(dir.c_str(), 0700);
	std::ofstream(dir + "/netplay-server.ini") << ini;
	fflush(stdout);   // (the child would print what is buffered once more)
	pid_t pid = fork();
	if (pid == 0)
	{
		std::string log = dir + "/server.log";
		if (!freopen("/dev/null", "w", stdout) || !freopen(log.c_str(), "w", stderr)) _exit(126);
		execl(bin, bin, "-config", (dir + "/netplay-server.ini").c_str(), (char *)nullptr);
		_exit(127);
	}
	return pid;
}

static void stop_server(pid_t pid)
{
	if (pid <= 0) return;
	kill(pid, SIGTERM);
	waitpid(pid, nullptr, 0);
}

// up to 10 s for the server's start; its fingerprint ("" without TLS)
static std::string wait_print(const std::string &dir, bool *up)
{
	for (int i = 0; i < 100; i++)
	{
		std::string l = read_all(dir + "/server.log");
		if (l.find("MiSTer netplay.ini:") != std::string::npos)
		{
			*up = true;
			size_t p = l.find("fingerprint: ");
			std::string fp;
			for (size_t j = p == std::string::npos ? l.size() : p + 13; j < l.size() && (isxdigit((unsigned char)l[j]) || l[j] == ' '); j++)
				if (l[j] != ' ') fp += l[j];
			return fp;
		}
		std::this_thread::sleep_for(std::chrono::milliseconds(100));
	}
	*up = false;
	return "";
}

int main()
{
	// A REG's t2 (the vector the server's TestRegTicketMAC has too)
	CHECK(http_t2("0123456789abcdef0123456789abcdef", "0123456789abcdef", "NPS1 REG\taaaaaaaa\thost\tBo") ==
	          "aabb3651bc9b4409:1e65d2ba7a47dd045a4567d49c1f1449",
	      "t2: %s", http_t2("0123456789abcdef0123456789abcdef", "0123456789abcdef", "NPS1 REG\taaaaaaaa\thost\tBo").c_str());

	const char *bin = getenv("NP_BSX_SERVER");
	struct stat sb;
	if (!bin || stat(bin, &sb))
	{
		printf("SKIP test_tls: NP_BSX_SERVER not set or missing\n");
		return fails ? 1 : 0;
	}
	CHECK(http_h1("k", "0123456789abcdef", "NPS1 REG\taaaaaaaa\thost\tBo") == "h1:0123456789abcdef:f92c19030719b4c352dfc1db9368344e",
	      "h1: %s", http_h1("k", "0123456789abcdef", "NPS1 REG\taaaaaaaa\thost\tBo").c_str());

	char tmpl[] = "/tmp/test_tls.XXXXXX";
	if (!mkdtemp(tmpl)) { printf("FAIL: no temp folder\n"); return 1; }
	std::string tmp = tmpl, pins = tmp + "/servers.txt";
	const char *ini = "port=47893\nkey=k\nbsx=off\nmembers=off\nhistory=off\nadmin=off\n";
	pid_t pa = run_server(bin, tmp + "/a", ini);
	bool up = false;
	std::string fa = wait_print(tmp + "/a", &up);
	if (!up || fa.empty())
	{
		stop_server(pa);
		printf(up ? "SKIP test_tls: %s has no TLS\n" : "FAIL test_tls: %s did not start\n", bin);
		return up ? 0 : 1;
	}
	CHECK(fa.size() == 64, "fingerprint %s", fa.c_str());
	auto never = [] { return false; };
	std::string body;

	// the first meeting: over TLS, the fingerprint kept
	http_tls_setup(pins, "", 0, "");
	CHECK(!http_tls_known("127.0.0.1", 47893), "known before meeting");
	int code = http_request("127.0.0.1", 47893, "GET", "/rooms?key=k", "", nullptr, &body, 1 << 16, never);
	CHECK(code == 200, "first meeting: %d", code);
	CHECK(http_tls_known("127.0.0.1", 47893), "not known after meeting over TLS");
	CHECK(read_all(pins).find("127.0.0.1:47893 " + fa) != std::string::npos, "servers.txt: %s", read_all(pins).c_str());
	size_t got = 0;
	code = http_stream("127.0.0.1", 47893, "/", [&](const char *, size_t n) { got += n; return true; }, never);
	CHECK(code == 200 && got > 100, "a stream over TLS: %d, %zu bytes", code, got);
	http_tls_setup(tmp + "/other.txt", "", 0, "");
	CHECK(!http_tls_known("127.0.0.1", 47893), "another file still knows it");
	http_tls_setup(pins, "", 0, "");
	CHECK(http_tls_known("127.0.0.1", 47893), "not kept over a restart");

	// another certificate at the same address: refused, no plain HTTP, said once
	stop_server(pa);
	pid_t pb = run_server(bin, tmp + "/b", ini);
	std::string fb = wait_print(tmp + "/b", &up);
	CHECK(up && fb.size() == 64 && fb != fa, "the second server: %d %s", up, fb.c_str());
	code = http_request("127.0.0.1", 47893, "GET", "/rooms?key=k", "", nullptr, &body, 1 << 16, never);
	CHECK(code == -1, "another certificate taken: %d", code);
	std::string m = http_tls_message();
	CHECK(m.find("certificate") != std::string::npos, "the OSD line: %s", m.c_str());
	CHECK(http_tls_message().empty(), "said twice");
	CHECK(read_all(pins).find(fa) != std::string::npos && read_all(pins).find(fb) == std::string::npos, "the kept one changed");
	std::string grouped;
	for (size_t i = 0; i < fb.size(); i += 4) grouped += fb.substr(i, 4) + " ";
	http_tls_setup(pins, "127.0.0.1", 47893, grouped);
	code = http_request("127.0.0.1", 47893, "GET", "/rooms?key=k", "", nullptr, &body, 1 << 16, never);
	CHECK(code == 200, "server_pin=: %d", code);
	// a server_pin= that is not a fingerprint takes nothing, even with this
	// server's fingerprint kept in the file (never trust on first use in its
	// place), and says so
	std::string pins3 = tmp + "/servers3.txt";
	std::ofstream(pins3) << "127.0.0.1:47893 " << fb << "\n";
	http_tls_message();
	http_tls_setup(pins3, "127.0.0.1", 47893, "SHA256 Fingerprint=" + fb);
	code = http_request("127.0.0.1", 47893, "GET", "/rooms?key=k", "", nullptr, &body, 1 << 16, never);
	CHECK(code == -1, "a bad server_pin= let the request through: %d", code);
	m = http_tls_message();
	CHECK(m.find("server_pin") != std::string::npos, "the OSD line for a bad server_pin=: %s", m.c_str());
	CHECK(http_tls_known("127.0.0.1", 47893), "a bad server_pin= sends the key in REG");
	http_tls_setup(pins3, "127.0.0.1", 47893, "");
	code = http_request("127.0.0.1", 47893, "GET", "/rooms?key=k", "", nullptr, &body, 1 << 16, never);
	CHECK(code == 200, "the file's fingerprint without server_pin=: %d", code);

	// a server without TLS: plain HTTP, not kept; never for one met over TLS
	pid_t pc = run_server(bin, tmp + "/c", "port=47894\nkey=k\nbsx=off\nmembers=off\nhistory=off\nadmin=off\ntls=off\n");
	wait_print(tmp + "/c", &up);
	CHECK(up, "the server without TLS did not start");
	code = http_request("127.0.0.1", 47894, "GET", "/rooms?key=k", "", nullptr, &body, 1 << 16, never);
	CHECK(code == 200, "a server without TLS: %d", code);
	CHECK(!http_tls_known("127.0.0.1", 47894), "a server without TLS known");
	CHECK(read_all(pins).find(":47894") == std::string::npos, "a server without TLS kept");
	std::string pins2 = tmp + "/servers2.txt";
	std::ofstream(pins2) << "# met over TLS before\n127.0.0.1:47894 " << fa << "\n";
	http_tls_setup(pins2, "", 0, "");
	code = http_request("127.0.0.1", 47894, "GET", "/rooms?key=k", "", nullptr, &body, 1 << 16, never);
	CHECK(code == -1, "plain HTTP for a server met over TLS: %d", code);

	stop_server(pb);
	stop_server(pc);
	if (system(("rm -rf " + tmp).c_str())) {}
	if (fails)
	{
		printf("FAIL test_tls: %d of %d checks failed\n", fails, checks);
		return 1;
	}
	printf("PASS test_tls: %d checks, 0 failed\n", checks);
	return 0;
}
