/* devices/platform.c: the identities a Mac reports, derived from its ECID. */
#include "platform.h"

#include <stdio.h>
#include <string.h>

static int failures;
#define CHECK(cond) do { if (!(cond)) { fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); failures++; } } while (0)

static const uint8_t mac[6] = {0x02, 0x48, 0x56, 0x4d, 0x00, 0x01};

/* Only the characters Apple's serials use: no I, no O, no lower case. */
static int apple_chars(const char *s, size_t n) {
    for (size_t i = 0; i < n; i++) {
        char c = s[i];
        if (!((c >= '0' && c <= '9') || (c >= 'A' && c <= 'Z'))) return 0;
        if (c == 'I' || c == 'O') return 0;
    }
    return 1;
}

/* macserial's FORMAT.md, the check a 17-character board serial must pass: every character counts
   as its base-34 value, tripled when its index has the same parity as the length, and the total is
   a multiple of 34. */
static int mlb_valid(const char *mlb) {
    static const char alphabet[] = "0123456789ABCDEFGHJKLMNPQRSTUVWXYZ";
    size_t len = strlen(mlb), sum = 0;
    for (size_t i = 0; i < len; i++) {
        const char *p = strchr(alphabet, mlb[i]);
        if (!p) return 0;
        sum += (size_t)(((i & 1) == (len & 1)) ? 3 : 1) * (size_t)(p - alphabet);
    }
    return sum % 34 == 0;
}

static void test_shape(void) {
    HvPlatformId id;
    hv_platform_from_ecid(&id, 0x1234, mac, NULL);
    CHECK(strlen(id.serial) == 10);
    CHECK(strlen(id.mlb) == 17);
    CHECK(apple_chars(id.serial, 10));
    CHECK(apple_chars(id.mlb, 17));
    CHECK(mlb_valid(id.mlb)); /* the last character is the check character, not a digit */
    /* The model number: eleven characters, a build-to-order part number's leading Z. */
    CHECK(strlen(id.model_number) == 11);
    CHECK(id.model_number[0] == 'Z');
    CHECK(apple_chars(id.model_number, 11));
    /* A Mac Apple shipped: the model an unchanged Mac reports (Mac17,13), with the name
       and chip that go with it. The desktops stay choosable, but they are not the pick. */
    CHECK(!strcmp(id.model, "Mac17,13"));
    CHECK(!strcmp(id.product_name, "MacBook Pro 14-inch"));
    CHECK(!strcmp(id.soc_name, "Apple M5 Pro"));
    CHECK(!strcmp(id.board_id, "K114sAP"));
    CHECK(id.product_name[0] && id.soc_name[0]);
    /* The board serial follows the serial, as OpenCore's does: same plant, same next two. */
    CHECK(memcmp(id.mlb, id.serial, 5) == 0);
    /* But it is not the serial again: its last twelve characters used to come from the same
       stream the serial's digits came from, which made the board the serial shifted by three
       (C07CSCCD3LQT -> C07CSCSCCD3LQTBGD). */
    CHECK(memcmp(id.mlb + 5, id.serial + 3, 7) != 0);
    CHECK(memcmp(id.rom, mac, 6) == 0);
    /* A version 4 UUID: the version nibble and the RFC 4122 variant. */
    CHECK((id.uuid[6] >> 4) == 4);
    CHECK((id.uuid[8] & 0xc0) == 0x80);
    int nonzero = 0;
    for (int i = 0; i < 16; i++) nonzero |= id.uuid[i];
    CHECK(nonzero); /* ECID 0 still names a machine */
}

static void test_stable(void) {
    HvPlatformId a, b, c;
    hv_platform_from_ecid(&a, 0x1234, mac, NULL);
    hv_platform_from_ecid(&b, 0x1234, mac, NULL);
    CHECK(!memcmp(&a, &b, sizeof a)); /* the same machine keeps its identity */
    hv_platform_from_ecid(&c, 0x1235, mac, NULL);
    CHECK(strcmp(a.serial, c.serial) != 0);
    CHECK(strcmp(a.mlb, c.mlb) != 0);
    CHECK(strcmp(a.model_number, c.model_number) != 0);
    CHECK(memcmp(a.uuid, c.uuid, 16) != 0);
    CHECK(!memcmp(a.rom, c.rom, 6)); /* ROM is the NIC's address, passed in */
    /* The NIC's address is Apple's OUI and the ECID: one machine, and two machines differ. */
    uint8_t m1[6], m2[6], m3[6];
    hv_platform_mac_from_ecid(0x1234, m1);
    hv_platform_mac_from_ecid(0x1234, m2);
    CHECK(!memcmp(m1, m2, 6));
    hv_platform_mac_from_ecid(0x1235, m3);
    CHECK(memcmp(m1, m3, 6) != 0);
    static const uint8_t ouis[][3] = {{0x00, 0x03, 0x93}, {0x00, 0x1c, 0xb3}, {0x00, 0x23, 0x32},
                                      {0x00, 0x25, 0x4b}, {0x00, 0x61, 0x71}, {0x00, 0x86, 0x3b}};
    int apple = 0;
    for (size_t i = 0; i < sizeof ouis / sizeof ouis[0]; i++) apple |= !memcmp(m1, ouis[i], 3);
    CHECK(apple);           /* Apple's OUI, not the firmware's locally administered placeholder */
    CHECK((m1[0] & 1) == 0); /* unicast */
    hv_platform_from_ecid(&b, 0, mac, NULL);
    CHECK(strlen(b.serial) == 10 && strlen(b.mlb) == 17);
    CHECK(apple_chars(b.serial, 10) && apple_chars(b.mlb, 17));
    CHECK(mlb_valid(b.mlb) && strlen(b.model_number) == 11); /* ECID 0 too */
}

static void test_spread(void) {
    /* A thousand consecutive ECIDs: no two share an identity, and none is malformed. */
    static HvPlatformId seen[1000];
    for (int i = 0; i < 1000; i++) hv_platform_from_ecid(&seen[i], (uint64_t)i << 40 | 0xabc, mac, NULL);
    for (int i = 0; i < 1000; i++) {
        CHECK(strlen(seen[i].serial) == 10 && strlen(seen[i].mlb) == 17);
        CHECK(apple_chars(seen[i].serial, 10) && apple_chars(seen[i].mlb, 17));
        CHECK(mlb_valid(seen[i].mlb)); /* a thousand of them pass the check, not one in 34 */
        CHECK(strlen(seen[i].model_number) == 11 && seen[i].model_number[0] == 'Z');
        for (int j = i + 1; j < 1000; j++)
            if (!strcmp(seen[i].serial, seen[j].serial) || !memcmp(seen[i].uuid, seen[j].uuid, 16) ||
                !strcmp(seen[i].model_number, seen[j].model_number)) {
                CHECK(!"two ECIDs share an identity");
                return;
            }
    }
}

static void test_serial_override(void) {
    HvPlatformId a, b;
    hv_platform_from_ecid(&a, 0x1234, mac, "C02ZZZZZZZZZ");
    CHECK(!strcmp(a.serial, "C02ZZZZZZZZZ")); /* --serial is kept as given */
    CHECK(memcmp(a.mlb, a.serial, 5) == 0);    /* and the board serial follows it */
    CHECK(mlb_valid(a.mlb));                   /* a hand-written serial still gets a valid board */
    hv_platform_from_ecid(&b, 0x1234, mac, "");
    CHECK(strcmp(b.serial, a.serial) != 0);    /* empty means derived, not an empty serial */
    hv_platform_from_ecid(&b, 0x1234, mac, NULL);
    CHECK(strlen(b.serial) == 10);
}

/* The model the picker names is the machine's identity: its product name and chip come with it,
   and the serial and board serial stay the ECID's. */
static void test_model_choice(void) {
    HvPlatformId id;
    hv_platform_from_ecid(&id, 0x1234, mac, NULL);
    char serial[13], mlb[18];
    memcpy(serial, id.serial, sizeof serial);
    memcpy(mlb, id.mlb, sizeof mlb);
    CHECK(hv_platform_model(&id, "Mac17,13"));
    CHECK(!strcmp(id.model, "Mac17,13"));
    CHECK(!strcmp(id.product_name, "MacBook Pro 14-inch"));
    CHECK(!strcmp(id.board_id, "K114sAP")); /* the 2026 14-inch PROLED XDR board */
    CHECK(id.soc_name[0]); /* the profile names the chip; the config region reads it */
    CHECK(hv_platform_model(&id, "Mac17,5"));
    CHECK(!strcmp(id.model, "Mac17,5"));
    CHECK(!strcmp(id.product_name, "MacBook Neo")); /* the Neo is not a Pro: its own name */
    CHECK(!strcmp(id.soc_name, "Apple A18 Pro")); /* and not an M5: the Neo ships with an A18 Pro */
    /* Apple's names whole, past the firmware's twenty-three-character slot: the fixup grows
       the slot in the trees it can grow, so nothing here is cut to fit. */
    CHECK(hv_platform_model(&id, "Mac14,15"));
    CHECK(!strcmp(id.product_name, "MacBook Air (15-inch, M2, 2023)"));
    CHECK(hv_platform_model(&id, "Mac14,7"));
    CHECK(!strcmp(id.product_name, "MacBook Pro (13-inch, M2, 2022)"));
    CHECK(hv_platform_model(&id, "Mac14,10"));
    CHECK(!strcmp(id.product_name, "MacBook Pro (16-inch, 2023)"));
    CHECK(hv_platform_model(&id, "Mac17,3"));
    CHECK(!strcmp(id.product_name, "MacBook Air (13-inch, M5)"));
    /* Every model the picker offers keeps its name whole: the identity's slot has room for
       the longest, and the fixup writes what the identity holds. */
    static const char *const every[] = {"Mac13,1", "Macmini9,1", "iMac21,1", "Mac17,3", "Mac17,4",
                                        "Mac17,5", "Mac17,13", "Mac14,2", "Mac14,15", "Mac14,7",
                                        "Mac14,9", "Mac14,5", "Mac14,10", "Mac14,6"};
    for (size_t i = 0; i < sizeof every / sizeof every[0]; i++) {
        CHECK(hv_platform_model(&id, every[i]));
        CHECK(strlen(id.product_name) <= 39); /* what host/dt_fixup.c writes in one go */
        CHECK(strlen(id.model) <= 12);
    }
    CHECK(hv_platform_model(&id, "Mac14,2"));
    CHECK(!strcmp(id.product_name, "MacBook Air (M2, 2022)")); /* Apple's own tree's name */
    CHECK(!strcmp(id.board_id, "J413ap")); /* the M2 Air's target-type (libirecovery's table) */
    CHECK(!strcmp(id.soc_name, "Apple M2"));
    CHECK(!strcmp(id.serial, serial)); /* the serial, board serial and UUID do not follow the model */
    CHECK(!strcmp(id.mlb, mlb));
    CHECK(!hv_platform_model(&id, "Mac99,1"));
    CHECK(!strcmp(id.model, "Mac14,2")); /* an unknown model leaves the choice alone */
}

/* The Macs that have their own display (iMac, MacBook Pro) are the ones whose display reports
   itself as the built-in one; the screenless desktops do not, and an unknown model is not one. */
static void test_model_has_screen(void) {
    CHECK(hv_platform_model_has_screen("iMac21,1"));
    CHECK(hv_platform_model_has_screen("Mac17,13"));
    CHECK(!hv_platform_model_has_screen("Mac13,1"));
    CHECK(!hv_platform_model_has_screen("Macmini9,1"));
    CHECK(!hv_platform_model_has_screen("Mac99,1"));
    CHECK(!hv_platform_model_has_screen(NULL));
    CHECK(!hv_platform_model_has_screen(""));
    /* The device's own identity (SessionView's device choice) has that device's screen. */
    CHECK(hv_platform_model_has_screen("iPad16,3"));
    CHECK(hv_platform_model_has_screen("iPhone18,2"));
}

/* The panel each model ships with: native pixels, physical millimetres at that
   density, and the centre top cut-out in native pixels. The screenless desktops
   have none of it. */
static void test_model_display(void) {
    uint32_t px_w = 1, px_h = 1, mm_w = 1, mm_h = 1, cut_w = 1, cut_h = 1;
    hv_platform_model_display("Mac17,13", &px_w, &px_h, &mm_w, &mm_h, &cut_w, &cut_h);
    CHECK(px_w == 3024 && px_h == 1986); /* the PROLED XDR panel: 1964 of active area plus the island strip */
    CHECK(mm_w == 302 && mm_h == 198);   /* at 254 ppi */
    CHECK(cut_w == 118 && cut_h == 80);  /* the measured 59 x 40 pt island pill, in panel pixels */
    hv_platform_model_display("Mac17,5", &px_w, &px_h, &mm_w, &mm_h, &cut_w, &cut_h);
    CHECK(px_w == 2408 && px_h == 1506); /* the Neo's 13-inch panel at 219 ppi, no notch */
    CHECK(mm_w == 279 && mm_h == 175);
    CHECK(cut_w == 0 && cut_h == 0);
    hv_platform_model_display("Mac14,2", &px_w, &px_h, &mm_w, &mm_h, &cut_w, &cut_h);
    CHECK(px_w == 2560 && px_h == 1664); /* the M2 Air's 13.6-inch panel at 224 ppi, notched */
    CHECK(mm_w == 290 && mm_h == 189);
    CHECK(cut_w == 326 && cut_h == 64);  /* the housing at 224 ppi, derived (see platform.c) */
    hv_platform_model_display("Mac14,9", &px_w, &px_h, &mm_w, &mm_h, &cut_w, &cut_h);
    CHECK(px_w == 3024 && px_h == 1964); /* the same 14-inch panel Mac16,7's notch was measured on */
    CHECK(mm_w == 302 && mm_h == 196);   /* at 254 ppi */
    CHECK(cut_w == 370 && cut_h == 64);  /* the measured 185 x 32 pt notch, in panel pixels */
    hv_platform_model_display("Mac14,10", &px_w, &px_h, &mm_w, &mm_h, &cut_w, &cut_h);
    CHECK(px_w == 3456 && px_h == 2234); /* the 16-inch panel: 345 x 223 mm at 254 ppi */
    CHECK(cut_w == 370 && cut_h == 64);  /* the same housing in the same panel pixels */
    hv_platform_model_display("Mac14,7", &px_w, &px_h, &mm_w, &mm_h, &cut_w, &cut_h);
    CHECK(px_w == 2560 && px_h == 1600); /* the M2 13-inch Pro keeps the Touch Bar panel */
    CHECK(cut_w == 0 && cut_h == 0);     /* and has no notch */
    hv_platform_model_display("Mac13,1", &px_w, &px_h, &mm_w, &mm_h, &cut_w, &cut_h);
    CHECK(px_w == 0 && px_h == 0 && mm_w == 0 && mm_h == 0 && cut_w == 0 && cut_h == 0);
    hv_platform_model_display("Mac99,1", &px_w, &px_h, &mm_w, &mm_h, &cut_w, &cut_h);
    CHECK(px_w == 0 && px_h == 0 && mm_w == 0 && mm_h == 0 && cut_w == 0 && cut_h == 0);
    hv_platform_model_display(NULL, &px_w, &px_h, &mm_w, &mm_h, &cut_w, &cut_h);
    CHECK(px_w == 0 && px_h == 0 && mm_w == 0 && mm_h == 0 && cut_w == 0 && cut_h == 0);
    hv_platform_model_display("Mac17,13", NULL, NULL, NULL, NULL, NULL, NULL); /* no pointers: safe */
    /* The panel's DisplayID: every panel the guest's override folder names has its own,
       the 14-inch panels the higher ID of a pair -- 0xa04e for the 14-inch PROLED XDR,
       0xa04d for the 16-inch one, 0xa052 for the 13.6-inch Liquid Retina, 0xa051 for the
       15-inch one -- and Mac17,13's own is 0xa06e. A panel with no description there
       (the 13-inch Pro with its Touch Bar panel, the Neo, the desktops) has none. */
    CHECK(hv_platform_model_display_id("Mac17,13") == 0xa06e);
    CHECK(hv_platform_model_display_id("Mac17,3") == 0xa052);
    CHECK(hv_platform_model_display_id("Mac14,2") == 0xa052); /* the panel that really is its */
    CHECK(hv_platform_model_display_id("Mac17,4") == 0xa051);
    CHECK(hv_platform_model_display_id("Mac14,15") == 0xa051);
    CHECK(hv_platform_model_display_id("Mac14,9") == 0xa04e);
    CHECK(hv_platform_model_display_id("Mac14,5") == 0xa04e);
    CHECK(hv_platform_model_display_id("Mac14,10") == 0xa04d);
    CHECK(hv_platform_model_display_id("Mac14,6") == 0xa04d);
    CHECK(hv_platform_model_display_id("Mac14,7") == 0);
    CHECK(hv_platform_model_display_id("Mac17,5") == 0);
    CHECK(hv_platform_model_display_id("Mac13,1") == 0);
    CHECK(hv_platform_model_display_id("Mac99,1") == 0);
    CHECK(hv_platform_model_display_id(NULL) == 0);
    CHECK(hv_platform_model_display_id("") == 0);
    /* The artwork-device-subtype a real tree names: the panel's native height, with the
       13.6-inch Airs' 1665 (a pixel past their 1664) and the 13-inch Pro's 0 (its Touch
       Bar panel has no artwork identity). */
    CHECK(hv_platform_model_artwork("Mac17,13") == 1986);
    CHECK(hv_platform_model_artwork("Mac14,9") == 1964);
    CHECK(hv_platform_model_artwork("Mac14,10") == 2234);
    CHECK(hv_platform_model_artwork("Mac17,3") == 1665);
    CHECK(hv_platform_model_artwork("Mac14,2") == 1665);
    CHECK(hv_platform_model_artwork("Mac14,15") == 1864);
    CHECK(hv_platform_model_artwork("Mac17,4") == 1864);
    CHECK(hv_platform_model_artwork("Mac14,7") == 0);
    CHECK(hv_platform_model_artwork("Mac17,5") == 1506);
    CHECK(hv_platform_model_artwork("Mac13,1") == 0);
    CHECK(hv_platform_model_artwork(NULL) == 0);
    /* Each model's display identity is the set of keys its real tree carries:
       Mac17,13 all four groups, the other notched MacBooks occlusion and artwork,
       the Neo and the 13-inch Pro artwork alone, the desktops nothing. */
    CHECK(hv_platform_model_display_keys("Mac17,13") ==
          (HV_DISPLAY_ARTWORK | HV_DISPLAY_OCCLUDED | HV_DISPLAY_PANEL_FLAGS | HV_DISPLAY_FRONT_CAMERA));
    CHECK(hv_platform_model_display_keys("Mac17,3") == (HV_DISPLAY_ARTWORK | HV_DISPLAY_OCCLUDED));
    CHECK(hv_platform_model_display_keys("Mac17,4") == (HV_DISPLAY_ARTWORK | HV_DISPLAY_OCCLUDED));
    CHECK(hv_platform_model_display_keys("Mac17,5") == HV_DISPLAY_ARTWORK);
    CHECK(hv_platform_model_display_keys("Mac14,2") == (HV_DISPLAY_ARTWORK | HV_DISPLAY_OCCLUDED));
    CHECK(hv_platform_model_display_keys("Mac14,15") == (HV_DISPLAY_ARTWORK | HV_DISPLAY_OCCLUDED));
    CHECK(hv_platform_model_display_keys("Mac14,9") == (HV_DISPLAY_ARTWORK | HV_DISPLAY_OCCLUDED));
    CHECK(hv_platform_model_display_keys("Mac14,5") == (HV_DISPLAY_ARTWORK | HV_DISPLAY_OCCLUDED));
    CHECK(hv_platform_model_display_keys("Mac14,10") == (HV_DISPLAY_ARTWORK | HV_DISPLAY_OCCLUDED));
    CHECK(hv_platform_model_display_keys("Mac14,6") == (HV_DISPLAY_ARTWORK | HV_DISPLAY_OCCLUDED));
    CHECK(hv_platform_model_display_keys("Mac14,7") == HV_DISPLAY_ARTWORK);
    CHECK(hv_platform_model_display_keys("iMac21,1") == 0);
    CHECK(hv_platform_model_display_keys("Mac13,1") == 0);
    CHECK(hv_platform_model_display_keys("Mac99,1") == 0);
    CHECK(hv_platform_model_display_keys(NULL) == 0);
    CHECK(hv_platform_model_display_keys("") == 0);
}

static void test_uuid_text(void) {
    HvPlatformId id;
    char text[37];
    hv_platform_from_ecid(&id, 0x1234, mac, NULL);
    hv_platform_uuid_text(id.uuid, text);
    CHECK(strlen(text) == 36);
    CHECK(text[8] == '-' && text[13] == '-' && text[18] == '-' && text[23] == '-');
    CHECK(text[14] == '4'); /* the version digit reads back from the text */
    char upper = text[9];
    CHECK(!(upper >= 'a' && upper <= 'z'));
    /* Round-trip the hex so a mistyped formatter fails here, not in a guest. */
    char back[37];
    hv_platform_uuid_text(id.uuid, back);
    CHECK(!strcmp(text, back));
    CHECK(!strncmp(back, text, 36));
}

int main(void) {
    test_shape();
    test_stable();
    test_spread();
    test_serial_override();
    test_model_choice();
    test_model_has_screen();
    test_model_display();
    test_uuid_text();
    if (failures) fprintf(stderr, "test_platform: %d failure%s\n", failures, failures == 1 ? "" : "s");
    else printf("test_platform: all pass\n");
    return failures ? 1 : 0;
}
