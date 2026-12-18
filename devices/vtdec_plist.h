#ifndef HENGEVM_VTDEC_PLIST_H
#define HENGEVM_VTDEC_PLIST_H

#include <stdint.h>

/* A binary property list (bplist00), the form CoreMedia reads and writes the vtpv protocol's
   `=pls` parameters in (devices/vtdec.h). The layout is Apple's, as reims-vgpu's plist.rs lays it
   out: objects numbered in the order a walk from the top value meets them, a container before
   what it holds, an integer in the fewest bytes that read back the same, a string all of whose
   characters are ASCII as ASCII and any other as UTF-16. tests/test_vtdec.c checks the bytes
   against a list the reference writer lays out. */

typedef enum HvPKind { HV_P_BOOL, HV_P_INT, HV_P_STR, HV_P_ARR, HV_P_DICT } HvPKind;

typedef struct HvPVal HvPVal;
typedef struct { const char *k; const HvPVal *v; } HvPEntry;

struct HvPVal {
    HvPKind kind;
    int b;                 /* HV_P_BOOL */
    int64_t i;             /* HV_P_INT */
    const char *s;         /* HV_P_STR */
    uint32_t s_len;
    const HvPVal **items;  /* HV_P_ARR */
    const char **keys;     /* HV_P_DICT, the entries' keys, then vals their values */
    const HvPVal **vals;
    uint32_t n;
};

/* A value tree. hv_p_arr and hv_p_dict copy the arrays they are given (the values are not), so
   the caller's arrays go out of scope at once; hv_p_free takes a whole tree back. */
HvPVal *hv_p_bool(int b);
HvPVal *hv_p_int(int64_t i);
HvPVal *hv_p_str(const char *s);
HvPVal *hv_p_arr(const HvPVal **items, uint32_t n);
HvPVal *hv_p_dict(const HvPEntry *e, uint32_t n);
void hv_p_free(HvPVal *v);

/* The tree as bplist00 bytes, up to cap. Its length, or 0 when it does not fit. */
uint32_t hv_p_encode(const HvPVal *top, uint8_t *out, uint32_t cap);

/* The top value of a bplist00, where it is a string, as text in out (up to cap-1 bytes and a
   NUL): 1 when it is one, 0 when it is not or does not read. The protocol's `,key` and `,val` are
   strings, which is all the device reads back. */
int hv_p_top_string(const uint8_t *bytes, uint32_t len, char *out, uint32_t cap);

#endif
