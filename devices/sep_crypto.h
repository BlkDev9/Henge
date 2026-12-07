/* The SEP's own crypto, byte-compatible with Stela's stela-soc SEP: SHA-256/384,
   HMAC, the UID/GID derivation, the system key ring (reference, identity,
   local-signing scalars), P-256/P-384 public points, RFC 6979 ECDSA and the
   AppleKeyStore DER conventions. Self-contained on purpose: sep.c links it
   without pulling in the rest of the engine. */
#ifndef HENGE_SEP_CRYPTO_H
#define HENGE_SEP_CRYPTO_H

#include <stddef.h>
#include <stdint.h>

/* Hashes and HMAC (the block sizes are SHA's: 64 and 128 bytes). */
void sep_sha256(const uint8_t *data, size_t len, uint8_t out[32]);
void sep_sha384(const uint8_t *data, size_t len, uint8_t out[48]);
void sep_hmac_sha256(const uint8_t *key, size_t keylen, const uint8_t *data, size_t len, uint8_t out[32]);
void sep_hmac_sha384(const uint8_t *key, size_t keylen, const uint8_t *data, size_t len, uint8_t out[48]);

/* Stela's UID/GID framing (keys.rs): HMAC(root, domain || ecid_be64 ||
   be32(context length) || context). context must stay under 1024 bytes.
   Domains carry a trailing NUL like the Rust source's byte literals, so
   strlen() would truncate them: pass domlen = sizeof(literal) - 1. */
#define SEP_DOMAIN_UID "Stela SEP UID v1\0"
#define SEP_DOMAIN_GID "Stela SEP GID v1\0"
int sep_uid_derive(const uint8_t root[32], const char *domain, size_t domlen,
                   uint64_t ecid, const uint8_t *context, size_t ctxlen, uint8_t out[32]);

/* The system key ring, derived from the system key root (store.rs).
   Reference scalars follow reference_key.rs: HMAC-SHA256 over
   domain || be32(13) || be32(kind) || be32(options) || seed || be32(counter),
   normalised so the public point's y is in the lower half (scalar = n - d).
   Identity and local signing follow system_key.rs. All return 0, or -1 if no
   candidate in 256 tries lands in [1, n-1]. */
#define SEP_REF_CLASS 13u
#define SEP_REF_MAX_TRIES 256
int sep_ref_scalar(const uint8_t root[32], uint32_t kind, uint32_t options, const uint8_t seed[32], uint8_t scalar[32]);
int sep_identity_scalar(const uint8_t root[32], uint8_t scalar[32]);
int sep_local_scalar(const uint8_t root[32], uint8_t scalar[48]);

/* Uncompressed public points: 0x04 || X || Y, 65 bytes (P-256) and 97 (P-384). */
int sep_p256_public(const uint8_t scalar[32], uint8_t out[65]);
int sep_p384_public(const uint8_t scalar[48], uint8_t out[97]);

/* RFC 6979 ECDSA over a 32-byte digest, signed DIRECTLY (no second hash),
   minimal DER INTEGERs inside a SEQUENCE. Apple's encoder only ever emits the
   one-byte length form, so the result must stay under 256 bytes. */
#define SEP_DER_MAX 72
int sep_ecdsa_sign_p256(const uint8_t scalar[32], const uint8_t digest[32], uint8_t out[SEP_DER_MAX], size_t *outlen);

/* AppleKeyStore DER conventions (dictionary.rs / der.rs). */
int sep_der_tlv(uint8_t tag, const uint8_t *bytes, size_t len, uint8_t *out, size_t *outlen);
int sep_der_int(const uint8_t *v, size_t len, uint8_t *out, size_t *outlen);

#endif /* HENGE_SEP_CRYPTO_H */