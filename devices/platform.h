#ifndef HENGEVM_PLATFORM_H
#define HENGEVM_PLATFORM_H

#include <stdint.h>

/* The identities a Mac reports, made the way OpenCore's PlatformInfo makes them: all of them come
   from the machine's own ECID -- which is already its identity, the disk was installed under it --
   and the primary Ethernet address, so a Mac keeps every one of them across boots and no two Macs
   share them. OpenCore asks for the same set (SystemSerialNumber, MLB, SystemUUID, ROM); this
   derives them instead of asking, which is the difference between a VM and a real Mac.

   There is no SMBIOS on an arm64 Mac. The serial and the model go to the guest through the
   vmapple config region (devices/cfg.c); the rest are written into the firmware's own device tree
   properties while iBoot runs (host/dt_fixup.c), which is how the firmware hands them to the
   kernel. Nothing on disk changes. */
typedef struct HvPlatformId {
    /* IOPlatformSerialNumber: twelve characters, Apple's shape -- three for the plant, then nine.
       The alphabet leaves out I and O so they cannot be misread as 1 and 0. */
    char serial[13];
    /* The board serial (MLB): seventeen characters from the same alphabet. OpenCore generates it
       from the serial so the two agree; this does the same, so a guest that compares them (some
       macOS setup and iCloud paths do) sees one machine. */
    char mlb[18];
    /* IOPlatformUUID, also the device tree's system-id: sixteen bytes, a version 4 UUID's shape
       but derived from the ECID rather than random, so it survives a reboot like a real Mac's. */
    uint8_t uuid[16];
    /* ROM: what macOS reports as the firmware's address, which OpenCore sets to the primary
       Ethernet MAC. Henge's NIC already reports that address (the config region's mac_en0), so
       this is that address and not a second, disagreeing one. */
    uint8_t rom[6];
    /* Model Number: the part number System Information shows beside the model identifier, eleven
       characters with the leading Z of a build-to-order machine. A guest that shows it (About This
       Mac, some updaters, some licence checks) read nothing before, because the firmware's tree
       leaves the property as a reference into its own configuration. */
    char model_number[12];
} HvPlatformId;

/* serial_override (NULL or empty: use the ECID) is --serial, so a Mac named by hand keeps its
   board serial and UUID derived from the name it was given. Same ECID and serial always give the
   same identities. */
void hv_platform_from_ecid(HvPlatformId *out, uint64_t ecid, const uint8_t mac[6], const char *serial_override);

/* The UUID as macOS writes it: 8-4-4-4-12 upper case, NUL terminated (out holds 37 bytes). */
void hv_platform_uuid_text(const uint8_t uuid[16], char out[37]);

#endif
