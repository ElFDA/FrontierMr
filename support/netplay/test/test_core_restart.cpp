// test_core_restart.cpp: a core load where MiSTer.ini's main= for the core
// names another Main than the one that loaded it (T3).
//
// The Main that loads a core starts again with it (fpga_load_rbf ->
// app_restart), and that Main changes to the main= binary (user_io_init ->
// app_restart(path, xml, exe)). With one Main in [Menu] main= and
// another in [SNES] main= every SNES session ended in
// "Netplay: core did not respond"; with the same in both it played.
//
// The real fpga_io.cpp runs here (fpga_io_x86.cpp: the file without its ARM
// assembly, see the Makefile) against a fake register window. Every write to
// the GPO register is caught (the page is read-only: SIGSEGV lets one
// instruction through, SIGTRAP records the value) and given to a model of
// what the core reset does in the FPGA:
//   sys/sys_top.v (reset_req): gp_out[31:30] = 01 sets it; 10 right after 00
//     clears it (what fpga_io_init's 0 and the first SPI write do)
//   sys/f2sdram_safe_terminator.sv: a reset raised after the first release
//     ("init_reset_deasserted") puts it in its terminating mode: the core's
//     requests are not passed on to the HPS port, but its waitrequest is, so a
//     read the core makes then looks taken and its data never comes
//   rtl/ddram.sv (SNES and NES): no reset; waits for that data for ever,
//     and serves no other DDR3 request of the core after it
//   rtl/netplay.sv: reset only at power on (~clock_locked; the PLL is never
//     reset), reads CTRL every 4096 clocks, the core reset or not
// So a core reset raised while the core runs leaves its DDR3 path dead until
// the FPGA is loaded again. A Verilator bench of those RTL files (the SNES
// core's) with a fake HPS port gives the same: MAGIC and STATUS
// IDLE written, then CTRL never read after the second reset. The session is
// the real Session; its fake FPGA steps only while the model says the DDR3
// path works. NP_DUMP=1 lists the GPO writes.
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <ucontext.h>
#include <unistd.h>
#include <string>

#include "../../../fpga_io.h"
#include "../../../shmem.h"
#include "../netplay_proto.h"
#include "../netplay_session.h"
#include "fake_fpga.h"

using namespace netplay;

static int g_fail = 0, g_checks = 0;
#define CHECKM(c, ...) do { g_checks++; if (!(c)) { g_fail++; printf("  FAIL %s:%d: ", __FILE__, __LINE__); printf(__VA_ARGS__); printf("\n"); } } while (0)

// ---- what fpga_io.cpp calls outside itself ----
static const uint32_t REG_BASE = 0xFF000000, REG_SIZE = 0x01000000;
static uint8_t *regs;                       // the register window (shared with forked children)
static uint8_t other[0x1000];
void *shmem_map(uint32_t address, uint32_t size) { return address == REG_BASE && size == REG_SIZE ? regs : other; }
int shmem_unmap(void *, uint32_t) { return 0; }
void OsdDisable() {}
void Info(const char *, int, int, int, int) {}
const char *getStorageDir(int) { return "/tmp"; }
const char *getRootDir() { return "/tmp"; }
int FileLoad(const char *, void *, int) { return 0; }
void input_switch(int) {}
void input_uinp_destroy() {}
void offload_stop() {}
void netplay_stop(void) {}

// ---- the GPO register's writes, in order (shared memory: app_restart runs in a child) ----
static const uint32_t GPO = 0x706010, GPI = 0x706014, PAGE = 0x706000;   // SOCFPGA_MGR_ADDRESS + 0x10, 0x14
enum { EV_GPO, EV_TIME, EV_PROGRAMMED };
struct Log { volatile int n; uint8_t kind[4096]; uint32_t val[4096]; };
static Log *ev;

static void add(int kind, uint32_t v)
{
	int i = ev->n;
	if (i >= 4096) return;
	ev->kind[i] = (uint8_t)kind;
	ev->val[i] = v;
	ev->n = i + 1;
}

static void on_segv(int, siginfo_t *si, void *ctx)
{
	uint8_t *a = (uint8_t *)si->si_addr;
	if (a < regs + PAGE || a >= regs + PAGE + 4096)
	{
		signal(SIGSEGV, SIG_DFL);           // a real fault: again, unhandled
		return;
	}
	mprotect(regs + PAGE, 4096, PROT_READ | PROT_WRITE);
	((ucontext_t *)ctx)->uc_mcontext.gregs[REG_EFL] |= 0x100;   // the store, then SIGTRAP
}

static void on_trap(int, siginfo_t *, void *ctx)
{
	add(EV_GPO, *(volatile uint32_t *)(regs + GPO));
	mprotect(regs + PAGE, 4096, PROT_READ);
	((ucontext_t *)ctx)->uc_mcontext.gregs[REG_EFL] &= ~0x100;
}

// ---- the FPGA (see the top) ----
struct Fpga
{
	int  gp = 1;                  // gp_out[31:30] as last sampled (fpga_load_rbf left 01)
	bool reset_req = true;
	bool released = false;        // f2sdram_safe_terminator: init_reset_deasserted
	bool terminating = false;
	bool ddr_dead = false;
	int  lost_at = -1;            // the event after which a read was lost

	// (each write is held for many 50 MHz samples: an MMIO write to the
	// HPS's FPGA manager takes far longer than a clock)
	void gpo(uint32_t v)
	{
		int g = (int)(v >> 30);
		if (g == 1) reset_req = true;
		if (g == 2 && gp == 0) reset_req = false;
		gp = g;
		if (!reset_req) { released = true; terminating = false; }
		else if (released) terminating = true;
	}
	// time passes (an exec, user_io_init): netplay.sv reads CTRL
	void time(int at) { if (terminating && !ddr_dead) { ddr_dead = true; lost_at = at; } }
};

static Fpga replay(int *lost_at)
{
	Fpga f;
	for (int i = 0; i < ev->n; i++)
	{
		if (ev->kind[i] == EV_PROGRAMMED) f = Fpga();
		else if (ev->kind[i] == EV_GPO) f.gpo(ev->val[i]);
		else f.time(i);
	}
	*lost_at = f.lost_at;
	return f;
}

// app_restart as Main calls it, in a child (it forks and execs this binary
// again with "--restarted", which ends at once)
static char self[1024];
static void restart(const char *exe)
{
	fflush(stdout);
	pid_t p = fork();
	if (p == 0)
	{
		alarm(20);
		app_restart("--restarted", nullptr, exe);
		_exit(3);
	}
	int st = 0;
	waitpid(p, &st, 0);
	CHECKM(WIFEXITED(st) && WEXITSTATUS(st) == 0, "app_restart's process ended with %d", st);
}

// a Main starts (fpga_io_init) and talks to the core (fpga_core_id: SPI)
static void main_starts()
{
	fpga_io_init();
	fpga_core_id();
}

// the session as the netplay thread runs it: armed only if the DDR3 path works
static std::string session(bool ddr_ok)
{
	FakeFpga f(0, SYS_SNES);
	Recording rec;
	LocalInfo li {};
	li.system = SYS_SNES;
	li.snes.wram = 1;
	li.snes.aram = 3;
	memcpy(li.core_build, "SNES_20261122___", 16);
	Session s(M_RECORD, 2, f.mb, nullptr, &rec, 0x31);
	s.set_local(li);
	for (uint64_t now = 1; now < 5000 && s.phase() != PH_DONE; now++)
	{
		if (ddr_ok) f.step(now);
		s.step(now);
		if (s.reload_requested()) return s.message();
	}
	return s.message();
}

static void load_core(const char *what, bool main_switch)
{
	printf("%s\n", what);
	ev->n = 0;
	fpga_core_reset(1);          // fpga_load_rbf: before the FPGA is programmed
	add(EV_PROGRAMMED, 0);       // socfpga_load: a new image, its reset held (01)
	add(EV_TIME, 0);
	restart(nullptr);            // fpga_load_rbf -> app_restart(path, xml): this Main again
	add(EV_TIME, 0);
	main_starts();
	add(EV_TIME, 0);             // user_io_init up to the main= check
	if (main_switch)
	{
		restart(self);           // user_io_init -> app_restart(path, xml, main)
		add(EV_TIME, 0);         // the exec of the main= binary
		main_starts();
		add(EV_TIME, 0);
	}
	int lost_at;
	Fpga f = replay(&lost_at);
	std::string m = session(!f.ddr_dead);
	int writes = 0;
	for (int i = 0; i < ev->n; i++) writes += ev->kind[i] == EV_GPO;
	printf("  %d GPO writes, DDR3 path %s; session: %s\n", writes, f.ddr_dead ? "dead" : "alive", m.c_str());
	if (getenv("NP_DUMP")) for (int i = 0; i < ev->n; i++) printf("    %d %s %08x\n", i, ev->kind[i] == EV_GPO ? "gpo" : ev->kind[i] == EV_TIME ? "time" : "programmed", ev->val[i]);
	CHECKM(!f.ddr_dead, "a read was lost at event %d (the core reset raised while the core ran)", lost_at);
	CHECKM(m == "Netplay: loading ROM", "session: '%s'", m.c_str());
}

int main(int argc, char **argv)
{
	if (argc > 1 && !strcmp(argv[1], "--restarted")) return 0;
	ssize_t n = readlink("/proc/self/exe", self, sizeof(self) - 1);
	if (n <= 0) { printf("FAIL: no /proc/self/exe\n"); return 1; }
	self[n] = 0;

	regs = (uint8_t *)mmap(nullptr, REG_SIZE, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
	ev = (Log *)mmap(nullptr, sizeof(Log), PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
	if (regs == MAP_FAILED || ev == MAP_FAILED) { printf("FAIL: mmap\n"); return 1; }
	*(volatile uint32_t *)(regs + GPI) = 0x5CA623A4;   // a MiSTer core answering, SPI acknowledged
	struct sigaction sa;
	memset(&sa, 0, sizeof(sa));
	sa.sa_flags = SA_SIGINFO | SA_NODEFER;
	sa.sa_sigaction = on_segv;
	sigaction(SIGSEGV, &sa, nullptr);
	sa.sa_sigaction = on_trap;
	sigaction(SIGTRAP, &sa, nullptr);
	mprotect(regs + PAGE, 4096, PROT_READ);

	// the model itself: a core reset raised after a release kills the DDR3 path
	printf("the model: the core reset raised while the core runs\n");
	ev->n = 0;
	add(EV_PROGRAMMED, 0);
	main_starts();
	add(EV_TIME, 0);
	fpga_core_reset(1);
	add(EV_TIME, 0);
	int lost_at;
	Fpga f = replay(&lost_at);
	CHECKM(f.ddr_dead && lost_at >= 0, "the model did not lose the read (%d GPO writes)", ev->n);
	CHECKM(session(!f.ddr_dead) == "Netplay: core did not respond", "a dead DDR3 path must fail the arming");

	load_core("a core load, the same Main after it (main= is this Main)", false);
	load_core("a core load, then MiSTer.ini main= another Main", true);

	printf("%s: %d checks, %d failed\n", g_fail ? "FAIL" : "PASS", g_checks, g_fail);
	return g_fail ? 1 : 0;
}
