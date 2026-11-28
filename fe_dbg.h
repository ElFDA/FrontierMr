#ifndef FE_DBG_H
#define FE_DBG_H

// Timeline of the start of MiSTer with Frontier, to find what makes it slow: a log file with the
// time of every step, which function the main loop is stuck in when it stops answering, what the
// kernel says it waits for and which processes use the CPU. Off by default: debug_log=1 in
// frontier.ini (or a build made with FE_LOG=1, which starts at once). The log is
// frontier/debug.log on the SD card (text, can be sent to the author).
//
// Everything written to stdout/stderr by MiSTer and Frontier ("frontier: ...") goes into the log too
// (without the time: the lines of the log around it tell it).

#include <string>

// first call of main(): what is started and with which arguments. Until fe_dbg_configure() the lines
// are kept in memory
void fe_dbg_boot(int argc, char **argv);
// decides (debug_log of frontier.ini); the file is <dir>/debug.log
void fe_dbg_configure(const std::string &dir, int on);
int  fe_dbg_on();

void fe_dbg(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
// like fe_dbg, only the first time (name = the text)
void fe_dbg_once(const char *text);
// the main loop is alive (every turn of the scheduler)
void fe_dbg_beat();

// a step of the main thread: the "stalled in" of the log names the open steps.
// always = 1: start and end are logged; 0: only when it lasts 30 ms or more (as "slow")
struct fe_dbg_scope
{
	fe_dbg_scope(const char *name, int always = 0, const char *detail = "");
	fe_dbg_scope(const char *name, const std::string &detail) : fe_dbg_scope(name, 0, detail.c_str()) {}
	fe_dbg_scope(const char *name, int always, const std::string &detail) : fe_dbg_scope(name, always, detail.c_str()) {}
	~fe_dbg_scope();

private:
	std::string label;
	int always, active, main_thread;
	unsigned long long t0;
};

#define FE_DBG_CAT2(a, b) a##b
#define FE_DBG_CAT(a, b) FE_DBG_CAT2(a, b)
// FE_DBG_SCOPE("what") / FE_DBG_SCOPE("what", path): logged only when slow
// FE_DBG_PHASE("what") / FE_DBG_PHASE("what", path): start and end always logged
#define FE_DBG_SCOPE(...) fe_dbg_scope FE_DBG_CAT(fe_dbg_s_, __LINE__)(__VA_ARGS__)
#define FE_DBG_PHASE(name, ...) fe_dbg_scope FE_DBG_CAT(fe_dbg_p_, __LINE__)(name, 1, ##__VA_ARGS__)

#endif
