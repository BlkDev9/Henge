#include "serial.h"

#include <string.h>

/* There is no SMBIOS on an arm64 Mac, so the serial comes from the firmware: the boot ROM fills
   it into the device tree from the vmapple config region, whose field QEMU leaves as "1234". That
   makes every Henge Mac report the same serial, which is not an identity at all. The ECID already
   is one - the disk was installed under it - so derive the serial from it instead of inventing a
   second identity that could disagree with it.

   Since 2021 Apple's serials are ten characters: three for the plant, then seven. The alphabet
   drops I and O so they cannot be misread as 1 and 0. Seven base-34 digits do not hold a 62-bit
   ECID (34^7 is about 2^35), so the ECID is mixed first and the digits are taken from the mixed
   value: the point is a stable, well-spread string, not a decodable one. */
void hv_serial_from_ecid(char out[32], uint64_t ecid) {
    static const char alphabet[] = "0123456789ABCDEFGHJKLMNPQRSTUVWXYZ"; /* no I, no O */
    static const char *const plants[] = {"C02", "C07", "F5K", "FK1", "H0Y", "W80"};
    uint64_t x = ecid + 0x9e3779b97f4a7c15ull; /* an ECID of 0 is a machine too */
    /* splitmix64's finaliser: neighbouring ECIDs must not give neighbouring serials (counting
       from the ECID would), and the high bits of an ECID are often zero. */
    x = (x ^ (x >> 30)) * 0xbf58476d1ce4e5b9ull;
    x = (x ^ (x >> 27)) * 0x94d049bb133111ebull;
    x ^= x >> 31;
    memcpy(out, plants[(x >> 58) % (sizeof plants / sizeof plants[0])], 3);
    for (int i = 3; i < 10; i++) {
        out[i] = alphabet[x % (sizeof alphabet - 1)];
        x /= sizeof alphabet - 1;
    }
    out[10] = 0;
}

/* The classic board serial's check character, as macserial's FORMAT.md gives it: each of the
   seventeen characters weighs its alphabet value by 1 or 3 alternating, and the sum must come out
   divisible by 34. This is what says a SoftwareIdentity board serial is whole. */
int hv_legacy_mlb_valid(const char *mlb) {
    static const char alphabet[] = "0123456789ABCDEFGHJKLMNPQRSTUVWXYZ"; /* no I, no O */
    if (!mlb || !mlb[0]) return 0;
    if (strlen(mlb) != 17) return 0;
    unsigned sum = 0;
    for (unsigned i = 0; i < 17; i++) {
        const char *p = strchr(alphabet, mlb[i]);
        if (!p || !mlb[i]) return 0;
        sum += (unsigned)(p - alphabet) * (i & 1 ? 3 : 1);
    }
    return sum % 34 == 0;
}
