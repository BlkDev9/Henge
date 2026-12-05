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

static void test_shape(void) {
    HvPlatformId id;
    hv_platform_from_ecid(&id, 0x1234, mac, NULL);
    CHECK(strlen(id.serial) == 12);
    CHECK(strlen(id.mlb) == 17);
    CHECK(apple_chars(id.serial, 12));
    CHECK(apple_chars(id.mlb, 17));
    /* The board serial follows the serial, as OpenCore's does: same plant, same next two. */
    CHECK(memcmp(id.mlb, id.serial, 5) == 0);
    /* But it is not the serial again: its last twelve characters used to come from the same
       stream the serial's digits came from, which made the board the serial shifted by three
       (C07CSCCD3LQT -> C07CSCSCCD3LQTBGD). */
    CHECK(memcmp(id.mlb + 5, id.serial + 3, 9) != 0);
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
    CHECK(memcmp(a.uuid, c.uuid, 16) != 0);
    CHECK(!memcmp(a.rom, c.rom, 6)); /* the NIC is the machine's, not the ECID's */
    hv_platform_from_ecid(&b, 0, mac, NULL);
    CHECK(strlen(b.serial) == 12 && strlen(b.mlb) == 17);
    CHECK(apple_chars(b.serial, 12) && apple_chars(b.mlb, 17));
}

static void test_spread(void) {
    /* A thousand consecutive ECIDs: no two share an identity, and none is malformed. */
    static HvPlatformId seen[1000];
    for (int i = 0; i < 1000; i++) hv_platform_from_ecid(&seen[i], (uint64_t)i << 40 | 0xabc, mac, NULL);
    for (int i = 0; i < 1000; i++) {
        CHECK(strlen(seen[i].serial) == 12 && strlen(seen[i].mlb) == 17);
        CHECK(apple_chars(seen[i].serial, 12) && apple_chars(seen[i].mlb, 17));
        for (int j = i + 1; j < 1000; j++)
            if (!strcmp(seen[i].serial, seen[j].serial) || !memcmp(seen[i].uuid, seen[j].uuid, 16)) {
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
    hv_platform_from_ecid(&b, 0x1234, mac, "");
    CHECK(strcmp(b.serial, a.serial) != 0);    /* empty means derived, not an empty serial */
    hv_platform_from_ecid(&b, 0x1234, mac, NULL);
    CHECK(strlen(b.serial) == 12);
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
    test_uuid_text();
    if (failures) fprintf(stderr, "test_platform: %d failure%s\n", failures, failures == 1 ? "" : "s");
    else printf("test_platform: all pass\n");
    return failures ? 1 : 0;
}
