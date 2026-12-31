// A member card (SPEC.md 7, Members): this MiSTer's own Ed25519 key and its
// login to the netplay server. The key (netplay/member.key: 32 random bytes
// as hex, made the first time) never leaves the MiSTer; the login signs the
// server's nonce and gives a ticket for a day, which the requests (t=) and
// the REG (a 10th field, only to a server whose hello said members) carry.
//
// One thread logs in (member_start, at core load): it renews the ticket
// before its end and says on the OSD what the server answered. Everything
// else (the session's REG, the high scores, the BS-X requests) only reads the
// ticket from memory (member_cached), so nothing waits on the network but
// that thread. Safe from any thread.
#ifndef MEMBER_H
#define MEMBER_H

#include <cstdint>
#include <functional>
#include <string>

struct MemberServer
{
	std::string host;
	uint16_t    port = 0;
	std::string key;    // the players' key (netplay.ini key=, "-" when empty)
	std::string name;   // the name to ask for (netplay.ini name=, else MiSTer-xxxx)
};

struct MemberLogin
{
	std::string ticket;  // "" none
	std::string name;    // the name the server gave (another when the asked one is taken)
	bool        t2 = false;  // hello said t2: a REG may carry the ticket's MAC instead (SPEC.md 7, Members)
	std::string number;  // NP-XXXX-XXXX
};

// member_set_path: where the key lives (Main: <SD>/netplay/member.key).
void member_set_path(const std::string &path);
// member_set_on: netplay.ini member= (off: no card, names as before).
void member_set_on(bool on);
// member_wanted: member=on and the key's place set (Main): a login may come.
bool member_wanted();

// member_start: the login thread for this server (Main: at core load, with
// netplay.ini's server); say gets the server's answer for the OSD, once
// (another name, a card refused). It stops the one before. member_stop:
// the thread ends (without waiting for it: one in a name lookup finishes on
// its own, and what it brings back is still for this server).
void member_start(const MemberServer &s, const std::function<void(const std::string &)> &say);
void member_stop();

// member_ticket: the ticket for this server, logging in first when there is
// none (or member_forget() made it stale) or it is due to be renewed; a ticket
// still good is kept while a renewal fails. "" when member=off, the server has
// no member cards (no hello there: asked again after 10 minutes), the card is
// refused (10 minutes), or the login failed (a minute). stop: true when the
// caller has to go, checked while waiting (a stopped login is not a failed one).
std::string member_ticket(const MemberServer &s, const std::function<bool()> &stop, MemberLogin *out = nullptr);

// member_check: asks the server whether the ticket is still its own (at most
// once per min_age seconds; the member thread: every 10 minutes): a ticket it
// forgot (a block, its tickets gone) is dropped, and the next member_ticket()
// logs in again. A server without /whoami is not asked again.
void member_check(const MemberServer &s, const std::function<bool()> &stop, int min_age);

// member_cached: the ticket for this server if there is one, without the
// network (the session's REG, the high scores, BS-X).
std::string member_cached(const MemberServer &s, MemberLogin *out = nullptr);

// member_forget: the server said "login" to a REG with this ticket (it
// started anew, or a day went by): the next member_ticket() logs in again.
// A newer ticket than that one stays.
void member_forget(const std::string &ticket);

// member_message: the server's answer to a login as one line for the OSD,
// once ("" when there is nothing to tell): a name taken, a card refused.
std::string member_message();

#endif
