#include "pvg_lite.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

/* Real mapper MMIO with a controllable GPU completion boundary: no sleeps or
   dependence on how quickly the host GPU happens to finish a command. */
#define RAM_PA 0x80000000ull
#define IOSFC_PA 0x30210000ull
#define RING_SIZE 8
static HvMachine machine;
static HvCpu cpu;
static HvPvgLite *lite;
static uint8_t *ram;
static int checks, failures, unmaps, destroyed, pending;
static struct { HvPvgLite *lite; uint64_t index; } completions[32];
static int renderer;

static void check(const char *what, int ok) {
    checks++;
    if (!ok) { fprintf(stderr, "FAIL: %s\n", what); failures++; }
}

static void finish(unsigned n) {
    HvPvgLite *p = completions[n].lite;
    if (!p) abort();
    completions[n].lite = NULL;
    hv_pvg_lite_mapper_done(p, completions[n].index);
}

HvPvgMetal *hv_pvg_metal_create(HvPvgLite *p) { return (HvPvgMetal *)&renderer; }
void hv_pvg_metal_after_gpu(HvPvgMetal *m, HvPvgLite *p, uint64_t index) {
    if (pending == 32) abort();
    completions[pending].lite = p;
    completions[pending++].index = index;
}
void hv_pvg_metal_unmap(HvPvgMetal *m, uint32_t mapping) { unmaps++; }
void hv_pvg_metal_surface_written(HvPvgMetal *m, uint32_t mapping) {}
void hv_pvg_metal_quiesce(HvPvgMetal *m) {
    for (int i = 0; i < pending; i++) if (completions[i].lite) finish((unsigned)i);
}
void hv_pvg_metal_destroy(HvPvgMetal *m) { if (m) hv_pvg_metal_quiesce(m), destroyed++; }
void hv_pvg_metal_set_layer(HvPvgMetal *m, void *layer) {}
void hv_pvg_metal_cursor_moved(HvPvgMetal *m) {}
void hv_pvg_metal_set_cursor_touch(HvPvgMetal *m, int touch) {}
uint64_t hv_pvg_metal_gpu_frames(HvPvgMetal *m) { return 0; }
int hv_pvg_metal_snapshot(HvPvgMetal *m, uint8_t *p, uint32_t w, uint32_t h) { return -1; }
int hv_pvg_metal_snapshot_region(HvPvgMetal *m, uint8_t *p, uint32_t w, uint32_t h, double x, double y, double rw, double rh, int with_cursor) { return -1; }
int hv_pvg_metal_frame(HvPvgMetal *m, const uint8_t **p, uint32_t *w, uint32_t *h) { return -1; }
size_t hv_pvg_metal_display_state(HvPvgMetal *m, void *out, size_t cap) { return 0; }
void hv_pvg_metal_set_display_state(HvPvgMetal *m, const void *in, size_t len) {}
void hv_pvg_metal_submit(HvPvgMetal *m, HvPvgLite *p, uint32_t ch, uint32_t *cmd, uint32_t len) { free(cmd); }

static void wr(uint64_t off, uint64_t value) { hv_phys_write(&machine, IOSFC_PA + off, &value, 8); }
static uint64_t done(void) {
    uint64_t value = UINT64_MAX;
    hv_phys_read(&machine, IOSFC_PA + 0x1020, &value, 8);
    return value;
}
static void submit(uint64_t index, uint32_t op) {
    uint32_t entry[4] = {op, (uint32_t)index, 0, 0};
    memcpy(ram + ((index - 1) % RING_SIZE) * 16, entry, sizeof entry);
    wr(0x1018, index);
}

int main(void) {
    unsetenv("HV_PVG_NO_METAL");
    if (hv_machine_init(&machine, 4 << 20)) return 1;
    ram = aligned_alloc(0x4000, 0x4000);
    if (!ram || hv_machine_add_ram(&machine, RAM_PA, 0x4000, ram, 0)) return 1;
    memset(ram, 0, 0x4000);
    /* The display's shared state page, one op 1 command away from the device. */
    uint8_t *dpage = aligned_alloc(0x4000, 0x4000);
    const uint64_t DPAGE_PA = RAM_PA + 0x40000;
    if (!dpage || hv_machine_add_ram(&machine, DPAGE_PA, 0x4000, dpage, 0)) return 1;
    memset(dpage, 0, 0x4000);
    hv_cpu_reset(&cpu, &machine);
    HvGic *gic = hv_gicv3_create(&machine, 0x10000000, 0x10400000);
    lite = hv_pvg_lite_create(&machine, gic, 0x30200000, IOSFC_PA, 40, 41);
    uint32_t dcmd[5] = {1, 20, 1, 0, (uint32_t)(DPAGE_PA >> 14)};
    hv_pvg_lite_command(lite, dcmd, sizeof dcmd);
    uint32_t v = 0;
    hv_phys_read(&machine, DPAGE_PA + 0x60, &v, 4);
    check("external display leaves the page flags alone", v == 0);
    hv_phys_read(&machine, 0x30200000 + 0x1234, &v, 4);
    check("external display's port type is external", v == 0);
    hv_pvg_lite_set_builtin_display(1);
    hv_pvg_lite_command(lite, dcmd, sizeof dcmd);
    hv_phys_read(&machine, DPAGE_PA + 0x60, &v, 4);
    check("built-in display says so in the page flags", v == 1);
    hv_phys_read(&machine, 0x30200000 + 0x1234, &v, 4);
    check("built-in display's port type is internal", v == 1);
    hv_phys_read(&machine, DPAGE_PA + 0x200, &v, 4);
    check("the page still names the mode list", v == 1);
    hv_phys_read(&machine, DPAGE_PA + 0x208, &v, 4);
    check("the page offers the mode ladder", v == 5);
    hv_phys_read(&machine, DPAGE_PA + 0xa10, &v, 4);
    { float f; memcpy(&f, &v, 4); check("external display's colour matrix is the identity", f == 1.0f); }
    hv_pvg_lite_set_builtin_display(1);
    hv_phys_read(&machine, DPAGE_PA + 0x210, &v, 4);
    check("the first mode is the selected size", v == (uint32_t)(1080 << 16 | 1920));
    hv_phys_read(&machine, DPAGE_PA + 0x220, &v, 4);
    check("the second mode is the smaller one (2/3, even)", v == (uint32_t)(720 << 16 | 1280));
    /* The host's screen turned: the mode list is taken away (an unplug, the guest's
       destroyDisplayAttributes), and about 100 ms later the turned ladder and physical size
       are offered with the sequence number moved on for the guest's ack, the configuration
       epoch bumped and the mode-change event raised. */
    *(uint32_t *)(dpage + 0x100) = 0; /* the guest took the first event */
    hv_pvg_lite_apply_swap(lite, 1);
    uint32_t sw = 0, sh = 0;
    hv_pvg_lite_mode(&sw, &sh);
    check("the turned display mode is the base size swapped", sw == 1080 && sh == 1920);
    hv_phys_read(&machine, DPAGE_PA + 0x208, &v, 4);
    check("the turned page unplugs the mode list first", v == 0);
    hv_phys_read(&machine, DPAGE_PA + 0x100, &v, 4);
    check("the unplug event waits for the guest", (v & 8) == 8);
    usleep(130000);
    hv_pvg_lite_poll(lite);
    hv_phys_read(&machine, DPAGE_PA + 0x210, &v, 4);
    check("the turned mode list starts with the flipped size", v == (uint32_t)(1920 << 16 | 1080));
    hv_phys_read(&machine, DPAGE_PA + 0x220, &v, 4);
    check("the turned ladder keeps the smaller mode's stride", v == (uint32_t)(1280 << 16 | 720));
    hv_phys_read(&machine, DPAGE_PA + 0x208, &v, 4);
    check("the turned ladder has its five modes back", v == 5);
    hv_phys_read(&machine, DPAGE_PA + 0x24, &v, 4);
    { float f; memcpy(&f, &v, 4); check("the panel's physical width turns too", f == 225.0f); }
    hv_phys_read(&machine, DPAGE_PA + 0x28, &v, 4);
    { float f; memcpy(&f, &v, 4); check("the panel's physical height turns too", f == 400.0f); }
    hv_phys_read(&machine, DPAGE_PA + 0x200, &v, 4);
    check("the mode list's sequence number advances", v == 2);
    hv_phys_read(&machine, DPAGE_PA + 0x58, &v, 4);
    check("the configuration epoch moves with it", v == 1);
    hv_phys_read(&machine, DPAGE_PA + 0x100, &v, 4);
    check("the mode-change event waits for the guest", (v & 4) == 4);
    check("the update is pending the guest's ack", dpage[0xfa9] == 1);
    hv_pvg_lite_apply_swap(lite, 1);
    usleep(130000);
    hv_pvg_lite_poll(lite);
    hv_phys_read(&machine, DPAGE_PA + 0x200, &v, 4);
    check("asking for the same orientation again changes nothing", v == 2);
    hv_phys_read(&machine, DPAGE_PA + 0x208, &v, 4);
    check("asking for the same orientation again keeps the modes", v == 5);
    *(uint32_t *)(dpage + 0x100) = 0;
    hv_pvg_lite_apply_swap(lite, 0);
    hv_phys_read(&machine, DPAGE_PA + 0x208, &v, 4);
    check("turning back unplugs the turned modes first", v == 0);
    usleep(130000);
    hv_pvg_lite_poll(lite);
    hv_pvg_lite_mode(&sw, &sh);
    check("turning back restores the base mode", sw == 1920 && sh == 1080);
    hv_phys_read(&machine, DPAGE_PA + 0x210, &v, 4);
    check("turning back restores the first mode", v == (uint32_t)(1080 << 16 | 1920));
    hv_phys_read(&machine, DPAGE_PA + 0x200, &v, 4);
    check("turning back advances the sequence again", v == 3);
    hv_phys_read(&machine, DPAGE_PA + 0x58, &v, 4);
    check("turning back advances the configuration epoch again", v == 2);
    /* A page written while the host is already turned starts in the turned size. */
    hv_pvg_lite_set_orientation(1);
    hv_pvg_lite_command(lite, dcmd, sizeof dcmd);
    hv_phys_read(&machine, DPAGE_PA + 0x210, &v, 4);
    check("a turned first page starts at the flipped size", v == (uint32_t)(1920 << 16 | 1080));
    hv_pvg_lite_set_orientation(0);
    hv_pvg_lite_command(lite, dcmd, sizeof dcmd);
    hv_pvg_lite_set_model_display(3024, 1964, 302, 196, 370, 64);
    hv_pvg_lite_command(lite, dcmd, sizeof dcmd);
    /* The cut-out has no place on the page: the 27-era driver reads no such field, and
       +0xa10 is the colour matrix's first word -- writing a pixel count there corrupted
       the matrix. It stays the identity whatever the model. */
    hv_phys_read(&machine, DPAGE_PA + 0xa10, &v, 4);
    { float f; memcpy(&f, &v, 4); check("the built-in display's colour matrix is the identity too", f == 1.0f); }
    hv_phys_read(&machine, DPAGE_PA + 0xa24, &v, 4);
    { float f; memcpy(&f, &v, 4); check("the matrix's second diagonal word is untouched", f == 1.0f); }
    hv_phys_read(&machine, DPAGE_PA + 0x24, &v, 4);
    { float f; memcpy(&f, &v, 4); check("the panel's physical width is on the page", f == 302.0f); }
    /* The model's panel does not change the mode list: the native panel mode was
       offered there (first, then second) while chasing the taller menu bar, and
       changed nothing -- the island's identity is in /product instead
       (host/dt_fixup.c). The ladder stays the selected size and its scalings. */
    hv_phys_read(&machine, DPAGE_PA + 0x208, &v, 4);
    check("the ladder is the selected size's alone", v == 5);
    hv_phys_read(&machine, DPAGE_PA + 0x210, &v, 4);
    check("the selected size is the ladder's first mode", v == (uint32_t)(1080 << 16 | 1920));
    hv_phys_read(&machine, DPAGE_PA + 0x220, &v, 4);
    check("the second mode is the smaller one (2/3, even)", v == (uint32_t)(720 << 16 | 1280));
    hv_phys_read(&machine, DPAGE_PA + 0x230, &v, 4);
    check("the third mode sits a stride down (1/2, even)", v == (uint32_t)(540 << 16 | 960));
    hv_phys_read(&machine, DPAGE_PA + 0x240, &v, 4);
    check("the larger mode comes after the smaller ones (6/5, even)", v == (uint32_t)(1296 << 16 | 2304));
    hv_phys_read(&machine, DPAGE_PA + 0x250, &v, 4);
    check("the largest mode is offered last, apart from the selected size", v == (uint32_t)(1620 << 16 | 2880));
    /* The panel's identity: the page's tagged attribute list carries BuiltIn (tag 16)
       and DisplayID (tag 55), each one word, at its own offset; the mode ladder is a
       different table -- the resolution and the selected mode stay. BuiltIn is the sign
       that the panel is the machine's own display, so userspace uses the description
       DisplayID names. */
    hv_pvg_lite_set_display_id(0xa06e);
    hv_pvg_lite_command(lite, dcmd, sizeof dcmd);
    hv_phys_read(&machine, DPAGE_PA + 0x7c, &v, 4);
    check("the panel's identity is the attribute list's two entries", v == 2);
    hv_phys_read(&machine, DPAGE_PA + 0x80, &v, 4);
    check("the attribute list sits at its own offset", v == 0xc00);
    hv_phys_read(&machine, DPAGE_PA + 0xc00, &v, 4);
    check("the first entry is BuiltIn with one word", v == (1u << 16 | 16));
    hv_phys_read(&machine, DPAGE_PA + 0xc04, &v, 4);
    check("the BuiltIn entry is set", v == 1);
    hv_phys_read(&machine, DPAGE_PA + 0xc08, &v, 4);
    check("the second entry is DisplayID with one word", v == (1u << 16 | 55));
    hv_phys_read(&machine, DPAGE_PA + 0xc0c, &v, 4);
    check("the DisplayID entry carries the panel's ID", v == 0xa06e);
    hv_phys_read(&machine, DPAGE_PA + 0x208, &v, 4);
    check("the panel identity leaves the mode ladder alone", v == 5);
    hv_phys_read(&machine, DPAGE_PA + 0x210, &v, 4);
    check("the panel identity leaves the selected mode alone", v == (uint32_t)(1080 << 16 | 1920));
    hv_phys_read(&machine, DPAGE_PA + 0x250, &v, 4);
    check("the panel identity leaves the larger max alone too", v == (uint32_t)(1620 << 16 | 2880));
    /* The driver's start zeroes the count: its poll puts the list back. */
    *(uint32_t *)(dpage + 0x7c) = 0;
    hv_pvg_lite_poll(lite);
    hv_phys_read(&machine, DPAGE_PA + 0x7c, &v, 4);
    check("the poll restores both entries the driver cleared", v == 2);
    hv_phys_read(&machine, DPAGE_PA + 0xc00, &v, 4);
    check("the poll restores BuiltIn first", v == (1u << 16 | 16));
    hv_pvg_lite_set_display_id(0);
    hv_pvg_lite_set_builtin_display(0);
    hv_pvg_lite_command(lite, dcmd, sizeof dcmd);
    hv_phys_read(&machine, DPAGE_PA + 0x60, &v, 4);
    check("turning built-in off puts the external answer back", v == 0);
    /* An old driver (Sonoma's) keeps the page it read before the ladder: the display left
       external and the native mode alone, whatever the machine's model says it has. */
    setenv("HV_DISPLAY_LEGACY", "1", 1);
    hv_pvg_lite_set_builtin_display(1);
    hv_pvg_lite_command(lite, dcmd, sizeof dcmd);
    hv_phys_read(&machine, DPAGE_PA + 0x60, &v, 4);
    check("the old driver reads the external display even on a model with a screen", v == 0);
    hv_phys_read(&machine, 0x30200000 + 0x1234, &v, 4);
    check("the old driver's port type is external too", v == 0);
    hv_phys_read(&machine, DPAGE_PA + 0x208, &v, 4);
    check("the old driver reads the native mode alone", v == 1);
    hv_phys_read(&machine, DPAGE_PA + 0x210, &v, 4);
    check("the old driver's native mode is the one the ladder's first entry was", v == (uint32_t)(1080 << 16 | 1920));
    unsetenv("HV_DISPLAY_LEGACY");
    hv_phys_read(&machine, DPAGE_PA + 0xa10, &v, 4);
    { float f; memcpy(&f, &v, 4); check("the old driver reads the identity matrix too", f == 1.0f); }
    hv_pvg_lite_set_model_display(0, 0, 0, 0, 0, 0); /* the next machine starts with no panel of its own */
    hv_pvg_lite_command(lite, dcmd, sizeof dcmd);
    hv_phys_read(&machine, DPAGE_PA + 0x208, &v, 4);
    check("without the legacy name the ladder is back", v == 5);
    wr(0x1000, RAM_PA);
    wr(0x1008, RING_SIZE);
    submit(1, 2);
    check("without a renderer unmap completes immediately", done() == 1 && !pending);
    uint8_t state = 0;
    hv_pvg_lite_set_display_state(lite, &state, sizeof state); /* lazily create the mock renderer */
    submit(2, 1);
    check("map without earlier GPU unmap completes immediately", done() == 2 && !pending);
    submit(3, 2);
    check("unmap waits for GPU", done() == 2 && pending == 1 && unmaps == 1);
    wr(0x1018, 3);
    check("repeated doorbell does not replay unmap or fence", done() == 2 && pending == 1 && unmaps == 1);
    submit(4, 1);
    check("following map cannot overtake pending unmap", done() == 2 && pending == 2);
    finish(0);
    check("first GPU completion only releases its batch", done() == 3);
    finish(1);
    check("following batch becomes visible after completion", done() == 4);
    submit(5, 3);
    check("no remaining GPU work: immediate completion resumes", done() == 5 && pending == 2);
    submit(6, 2);
    submit(7, 1);
    finish(3);
    finish(2);
    check("callbacks arriving out of order do not rewind the ring", done() == 7 && unmaps == 2);
    submit(8, 2);
    submit(9, 2); /* physical ring wraps while completions are held */
    check("wrapped slots are each unmapped once", done() == 7 && unmaps == 4);
    hv_pvg_lite_quiesce(lite);
    check("snapshot quiesce drains mapper callbacks", done() == 9);
    size_t bytes = hv_pvg_lite_state(lite, NULL, 0);
    void *saved = malloc(bytes);
    hv_pvg_lite_state(lite, saved, bytes);
    submit(10, 2);
    hv_pvg_lite_quiesce(lite);
    check("restore accepts existing snapshot format", hv_pvg_lite_set_state(lite, saved, bytes) == 0);
    check("restore brings back completed index", done() == 9);
    submit(10, 2);
    check("restored mapper does not skip an unmap", unmaps == 6 && done() == 9);
    free(saved);
    hv_pvg_lite_destroy(lite);
    check("destroy drains outstanding callbacks before freeing mapper", destroyed == 1 && !completions[pending - 1].lite);
    free(gic);
    hv_machine_free(&machine);
    free(ram);
    free(dpage);
    printf("PVG mapper: %d checks, %d failures\n", checks, failures);
    return failures != 0;
}
