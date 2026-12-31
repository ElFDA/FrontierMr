# Online play

Two MiSTers play the same game together over the internet or at home. The
netplay is the work of [misternetplay](https://github.com/vivitheblackmage/misternetplay)
(vivitheblackmage): its engine is inside Frontier's `MiSTer`, and Frontier adds
the entries to start it. Thanks to that project for all of it: its page has the
full guide of each system, the server and Mesen for the PC.

It is new in Frontier. Tried so far: SNES, a MiSTer with Mesen on a PC, hosting
and joining. The other systems have the same engine and have not been tried with
Frontier yet: please [report](https://github.com/ElFDA/FrontierMr/issues) what
does not work (what is about the cores or the server goes to misternetplay).

| System | Netplay core | In Frontier |
|---|---|---|
| NES, SNES | `NES_netplay`, `SNES_netplay` | details of a game, Online rooms |
| Game Boy, Game Boy Color (link cable) | `GAMEBOY2P_netplay` | details of a game, Online rooms |
| Game Boy Advance (Wireless Adapter games) | `GBA_netplay` | details of a game |
| Neo Geo cartridges (AES) | `NeoGeo_netplay` | details of a game |
| Bubble Bobble (arcade), ao486 | `jtbubl-netplay`, `ao486_netplay` | from the OSD of the core, see misternetplay's guide |

## Install

Frontier has the engine, not the cores.

1. Take `mister-netplay-<version>.zip` from the
   [misternetplay releases](https://github.com/vivitheblackmage/misternetplay/releases)
   and copy the `_Netplay` folder, inside its `SD card` folder, to the root of
   the SD card (`/media/fat`). Your normal cores stay as they are. For Bubble
   Bobble copy its `_Arcade` folder too, for ao486 follow its guide.
2. **Do not run its `netplay_on` script** and do not copy `MiSTer_online`: that
   is another `MiSTer` program, which would take the place of Frontier.
3. Both players use the same version of the netplay cores.

## Settings

Frontier Settings -> **Online play**. A on an entry with text: type it on a
keyboard, Enter saves. They are written in `/media/fat/netplay.ini`, which can
be edited on a PC too.

| Entry | What it is | In `netplay.ini` |
|---|---|---|
| Your name | shown to the others, at most 12 characters | `name=` |
| Server | a netplay-server, `address` or `address:port` | `server=` |
| Server key | the key of that server | `key=` |
| Host address (no server) | the other MiSTer, to join it directly | `peer=` |
| Input delay (frames) | 2-15: 2 at home, 3-6 over the internet; the host's counts | `delay=` |
| Direct connection | OFF: always through the server | `direct=` |
| New room notices | a message in Frontier when a room opens | `notify=` |

**With a server** nobody opens ports, and the open rooms are listed. A server
is a program for Windows, Linux or Raspberry Pi: one of you runs it, see
[misternetplay-server](https://github.com/vivitheblackmage/misternetplay-server).
**Without a server** the host forwards UDP port 7845 of the router to the
MiSTer, and the other player writes the host's address.

## With one MiSTer

NES and SNES can be played against a PC (Windows, Linux) with
[mistermesen](https://github.com/vivitheblackmage/mistermesen), Mesen with the
same netplay: **Net Play -> MiSTer netplay...**, the same server and key, then
Join or Host.

## Play

* **Host**: X on a game -> **Play online...** -> **Host this game**. The netplay
  core starts and waits for the other player.
* **Join from the rooms**: main screen -> **Online rooms** -> A on a room
  ("Alex - Contra (NES)"). The entry is there when a server is set and the
  netplay cores are installed. You need the same game file in your games
  folder (whatever its name), or the server must have it: Frontier finds it and
  loads it by itself. The first time on a system it reads all its games, which
  takes minutes with thousands of them: a file with the same name as the host's
  is found first, in a few seconds.
* **Join with your game**: X on the game -> Play online... -> **Join a room with
  this game**. This is the way for Neo Geo, GBA and for playing without a server.
* A game with more versions has a **Version** line: A chooses the next one. Both
  players need the very same file.

"Play online..." is in the details only if the netplay core of that system is
installed. Games inside a zip file can't be played online (Neo Geo romsets can).

Before the session Frontier sets what the core needs, without saving it: RAM
Clear on the NES, the Wireless Adapter on the GBA, Console (AES) on the Neo Geo.
The messages of a session show in a box on the screen and are kept in
`/media/fat/netplay/netplay.log`; misternetplay's guide explains them.

The analog output (CRT) of the SNES can go black for a moment while the game
waits for the other player: a longer input delay helps.

An online game goes in Recent as the normal game, and Coin-Op mode never starts
one by itself.

## Satellaview

With a server which has its Satellaview town on, a BS-X game started in
`SNES_netplay` shows that town. Frontier has no entry for it yet: start the core
from MiSTer -> `_Netplay` -> `_Cores`. See
[misternetplay](https://github.com/vivitheblackmage/misternetplay#the-satellaview-town-snes).
