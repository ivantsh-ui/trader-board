#pragma once

// The trader firmware's compiled identity.
//
// Mirrors ../FirmwareVersion.h's pattern but StackChan-free: the trader
// build carries NO STACKCHAN_* defines (standing rule -- the trader board
// is not a pet board), so it stamps its own TRADER_BUILD= record instead.
//
// WHY THE RECORD EXISTS: the rig's OTA service greps the built image for
// this string and refuses to serve it if it disagrees with the version in
// platformio.ini. That is the stale-image guard -- without it, bumping the
// version without rebuilding would make the board install an old image, see
// the manifest still newer, and try to update again forever.
//
// kRecord must land in firmware.bin for the rig to read it. Referencing
// kBuild (a pointer into kRecord) ODR-uses the array, so the linker keeps
// it; ota349::version() returns kBuild and the boot log prints it.
#ifndef TRADER_FIRMWARE_VERSION
#define TRADER_FIRMWARE_VERSION "dev"
#endif

namespace trader_version {
// The full record, e.g. "TRADER_BUILD=0.1.11-trader349".
inline constexpr char kRecord[] = "TRADER_BUILD=" TRADER_FIRMWARE_VERSION;
// The bare version, e.g. "0.1.11-trader349" (points into kRecord).
inline constexpr const char* kBuild = kRecord + sizeof("TRADER_BUILD=") - 1;
}  // namespace trader_version