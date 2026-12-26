#include "platform.h"

#include <stdio.h>
#include <string.h>

#include "serial.h"

/* See platform.h. One identity per machine, not five that can disagree: the serial is the one
   devices/serial.c derives (and that the config region hands the firmware), the model, product
   name and chip are the identity the machine reports -- Mac17,13 unless it is changed -- and the
   board serial, UUID, model number and MAC follow from the ECID too.

   Only the shape is Apple's, and the shape is now a Mac Apple actually shipped: a 2021-or-later
   ten-character serial with the board serial and part number that go with the model. An
   unchanged Mac reports Mac17,13, the 2026 14-inch PROLED XDR M5 Pro: the notched machine the
   display identity (the tall menu bar, the Dynamic Island) reads, and the one the macOS 27
   guest's identity work boots with. The desktops it used to pick from (iMac21,1 / Mac13,1 /
   Macmini9,1) and the other MacBooks stay choosable in the identity picker -- hv_platform_model
   finds every profile -- they are just not what the ECID names any more. A guest checks the
   serial's characters and the board serial's check character; nothing here tries to make a
   serial that decodes to its model, and Apple's randomized serials do not either. */

static uint64_t mix(uint64_t x) {
    /* splitmix64's finaliser: neighbouring ECIDs must not give neighbouring identities, and an
       ECID's high bits are often zero. */
    x += 0x9e3779b97f4a7c15ull;
    x = (x ^ (x >> 30)) * 0xbf58476d1ce4e5b9ull;
    x = (x ^ (x >> 27)) * 0x94d049bb133111ebull;
    return x ^ (x >> 31);
}

static const char alphabet[] = "0123456789ABCDEFGHJKLMNPQRSTUVWXYZ"; /* no I, no O */

/* A character's value in that alphabet -- what macserial's FORMAT.md calls base 34. */
static size_t serial_value(char c) {
    for (size_t i = 0; i < sizeof alphabet - 1; i++)
        if (alphabet[i] == c) return i;
    return 0;
}

/* The Macs a Henge Mac can credibly claim to be: models macOS recognises, the desktops the
   ECID used to pick from, each with the product name and chip its System Information shows.
   None of them is picked any more -- an unchanged Mac reports Mac17,13 (see above) -- but
   every profile here stays choosable in the identity picker. A profile is matched by model
   name, so a machine keeps the same Mac across boots; the identifiers fit the firmware's
   thirteen-character model slot, and the product names are Apple's own however long they are
   (see the note above chosen_profiles). */
typedef struct {
    const char *model, *product_name, *soc_name, *board_id;
    int has_screen; /* the machine has its own display: iMac, MacBook Pro; not Mac mini, Mac Studio */
    /* The panel that machine ships with: native pixels, physical millimetres and the
       centre top cut-out (notch / Dynamic Island) in native pixels. All zero on the
       screenless desktops. */
    uint32_t px_w, px_h, mm_w, mm_h, cutout_w, cutout_h;
} MacProfile;

static const MacProfile profiles[] = {
    {"iMac21,1", "iMac", "Apple M1", "J456ap", 1, 4480, 2520, 644, 362, 0, 0},
    {"Mac13,1", "Mac Studio", "Apple M1 Max", "J375cap", 0, 0, 0, 0, 0, 0, 0},
    {"Macmini9,1", "Mac mini", "Apple M1", "J274ap", 0, 0, 0, 0, 0, 0, 0},
    /* Apple Account compatibility's identity model (SoftwareIdentity): the profile its
       macserial serial decodes to. The chip is what the picker shows; the board identifier
       is deliberately not written into the tree for these Macs (vm.c leaves target-type). */
    {"Macmini8,1", "Mac mini (2018)", "Apple M1", "J140Kap", 0, 0, 0, 0, 0, 0, 0},
};

/* A model the user can choose in About This Mac, beyond the three the ECID picks from: the M5
   laptops, the A18 Pro MacBook Neo, the 2026 14-inch PROLED XDR one and the M2-generation
   MacBooks. A laptop claims to have its own display, and its chip is the one the model ships
   with. They are only chosen, never picked from the ECID. The native pixel sizes are Apple's
   (the 14-inch panels are 3024 wide; the PROLED XDR one adds the strip above the active area,
   1986 tall against 1964; the Neo's 13-inch panel is 2408 x 1506 at 219 ppi, with rounded top
   corners and no notch; the M2 Air panels are 2560 x 1664 and 2880 x 1864 at 224 ppi, notched;
   the M2 13-inch MacBook Pro keeps the 2560 x 1600 Touch Bar panel, no notch) and the
   millimetres follow at each panel's density; the cut-outs are the measured camera housings of
   those panels (a 185 x 32 pt notch at the panel's 2x, on the 16-inch measured Mac16,7 -- the
   same panel and housing the 2021-2023 14- and 16-inch M2 machines ship, 370 x 64 panel pixels;
   Mac17,13's 2026 panel has a 59 x 40 pt pill instead; the M2 Air panels are not measured
   anywhere -- the notch survey at crestnotch.app leaves them unverified rather than estimate
   them -- so their cut-out is derived here: that same housing at 224 ppi, 326 x 64, whose
   64 px height is the band those panels grow by over the M1 Air's). The board identifiers
   are the target-types those models ship with (libirecovery's table: Mac17,2 is J704ap, the M5
   Pro 14-inch Mac17,9 is J714sap, the M2 Airs j413ap and j415ap, the 13-inch Pro j493ap, the
   M2 14- and 16-inch Pros j414cap/j414sap and j416cap/j416sap). Mac17,13 is the 2026 14-inch
   PROLED XDR M5 Pro, and its own tree (`DeviceTree.k114sap` in macOS 27.2.1) names the board
   K114sAP -- not the notched 2025 J714sap it carried before, which is a different machine.

   What Apple names these machines, measured, not guessed: the real trees in the macOS 27.2
   restore image (DeviceTree.j413ap &c., fetched with tools/kcfetch.py and decoded with
   tools/dtdec + tools/dtnames.py) carry the full marketing name in /product/product-name and
   macOS shows it verbatim as the About title -- "MacBook Air (M2, 2022)" on Mac14,2,
   "MacBook Air (15-inch, M2, 2023)" on Mac14,15, "MacBook Pro (13-inch, M2, 2022)" on
   Mac14,7, "MacBook Pro (14-inch, 2023)" and "(16-inch, 2023)" on Mac14,9/14,5/14,10/14,6
   (the Pro and Max machines share the name; the chip line differs), "MacBook Neo" on
   Mac17,5, "MacBook Air (13-inch, M5)" and "(15-inch, M5)" on Mac17,3/17,4, with the SoC
   names exactly as used here ("Apple M2", "Apple M2 Pro", "Apple M2 Max", "Apple A18 Pro",
   "Apple M5"). Those names are used whole, however long: a real tree's property is as long
   as the name needs, and host/dt_fixup.c grows the firmware's twenty-four-byte slot in the
   trees it can grow (the ADT iBoot builds), leaving the firmware's own where it cannot (an
   FDT blob, or a bare string with no tree found). Mac17,13's own name was not in that batch,
   so it keeps the descriptive "MacBook Pro 14-inch" rather than an invented one. */
static const MacProfile chosen_profiles[] = {
    {"Mac17,3", "MacBook Air (13-inch, M5)", "Apple M5", "J813ap", 1, 2560, 1664, 256, 166, 190, 60},
    {"Mac17,4", "MacBook Air (15-inch, M5)", "Apple M5", "J815ap", 1, 2880, 1864, 288, 186, 210, 60},
    {"Mac17,5", "MacBook Neo", "Apple A18 Pro", "J700ap", 1, 2408, 1506, 279, 175, 0, 0},
    {"Mac17,13", "MacBook Pro 14-inch", "Apple M5 Pro", "K114sAP", 1, 3024, 1986, 302, 198, 118, 80},
    /* The M2 generation: identifiers, product names and target-types from libirecovery's
       table; panels from Apple's tech specs, the 14- and 16-inch Pros the same ones
       Mac16,7's notch was measured on. The names are Apple's own, as the trees in that
       restore image carry them; the Pro and Max machines of a size share one, and the chip
       line beside it is what tells them apart. */
    {"Mac14,2", "MacBook Air (M2, 2022)", "Apple M2", "J413ap", 1, 2560, 1664, 290, 189, 326, 64},
    {"Mac14,15", "MacBook Air (15-inch, M2, 2023)", "Apple M2", "J415ap", 1, 2880, 1864, 327, 211, 326, 64},
    {"Mac14,7", "MacBook Pro (13-inch, M2, 2022)", "Apple M2", "J493ap", 1, 2560, 1600, 286, 179, 0, 0},
    {"Mac14,9", "MacBook Pro (14-inch, 2023)", "Apple M2 Pro", "J414sap", 1, 3024, 1964, 302, 196, 370, 64},
    {"Mac14,5", "MacBook Pro (14-inch, 2023)", "Apple M2 Max", "J414cap", 1, 3024, 1964, 302, 196, 370, 64},
    {"Mac14,10", "MacBook Pro (16-inch, 2023)", "Apple M2 Pro", "J416sap", 1, 3456, 2234, 345, 223, 370, 64},
    {"Mac14,6", "MacBook Pro (16-inch, 2023)", "Apple M2 Max", "J416cap", 1, 3456, 2234, 345, 223, 370, 64},
};

/* Apple's registered OUIs, the ones its Macs' Ethernet addresses start with. */
static const uint8_t apple_ouis[][3] = {
    {0x00, 0x03, 0x93}, {0x00, 0x1c, 0xb3}, {0x00, 0x23, 0x32},
    {0x00, 0x25, 0x4b}, {0x00, 0x61, 0x71}, {0x00, 0x86, 0x3b},
};

void hv_platform_mac_from_ecid(uint64_t ecid, uint8_t out[6]) {
    uint64_t m = mix(ecid ^ 0x4d41430000000000ull); /* "MAC" */
    const uint8_t *oui = apple_ouis[m % (sizeof apple_ouis / sizeof apple_ouis[0])];
    out[0] = oui[0], out[1] = oui[1], out[2] = oui[2];
    m /= sizeof apple_ouis / sizeof apple_ouis[0];
    out[3] = (uint8_t)m;
    out[4] = (uint8_t)(m >> 8);
    out[5] = (uint8_t)(m >> 16);
}

/* A string into a fixed slot the firmware defines, cut only if it would not fit. */
static void copy_slot(char *dst, size_t n, const char *src) {
    size_t len = strlen(src);
    if (len >= n) len = n - 1;
    memcpy(dst, src, len);
    dst[len] = 0;
}

void hv_platform_from_ecid(HvPlatformId *out, uint64_t ecid, const uint8_t mac[6], const char *serial_override) {
    memset(out, 0, sizeof *out);
    /* Mac17,13, looked up by name so a reordering of the chosen profiles cannot move it.
       The serial, board serial, model number, UUID and ROM below still come from the ECID:
       the machine keeps one identity, its model is just named now instead of picked. */
    const MacProfile *p = &profiles[0];
    for (size_t i = 0; i < sizeof chosen_profiles / sizeof chosen_profiles[0]; i++)
        if (!strcmp(chosen_profiles[i].model, "Mac17,13")) p = &chosen_profiles[i];
    copy_slot(out->model, sizeof out->model, p->model);
    copy_slot(out->product_name, sizeof out->product_name, p->product_name);
    copy_slot(out->soc_name, sizeof out->soc_name, p->soc_name);
    copy_slot(out->board_id, sizeof out->board_id, p->board_id);
    if (serial_override && *serial_override) {
        copy_slot(out->serial, sizeof out->serial, serial_override);
    } else {
        char serial[32]; /* serial.c's signature takes a 32-byte buffer: size it as it asks */
        hv_serial_from_ecid(serial, ecid);
        copy_slot(out->serial, sizeof out->serial, serial);
    }
    /* The board serial: the serial's plant and its own next two characters, then twelve more from
       the same alphabet. Seventeen in all, and it follows the serial, so a serial given by hand
       (--serial) takes its board serial with it. The twelve come from their own mix of the ECID:
       taking them from the stream the serial's digits came from made the board the serial with
       three characters shifted in (C07CSCCD3LQT -> C07CSCSCCD3LQTBGD), which a guest that
       compares the two -- and a person reading the log -- sees as one value written twice. */
    uint64_t m = mix(ecid ^ 0x9e3779b97f4a7c15ull);
    memcpy(out->mlb, out->serial, 5);
    for (int i = 5; i < 16; i++) {
        out->mlb[i] = alphabet[m % (sizeof alphabet - 1)];
        m /= sizeof alphabet - 1;
    }
    /* The seventeenth character is the board serial's check character, as macserial's FORMAT.md
       reverse-engineered it for the 17-character format: each character counts as its alphabet
       value, tripled when its index has the same parity as the length, and the total must be a
       multiple of 34. Sixteen characters are made and the last is solved for; index 16 is even and
       the length is odd, so it weighs one and any value can bring the total to zero. A guest that
       checks the shape -- or a recovery server that validates an MLB -- accepts this one. */
    size_t sum = 0;
    for (int i = 0; i < 16; i++) sum += (size_t)((i & 1) ? 3 : 1) * serial_value(out->mlb[i]);
    out->mlb[16] = alphabet[(34 - sum % 34) % 34];
    out->mlb[17] = 0;
    /* The model number: the part number beside the model identifier. Apple's build-to-order part
       numbers start with Z; the ten characters after it come from their own mix of the ECID, so
       the number is stable for the machine and different between machines. Eleven characters from
       the same alphabet, and nothing here decodes them. */
    uint64_t n = mix(ecid ^ 0x4d4f44454c4e4full); /* "MODELN" */
    out->model_number[0] = 'Z';
    for (int i = 1; i < 11; i++) {
        out->model_number[i] = alphabet[n % (sizeof alphabet - 1)];
        n /= sizeof alphabet - 1;
    }
    out->model_number[11] = 0;
    /* A version 4 UUID's shape (the version and variant nibbles set) over derived bytes: a guest
       that parses it as a UUID -- every one that prints IOPlatformUUID does -- reads something
       well formed, and the same bytes come back on the next boot. */
    uint64_t a = mix(ecid ^ 0x5504000000000000ull), b = mix(a ^ 0x9e3779b97f4a7c15ull);
    for (int i = 0; i < 8; i++) out->uuid[i] = (uint8_t)(a >> (i * 8));
    for (int i = 0; i < 8; i++) out->uuid[8 + i] = (uint8_t)(b >> (i * 8));
    out->uuid[6] = (uint8_t)((out->uuid[6] & 0x0f) | 0x40); /* version 4 */
    out->uuid[8] = (uint8_t)((out->uuid[8] & 0x3f) | 0x80); /* RFC 4122 variant */
    memcpy(out->rom, mac, 6);
}

int hv_platform_model(HvPlatformId *out, const char *model) {
    if (!out || !model || !*model) return 0;
    const MacProfile *all[2] = {profiles, chosen_profiles};
    const size_t counts[2] = {sizeof profiles / sizeof profiles[0], sizeof chosen_profiles / sizeof chosen_profiles[0]};
    for (int set = 0; set < 2; set++) {
        for (size_t i = 0; i < counts[set]; i++) {
            if (strcmp(all[set][i].model, model)) continue;
            copy_slot(out->model, sizeof out->model, all[set][i].model);
            copy_slot(out->product_name, sizeof out->product_name, all[set][i].product_name);
            copy_slot(out->soc_name, sizeof out->soc_name, all[set][i].soc_name);
            copy_slot(out->board_id, sizeof out->board_id, all[set][i].board_id);
            return 1;
        }
    }
    return 0;
}

/* Whether this model identifier is a Mac that has its own display. The display reports itself
   as the built-in one for these (hv_pvg_lite_set_builtin_display); on a Mac mini or Mac Studio
   the screen stays an external one, as a real one has none. */
int hv_platform_model_has_screen(const char *model) {
    if (!model || !*model) return 0;
    /* The identity can also be the device Henge runs on (an iPad or iPhone model identifier,
       SessionView's device choice): its display is that device's own screen, so built-in. */
    if (!strncmp(model, "iPad", 4) || !strncmp(model, "iPhone", 6)) return 1;
    const MacProfile *all[2] = {profiles, chosen_profiles};
    const size_t counts[2] = {sizeof profiles / sizeof profiles[0], sizeof chosen_profiles / sizeof chosen_profiles[0]};
    for (int set = 0; set < 2; set++)
        for (size_t i = 0; i < counts[set]; i++)
            if (!strcmp(all[set][i].model, model)) return all[set][i].has_screen;
    return 0;
}

/* The DisplayID of a model's own panel: the identifier macOS matches the built-in
   panel's description (and the cut-out inside it) by. The mac's own panel supplies it,
   or a real panel of the same size (see the comment above). Every panel Apple's
   DisplayVendorID-610 overrides name carries its own ID, and 14-inch panels take the
   higher of a pair: 0xa06e is the 2026 14-inch PROLED XDR panel; 0xa04e and 0xa04d
   the 14- and 16-inch PROLED XDR panels (Mac14,5/14,9 and Mac14,6/14,10); 0xa052
   and 0xa051 the 13.6- and 15-inch Liquid Retina ones (Mac14,2/Mac17,3 and
   Mac14,15/Mac17,4). A panel with no description there (the Neo, the 13-inch Pro
   and the desktops) answers 0. */
uint32_t hv_platform_model_display_id(const char *model) {
    static const struct { const char *model; uint32_t id; } ids[] = {
        {"Mac17,13", 0xa06e},
        {"Mac17,3", 0xa052},
        {"Mac14,2", 0xa052},
        {"Mac17,4", 0xa051},
        {"Mac14,15", 0xa051},
        {"Mac14,9", 0xa04e},
        {"Mac14,5", 0xa04e},
        {"Mac14,10", 0xa04d},
        {"Mac14,6", 0xa04d},
    };
    if (!model || !*model) return 0;
    for (size_t i = 0; i < sizeof ids / sizeof ids[0]; i++)
        if (!strcmp(ids[i].model, model)) return ids[i].id;
    return 0;
}

uint32_t hv_platform_model_artwork(const char *model) {
    /* The artwork-device-subtype a real tree carries: the panel's native height in pixels
       (see hv_platform_model_display), except the 13.6-inch Airs': their trees (Mac14,2's
       and Mac17,3's) name 1665, a pixel past the active area's 1664, and the 13-inch Pro's
       names 0 (its Touch Bar panel has no artwork identity). The 15-inch Air's tree names
       its 1864 as it is. */
    if (!model) return 0;
    if (!strcmp(model, "Mac17,3") || !strcmp(model, "Mac14,2")) return 1665;
    if (!strcmp(model, "Mac14,7")) return 0;
    uint32_t h = 0;
    hv_platform_model_display(model, NULL, &h, NULL, NULL, NULL, NULL);
    return h;
}

unsigned hv_platform_model_display_keys(const char *model) {
    /* What each model's own /product node carries, from the real trees in the macOS 27.2
       restore image (DeviceTree.j413ap &c., fetched with tools/kcfetch.py and decoded with
       tools/dtdec + tools/dtnames.py; Mac17,13's k114sap from 27.2.1):
       - every MacBook's tree names artwork-device-subtype and artwork-scale-factor = 2
         (the 13-inch Pro's subtype 0, the Neo's 1506);
       - every notched model's names partially-occluded-display = 1 -- the key the tall
         menu bar and the Dynamic Island hang off -- and none of them names the three PROLED
         panel flags or the front camera offset;
       - Mac17,13 alone names has-round-cornered-mac-display, oled-display,
         supports-burnin-mitigation and front-cam-offset-from-center (the 2026 M5 Pro/Max
         Pros Mac17,6/7/8/9 name the front-camera key too, for when their profiles join the
         picker);
       - the desktops have no built-in panel identity written here. */
    static const struct { const char *model; unsigned keys; } table[] = {
        {"Mac17,13", HV_DISPLAY_ARTWORK | HV_DISPLAY_OCCLUDED | HV_DISPLAY_PANEL_FLAGS | HV_DISPLAY_FRONT_CAMERA},
        {"Mac17,3", HV_DISPLAY_ARTWORK | HV_DISPLAY_OCCLUDED},
        {"Mac17,4", HV_DISPLAY_ARTWORK | HV_DISPLAY_OCCLUDED},
        {"Mac17,5", HV_DISPLAY_ARTWORK},
        {"Mac14,2", HV_DISPLAY_ARTWORK | HV_DISPLAY_OCCLUDED},
        {"Mac14,15", HV_DISPLAY_ARTWORK | HV_DISPLAY_OCCLUDED},
        {"Mac14,7", HV_DISPLAY_ARTWORK},
        {"Mac14,9", HV_DISPLAY_ARTWORK | HV_DISPLAY_OCCLUDED},
        {"Mac14,5", HV_DISPLAY_ARTWORK | HV_DISPLAY_OCCLUDED},
        {"Mac14,10", HV_DISPLAY_ARTWORK | HV_DISPLAY_OCCLUDED},
        {"Mac14,6", HV_DISPLAY_ARTWORK | HV_DISPLAY_OCCLUDED},
    };
    if (!model || !*model) return 0;
    for (size_t i = 0; i < sizeof table / sizeof table[0]; i++)
        if (!strcmp(table[i].model, model)) return table[i].keys;
    return 0;
}

void hv_platform_model_display(const char *model, uint32_t *px_w, uint32_t *px_h,
                               uint32_t *mm_w, uint32_t *mm_h,
                               uint32_t *cutout_w, uint32_t *cutout_h) {
    if (px_w) *px_w = 0;
    if (px_h) *px_h = 0;
    if (mm_w) *mm_w = 0;
    if (mm_h) *mm_h = 0;
    if (cutout_w) *cutout_w = 0;
    if (cutout_h) *cutout_h = 0;
    if (!model || !*model) return;
    const MacProfile *all[2] = {profiles, chosen_profiles};
    const size_t counts[2] = {sizeof profiles / sizeof profiles[0], sizeof chosen_profiles / sizeof chosen_profiles[0]};
    for (int set = 0; set < 2; set++)
        for (size_t i = 0; i < counts[set]; i++) {
            if (strcmp(all[set][i].model, model)) continue;
            if (px_w) *px_w = all[set][i].px_w;
            if (px_h) *px_h = all[set][i].px_h;
            if (mm_w) *mm_w = all[set][i].mm_w;
            if (mm_h) *mm_h = all[set][i].mm_h;
            if (cutout_w) *cutout_w = all[set][i].cutout_w;
            if (cutout_h) *cutout_h = all[set][i].cutout_h;
            return;
        }
}

void hv_platform_uuid_text(const uint8_t uuid[16], char out[37]) {
    static const char hex[] = "0123456789ABCDEF";
    int o = 0;
    for (int i = 0; i < 16; i++) {
        if (i == 4 || i == 6 || i == 8 || i == 10) out[o++] = '-';
        out[o++] = hex[uuid[i] >> 4];
        out[o++] = hex[uuid[i] & 15];
    }
    out[o] = 0;
}

void hv_platform_generated(uint64_t ecid, char *serial, char *mlb, char *model, char *product,
                           char *uuid, char *model_number, char *mac) {
    uint8_t addr[6];
    hv_platform_mac_from_ecid(ecid, addr);
    HvPlatformId id;
    hv_platform_from_ecid(&id, ecid, addr, NULL);
    char text[37];
    hv_platform_uuid_text(id.uuid, text);
    if (serial) snprintf(serial, 13, "%s", id.serial);
    if (mlb) snprintf(mlb, 18, "%s", id.mlb);
    if (model) snprintf(model, 16, "%s", id.model);
    if (product) snprintf(product, 40, "%s", id.product_name);
    if (uuid) snprintf(uuid, 37, "%s", text);
    if (model_number) snprintf(model_number, 12, "%s", id.model_number);
    if (mac) snprintf(mac, 18, "%02x:%02x:%02x:%02x:%02x:%02x", addr[0], addr[1], addr[2], addr[3], addr[4], addr[5]);
}
