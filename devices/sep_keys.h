/* The SEP's system keys and AKS command 0x22 (PERFORM_OPERATION),
   byte-compatible with Stela's stela-soc SEP (system_key.rs,
   reference_key.rs, dictionary.rs over der.rs): the public identity and
   local-signing keys, and the standalone class-13 P-256 reference keys
   created, attested and signed through the keystore's parameter
   dictionary. sep.c drives it from the sks service; the native tests
   drive it directly against Stela's golden bytes. */
#ifndef HENGE_SEP_KEYS_H
#define HENGE_SEP_KEYS_H

#include <stddef.h>
#include <stdint.h>

/* The cached public system keys (Stela's SystemKeys). The identity scalar
   lives in the emulated SEP for the machine's lifetime; both public halves
   derive on first use and are then reused. */
typedef struct SepKeysCache {
    uint8_t identity_scalar[32];
    uint8_t identity_public[65];
    int identity_cached;
    uint8_t local_signing_public[97];
    int local_signing_cached;
} SepKeysCache;

/* Largest result a 0x22 operation returns: the create reply's dictionary
   (173 bytes for the admitted profiles). */
#define SEP_KEYS_RESULT_MAX 256

/* Henge's provisioning policy: Stela's machine roots are provisioned per
   machine at the factory; Henge derives them from the ECID instead, so the
   same ECID always yields the same ring. The machine root is an HMAC over
   the ECID under a Henge domain, and the system key root then follows
   Stela's UID framing (keys.rs) over that machine root. An ECID of zero
   cannot be provisioned. Returns 0, or -1. */
int sep_keys_provision(uint64_t ecid, uint8_t system_key_root[32]);

/* Runs one PERFORM_OPERATION against the machine root. `variant` is the
   IPC message variant (only 0 is admitted), `transport_operation` the
   dispatch word, `dict`/`dictn` the DER SET blob, `seed` the 32 bytes of
   fresh entropy for creation (ignored otherwise), `cache` the public key
   cache, `out`/`outcap`/`outlen` the result buffer.
   Returns 0, or -1 wherever Stela would refuse. */
int sep_keys_operation(uint32_t variant, uint32_t transport_operation,
                       const uint8_t root[32], const uint8_t *dict, size_t dictn,
                       const uint8_t seed[32], SepKeysCache *cache,
                       uint8_t *out, size_t outcap, size_t *outlen);

#endif /* HENGE_SEP_KEYS_H */
