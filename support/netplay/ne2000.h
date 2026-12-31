#ifndef NP_NE2000_H
#define NP_NE2000_H

#include <stdint.h>
#include <stddef.h>

// The wire behind the ao486 core's NE2000 (rtl/soc/ne2000, from upstream
// ao486 PR #238). The card exchanges raw Ethernet frames with Main through a
// 64 KB window in DDR3 at ARM physical 0x1FF00000, the same window the A2065
// and the NeXT core use (one core runs at a time). The host network side
// (AF_PACKET sockets, the MAC filter, macvlan, tap) is the A2065 module's.
//
// OSD (ao486.sv): [66] Network Off/On, [68:67] the card's IRQ (the core's
// business), [65:64] the mode: Shared (eth0), eth1, MACVLAN, Bridge (tap0).

void ne2000_start(void);   // the core was loaded: publish the window
void ne2000_stop(void);    // another core: close the link, withdraw the window
void ne2000_poll(void);    // every pass of Main's loop

// Netplay room (SPEC 15.4): the card's frames go to the netplay thread and the
// other MiSTers instead of the MiSTer's own network. The window stays the main
// thread's; frames cross in two bounded queues.
void ne2000_room(bool on);                                  // main thread
bool ne2000_room_take(uint8_t *buf, size_t cap, size_t *len);   // netplay thread: a frame the card sent
void ne2000_room_give(const uint8_t *frame, size_t len);    // netplay thread: a frame for the card

#endif
