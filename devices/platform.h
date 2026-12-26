#ifndef HENGEVM_PLATFORM_H
#define HENGEVM_PLATFORM_H

#include <stdint.h>

/* The identities a Mac reports. A Henge Mac claims to be a Mac Apple shipped -- one of the profiles
   in devices/platform.c, either the ECID's desktop pick or one of the MacBooks the picker
   offers -- rather than the firmware's own "Apple Virtual Machine 1" / "VirtualMac2,1" placeholder,
   because macOS, its Setup Assistant and Apple's servers all read the model identifier, the
   product name, the serial and the board serial as one machine's.

   Rocket9876/Henge's GuestIdentity is the same idea; this keeps it in C, where the config region
   and the device tree read it. Every value comes from the machine's ECID -- which is already its
   identity, the disk was installed under it -- so a Mac keeps all of them across boots and no two
   Macs share them. The model is one of the profiles picked from the ECID, the serial is the
   ten-character form Apple has used since 2021 (three for the plant, then seven), and the board
   serial, UUID, model number and MAC follow from the same input.

   There is no SMBIOS on an arm64 Mac. The serial, model and SoC name go to the guest through the
   vmapple config region (devices/cfg.c); the rest are written into the firmware's own device tree
   properties while iBoot runs (host/dt_fixup.c), which is how the firmware hands them to the
   kernel. Nothing on disk changes. */
typedef struct HvPlatformId {
    /* IOPlatformSerialNumber: ten characters in the 2021-and-later shape -- three for the plant,
       then seven -- from Apple's alphabet (no I, no O). */
    char serial[13];
    /* The board serial (MLB): seventeen characters from the same alphabet, following the serial
       (same plant and next two characters) with a check character a recovery server validates. */
    char mlb[18];
    /* IOPlatformUUID, also the device tree's system-id: sixteen bytes, a version 4 UUID's shape
       but derived from the ECID rather than random, so it survives a reboot like a real Mac's. */
    uint8_t uuid[16];
    /* ROM: what macOS reports as the firmware's address, which OpenCore sets to the primary
       Ethernet MAC. Henge's NIC reports that same address (see hv_platform_mac_from_ecid), so
       this is that address and not a second, disagreeing one. */
    uint8_t rom[6];
    /* Model Number: the part number System Information shows beside the model identifier, eleven
       characters with the leading Z of a build-to-order machine. */
    char model_number[12];
    /* The model identifier, in the firmware's thirteen-character slot: "iMac21,1", "Mac13,1",
       "Macmini9,1", "Mac17,13". */
    char model[13];
    /* The product's name, as macOS shows it in About This Mac. The firmware's own slot is
       twenty-three characters ("Apple Virtual Machine 1"), but Apple's real names are longer
       -- "MacBook Pro (13-inch, M2, 2022)" is thirty-one -- and a real tree's property is as
       long as the name needs. host/dt_fixup.c grows the slot in the trees that can grow,
       so the name is kept whole here; one longer than the fixup can write is refused there
       rather than written cut short. */
    char product_name[40];
    /* The chip, as the guest's config region carries it ("Apple M1", "Apple M1 Max"). */
    char soc_name[16];
    /* The board identifier (target-type in the tree, e.g. "J714sap" for Mac17,9):
       the only identity field the display stack keys built-in-panel behaviour off,
       and the one the tree still carried as the virtual board. Empty when unknown. */
    char board_id[16];
} HvPlatformId;

/* The NIC address this Mac reports: one of Apple's OUIs and three bytes from the ECID. The
   firmware's 02:48:56:4d:00:01 is a locally administered address and the same on every Mac, which
   two Henge Macs on one network both carry. hv_platform_from_ecid stores this same address as
   the ROM. */
void hv_platform_mac_from_ecid(uint64_t ecid, uint8_t out[6]);

/* serial_override (NULL or empty: use the ECID) is --serial, so a Mac named by hand keeps its
   board serial, UUID and model number derived from the name it was given. Same ECID and serial
   always give the same identities. */
void hv_platform_from_ecid(HvPlatformId *out, uint64_t ecid, const uint8_t mac[6], const char *serial_override);

/* The profile a chosen model identifier names: its model, product name, chip and board
   identifier go into `out`; the serial, board serial, UUID and model number do not
   change. Returns 1 when the model is one this engine knows, 0 and leaves `out` alone
   otherwise. */
int hv_platform_model(HvPlatformId *out, const char *model);

/* Whether this model identifier is a Mac that has its own display (iMac, MacBook Pro): the
   display reports itself as the built-in one for these, which macOS answers with its built-in
   display behaviour. 0 for the screenless desktops and for anything unknown. */
int hv_platform_model_has_screen(const char *model);

/* The panel a model identifier ships with, when the machine has its own display: its
   native pixel size, its physical size in millimetres (what macOS divides by to get
   the density and the point size), and its centre top cut-out -- the notch (or, on the
   PROLED XDR models, the Dynamic Island, whose camera area macOS reports the same way)
   -- in native pixels. All zeroes for screenless desktops and unknown models. Filled
   only when the out pointer is non-NULL. */
void hv_platform_model_display(const char *model, uint32_t *px_w, uint32_t *px_h,
                               uint32_t *mm_w, uint32_t *mm_h,
                               uint32_t *cutout_w, uint32_t *cutout_h);

/* The DisplayID of the panel a model identifier ships with: the identifier macOS
   matches the built-in panel's description (and the cut-out inside it) by. The
   model's own panel supplies it, or a real panel of the same size (see
   devices/platform.c). 0 for a model with no panel of its own and for a panel not
   on that list. */
uint32_t hv_platform_model_display_id(const char *model);

/* The artwork-device-subtype a real tree of the model carries: its panel's native
   height in pixels (hv_platform_model_display), and the 13.6-inch Airs' 1665 (a
   pixel past their panels' 1664); the M2 13-inch Pro's tree names 0 (its Touch Bar
   panel has no artwork identity). The value /product's artwork-device-subtype holds. */
uint32_t hv_platform_model_artwork(const char *model);

/* Which of /product's display-identity keys a model's real tree carries, one bit per
   group of properties (see devices/platform.c and host/dt_fixup.c, which writes only
   the keys a model's own tree names):
     ARTWORK      artwork-device-subtype and artwork-scale-factor;
     OCCLUDED     partially-occluded-display (the camera housing the menu bar wraps);
     PANEL_FLAGS  has-round-cornered-mac-display, oled-display, supports-burnin-mitigation;
     FRONT_CAMERA front-cam-offset-from-center.
   0 for the desktops and anything unknown. */
enum {
    HV_DISPLAY_ARTWORK = 1 << 0,
    HV_DISPLAY_OCCLUDED = 1 << 1,
    HV_DISPLAY_PANEL_FLAGS = 1 << 2,
    HV_DISPLAY_FRONT_CAMERA = 1 << 3,
};
unsigned hv_platform_model_display_keys(const char *model);

/* The UUID as macOS writes it: 8-4-4-4-12 upper case, NUL terminated (out holds 37 bytes). */
void hv_platform_uuid_text(const uint8_t uuid[16], char out[37]);

/* The identity a machine identifier (ECID) makes, without a machine: the serial, board serial,
   model identifier, product name, UUID (as 8-4-4-4-12 text), model number and first NIC's MAC
   that hv_platform_from_ecid derives, each NUL-terminated in its own slot (13, 18, 16, 40, 37,
   12 and 18 bytes). Nothing is stored: the Mac's settings show these beside what the user changed. */
void hv_platform_generated(uint64_t ecid, char *serial, char *mlb, char *model, char *product,
                           char *uuid, char *model_number, char *mac);

#endif
