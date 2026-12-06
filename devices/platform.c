#include "platform.h"

#include <stdio.h>
#include <string.h>

#include "serial.h"

/* See platform.h. One identity per machine, not five that can disagree: the serial is the one
   devices/serial.c already derives (and that the config region hands the firmware), the board
   serial and the model number are made from the same ECID, and the UUID and ROM are that ECID and
   the NIC address in the forms macOS asks for.

   Only the shape is Apple's. A guest checks that the serial is twelve characters from the serial
   alphabet and that the board serial is seventeen; it does not decode them, and nothing here tries
   to. What matters is that every value is stable for a machine (so a Mac keeps its identity across
   boots, which iCloud, Find My and a licence server all notice) and different between machines. */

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

void hv_platform_from_ecid(HvPlatformId *out, uint64_t ecid, const uint8_t mac[6], const char *serial_override) {
    if (serial_override && *serial_override) {
        snprintf(out->serial, sizeof out->serial, "%s", serial_override);
        out->serial[12] = 0;
    } else {
        char serial[32]; /* serial.c's signature takes a 32-byte buffer: size it as it asks */
        hv_serial_from_ecid(serial, ecid);
        memcpy(out->serial, serial, 12);
        out->serial[12] = 0;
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
       the same alphabet, and nothing here decodes it. */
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
