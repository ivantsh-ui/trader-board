// Over-the-air firmware update for the TRADER board (3.49", COM5).
//
// The board pulls a new image from the rig over plain HTTP and writes it
// into the app1 slot with the Update library, then reboots into it. This is
// the same pull-based design as the pet board's ota143, retargeted at the
// ticker service the trader board already talks to (:8766) so the firmware
// needs no second address or port.
//
// WHY PULL AND NOT PUSH: the rig has no way to open a connection TO the
// board -- it sits behind the router. So the board asks, the rig answers.
// Serial RX is dead on this board anyway, so a serial-triggered push was
// never an option.
//
// THE SAFETY NET -- WHY A BROKEN UPDATE CANNOT BRICK THE BOARD:
//   1. partitions.csv keeps app0 at 0x20000 and puts app1 AFTER it, so the
//      running image stays valid.
//   2. The image is verified BEFORE it is activated: the SHA-256 the rig
//      publishes in the manifest is checked against the bytes that arrived,
//      and a mismatch aborts with app0 still the boot target.
//   3. If the bootloader has rollback enabled, a fresh OTA image boots in
//      PENDING_VERIFY and begin() confirms it once setup() is reached; a
//      new image that crashes before confirming rolls back on the next reset.
//
// The one thing this cannot fix is an image that boots, confirms itself,
// and is then broken -- that is what testing an update before trusting it
// is for.
#pragma once

#include <stdint.h>

namespace ota349 {

// Start the update task. It waits for WiFi, then checks the rig for a new
// image on a slow timer. Safe to call once.
void begin();

// True while an update is in progress (downloading or writing).
bool busy();

// The version string the board is running, e.g. "0.1.11-trader349".
const char* version();

// The version the rig last reported as available, or "" if none.
const char* availableVersion();

// True when the LAST manifest check succeeded. False means the rig was
// unreachable (or the manifest unreadable) on the most recent try -- the
// failure that orphans the board when the laptop leaves the 'tts' network.
bool lastCheckOk();

// How many checks have run, and how many updates have completed.
uint32_t checks();
uint32_t applied();

}  // namespace ota349