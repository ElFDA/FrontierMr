// Timeline log of the start, see fe_dbg.h

#include "fe_dbg.h"

#include <stdio.h>
#include <stdlib.h>
#include <stdarg.h>
#include <string.h>
#include <unistd.h>
#include <fcntl.h>
#include <dirent.h>
#include <pthread.h>
#include <time.h>
#include <signal.h>
#include <sys/stat.h>
#include <sys/syscall.h>

#include <map>
#include <vector>
#include <algorithm>
#include <atomic>

namespace
{

enum { UNDECIDED, ON, OFF };

std::atomic<int> state(UNDECIDED);
pthread_mutex_t mtx = PTHREAD_MUTEX_INITIALIZER;
FILE *logf = 0;
std::vector<std::string> pending;        // lines before the decision
std::vector<std::string> steps;          // open steps of the main thread
pthread_t main_thr;
int main_tid = 0, have_main = 0;
std::atomic<uint64_t> beat_ms(0);
std::atomic<int> beat_seen(0);
uint64_t t_start = 0;
std::vector<std::string> once_done;

const uint64_t PENDING_MAX = 400;

uint64_t mono_ms()
{
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (uint64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

double up_s()
{
	struct timespec ts;
	clock_gettime(CLOCK_BOOTTIME, &ts);
	return ts.tv_sec + ts.tv_nsec / 1e9;
}

int my_tid()
{
	return (int)syscall(SYS_gettid);
}

// "[up 123.4s  +12.345s] who  text"; under mtx
void write_line(const char *who, const std::string &text)
{
	char head[96];
	snprintf(head, sizeof(head), "[up %7.1fs +%8.3fs] %-5s ", up_s(), (mono_ms() - t_start) / 1000.0, who);
	std::string line = std::string(head) + text + "\n";
	if (state == ON && logf)
	{
		fputs(line.c_str(), logf);
		fflush(logf);
	}
	else if (state == UNDECIDED && pending.size() < PENDING_MAX) pending.push_back(line);
}

const char *who_am_i(char *buf, size_t n)
{
	if (have_main && pthread_equal(pthread_self(), main_thr)) return "main";
	snprintf(buf, n, "t%d", my_tid());
	return buf;
}

std::string read_small(const char *path)
{
	std::string out;
	FILE *fp = fopen(path, "r");
	if (!fp) return out;
	char buf[512];
	size_t n = fread(buf, 1, sizeof(buf) - 1, fp);
	buf[n] = 0;
	fclose(fp);
	out = buf;
	while (!out.empty() && (out.back() == '\n' || out.back() == ' ')) out.pop_back();
	return out;
}

std::string loadavg_mem()
{
	std::string la = read_small("/proc/loadavg");
	size_t sp = 0;
	for (int i = 0; i < 3 && sp != std::string::npos; i++) sp = la.find(' ', sp + 1);
	if (sp != std::string::npos) la = la.substr(0, sp);

	long avail = -1, total = -1;
	FILE *fp = fopen("/proc/meminfo", "r");
	if (fp)
	{
		char line[128];
		while (fgets(line, sizeof(line), fp))
		{
			sscanf(line, "MemTotal: %ld", &total);
			sscanf(line, "MemAvailable: %ld", &avail);
		}
		fclose(fp);
	}
	char buf[160];
	snprintf(buf, sizeof(buf), "load %s, memory free %ld of %ld MB", la.c_str(), avail >= 0 ? avail / 1024 : -1, total >= 0 ? total / 1024 : -1);
	return buf;
}

// CPU use of the processes between two samples: "python3 38%, MiSTer 60%"
struct cpu_sample
{
	std::map<int, std::pair<unsigned long, std::string>> prev; // pid -> ticks, name
	uint64_t at = 0;
};

std::string top_cpu(cpu_sample &cs)
{
	std::map<int, std::pair<unsigned long, std::string>> now;
	DIR *d = opendir("/proc");
	if (!d) return "";
	while (struct dirent *de = readdir(d))
	{
		int pid = atoi(de->d_name);
		if (pid <= 0) continue;
		std::string st = read_small((std::string("/proc/") + de->d_name + "/stat").c_str());
		size_t a = st.find('('), b = st.rfind(')');
		if (a == std::string::npos || b == std::string::npos) continue;
		unsigned long ut = 0, stt = 0;
		// after ")": state ppid pgrp session tty tpgid flags minflt cminflt majflt cmajflt utime stime
		if (sscanf(st.c_str() + b + 2, "%*c %*d %*d %*d %*d %*d %*u %*u %*u %*u %*u %lu %lu", &ut, &stt) != 2) continue;
		now[pid] = { ut + stt, st.substr(a + 1, b - a - 1) };
	}
	closedir(d);

	uint64_t t = mono_ms();
	std::vector<std::pair<double, std::string>> use;
	if (cs.at && t > cs.at)
	{
		for (auto &p : now)
		{
			auto it = cs.prev.find(p.first);
			if (it == cs.prev.end()) continue;
			double pct = (p.second.first - it->second.first) * 10.0 * 1000.0 / (t - cs.at) / 10.0; // ticks of 10 ms
			if (pct >= 5) use.push_back({ pct, p.second.second + "[" + std::to_string(p.first) + "]" });
		}
	}
	cs.prev.swap(now);
	cs.at = t;
	std::sort(use.begin(), use.end(), [](const std::pair<double, std::string> &x, const std::pair<double, std::string> &y) { return x.first > y.first; });
	std::string out;
	for (size_t i = 0; i < use.size() && i < 4; i++)
	{
		char buf[96];
		snprintf(buf, sizeof(buf), "%s%s %.0f%%", i ? ", " : "", use[i].second.c_str(), use[i].first);
		out += buf;
	}
	return out;
}

// what the main thread waits for in the kernel (D = disk or network)
std::string main_wait()
{
	if (!main_tid) return "";
	char path[64];
	snprintf(path, sizeof(path), "/proc/self/task/%d/stat", main_tid);
	std::string st = read_small(path);
	size_t b = st.rfind(')');
	char state_c = (b != std::string::npos && b + 2 < st.size()) ? st[b + 2] : '?';
	snprintf(path, sizeof(path), "/proc/self/task/%d/wchan", main_tid);
	std::string wchan = read_small(path);
	return std::string("state ") + state_c + (wchan.empty() || wchan == "0" ? "" : ", waiting in " + wchan);
}

std::string steps_now()
{
	std::string s;
	pthread_mutex_lock(&mtx);
	for (auto &x : steps) s += (s.empty() ? "" : " > ") + x;
	pthread_mutex_unlock(&mtx);
	return s.empty() ? "(no step open)" : s;
}

void log_main(const char *who, const std::string &text)
{
	pthread_mutex_lock(&mtx);
	write_line(who, text);
	pthread_mutex_unlock(&mtx);
}

void *watchdog(void *)
{
	cpu_sample cs;
	uint64_t stall_start = 0, last_report = 0, last_health = 0;
	top_cpu(cs);
	for (;;)
	{
		usleep(500000);
		uint64_t now = mono_ms();
		uint64_t beat = beat_ms;

		if (beat_seen && beat && now - beat > 1500)
		{
			if (!stall_start)
			{
				stall_start = beat;
				last_report = 0;
			}
			if (now - last_report >= (last_report ? 5000u : 0u))
			{
				last_report = now;
				std::string cpu = top_cpu(cs);
				log_main("WATCH", "main loop stalled for " + std::to_string((now - stall_start) / 1000.0).substr(0, 5) + " s, in: " + steps_now() +
					" | " + main_wait() + " | " + loadavg_mem() + (cpu.empty() ? "" : " | CPU: " + cpu));
			}
		}
		else if (stall_start)
		{
			log_main("WATCH", "main loop running again after " + std::to_string((now - stall_start) / 1000.0).substr(0, 5) + " s");
			stall_start = 0;
		}

		// the first 3 minutes of the process: the load every 2 s (5 s after the first minute)
		if (now - t_start < 180000 && now - last_health >= (now - t_start < 60000 ? 2000u : 5000u) && !stall_start)
		{
			last_health = now;
			std::string cpu = top_cpu(cs);
			log_main("WATCH", loadavg_mem() + (cpu.empty() ? "" : " | CPU: " + cpu) + " | step: " + steps_now());
		}
	}
	return 0;
}

// stdout and stderr go to the log file as they are (a program which inherits them keeps writing there;
// a pipe with a thread would kill the next MiSTer, started by exec, with SIGPIPE). They have no time:
// the lines of the watchdog, every 2-5 s, tell the time of what is between them
void start_tee()
{
	int fd = fileno(logf);
	fflush(stdout);
	fflush(stderr);
	dup2(fd, 1);
	dup2(fd, 2);
	setvbuf(stdout, 0, _IOLBF, 0);
	setvbuf(stderr, 0, _IONBF, 0);
}

void start(const std::string &path)
{
	// a file which grows without end is no use: the old one is kept as debug.log.old
	struct stat st;
	if (!stat(path.c_str(), &st) && st.st_size > 2 * 1024 * 1024) rename(path.c_str(), (path + ".old").c_str());
	logf = fopen(path.c_str(), "a");
	if (!logf)
	{
		state = OFF;
		pending.clear();
		return;
	}
	state = ON;
	fprintf(logf, "\n========== frontier debug log, new process ==========\n");
	for (auto &l : pending) fputs(l.c_str(), logf);
	pending.clear();
	fflush(logf);
	write_line("main", std::string("log on, file ") + path);
	write_line("main", loadavg_mem());
	pthread_t th;
	if (!pthread_create(&th, 0, watchdog, 0)) pthread_detach(th);
	start_tee();
}

} // namespace

void fe_dbg_boot(int argc, char **argv)
{
	pthread_mutex_lock(&mtx);
	if (!t_start)
	{
		t_start = mono_ms();
		main_thr = pthread_self();
		main_tid = my_tid();
		have_main = 1;
		std::string text = "MiSTer starts, pid " + std::to_string(getpid());
		for (int i = 1; i < argc; i++) text += std::string(i == 1 ? ", core " : " ") + argv[i];
		write_line("main", text);
	}
	pthread_mutex_unlock(&mtx);

#ifdef FE_DEBUG_LOG_DEFAULT
	// debug build: the log starts with the program
	pthread_mutex_lock(&mtx);
	int undecided = state == UNDECIDED;
	pthread_mutex_unlock(&mtx);
	if (undecided) fe_dbg_configure("/media/fat/frontier", 1);
#endif
}

void fe_dbg_configure(const std::string &dir, int on)
{
	pthread_mutex_lock(&mtx);
	if (state == UNDECIDED)
	{
		if (on)
		{
			std::string path = dir + "/debug.log";
			start(path);
			if (state == OFF) start("/media/fat/frontier_debug.log");
		}
		else
		{
			state = OFF;
			pending.clear();
			pending.shrink_to_fit();
		}
	}
	pthread_mutex_unlock(&mtx);
}

int fe_dbg_on()
{
	return state == ON;
}

void fe_dbg(const char *fmt, ...)
{
	if (state == OFF) return;
	char buf[1024];
	va_list ap;
	va_start(ap, fmt);
	vsnprintf(buf, sizeof(buf), fmt, ap);
	va_end(ap);
	char who[24];
	pthread_mutex_lock(&mtx);
	write_line(who_am_i(who, sizeof(who)), buf);
	pthread_mutex_unlock(&mtx);
}

void fe_dbg_once(const char *text)
{
	if (state == OFF) return;
	pthread_mutex_lock(&mtx);
	if (std::find(once_done.begin(), once_done.end(), text) == once_done.end())
	{
		once_done.push_back(text);
		char who[24];
		write_line(who_am_i(who, sizeof(who)), text);
	}
	pthread_mutex_unlock(&mtx);
}

void fe_dbg_beat()
{
	if (state != ON) return;
	if (!beat_seen)
	{
		beat_seen = 1;
		fe_dbg("main loop running");
	}
	beat_ms = mono_ms();
}

fe_dbg_scope::fe_dbg_scope(const char *name, int always_, const char *detail) : always(always_), active(state != OFF), main_thread(0), t0(0)
{
	if (!active) return;
	label = name;
	if (detail && *detail) label += std::string(" ") + detail;
	t0 = mono_ms();
	pthread_mutex_lock(&mtx);
	main_thread = have_main && pthread_equal(pthread_self(), main_thr);
	if (main_thread) steps.push_back(label);
	if (always)
	{
		char who[24];
		write_line(who_am_i(who, sizeof(who)), "begin: " + label);
	}
	pthread_mutex_unlock(&mtx);
}

fe_dbg_scope::~fe_dbg_scope()
{
	if (!active) return;
	uint64_t dt = mono_ms() - t0;
	pthread_mutex_lock(&mtx);
	if (main_thread && !steps.empty()) steps.pop_back();
	if (always || dt >= 30)
	{
		char who[24];
		char buf[64];
		snprintf(buf, sizeof(buf), "%s %llu ms: ", always ? "end:  " : "SLOW:", (unsigned long long)dt);
		write_line(who_am_i(who, sizeof(who)), buf + label);
	}
	pthread_mutex_unlock(&mtx);
}
