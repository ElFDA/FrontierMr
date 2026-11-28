// test of fe_dbg.cpp: dbg_test <dir>   (writes <dir>/debug.log)
#include <stdio.h>
#include <unistd.h>
#include "../../../fe_dbg.h"

int main(int argc, char **argv)
{
	fe_dbg_boot(argc, argv);
	{ FE_DBG_PHASE("before the decision"); usleep(50000); }
	fe_dbg_configure(argv[1], 1);
	printf("frontier: a line of stdout\n");
	fprintf(stderr, "frontier: a line of stderr\n");
	for (int i = 0; i < 6; i++) { fe_dbg_beat(); usleep(100000); }
	{
		FE_DBG_PHASE("frontier_start");
		FE_DBG_SCOPE("fast");
		{ FE_DBG_SCOPE("load_dir", "games/NES"); usleep(100000); }
		{
			FE_DBG_SCOPE("game root", "/media/network/games");
			// the main loop does not beat for 4 s
			sleep(4);
		}
	}
	fe_dbg_once("once");
	fe_dbg_once("once");
	for (int i = 0; i < 6; i++) { fe_dbg_beat(); usleep(100000); }
	fe_dbg("end");
	return 0;
}
