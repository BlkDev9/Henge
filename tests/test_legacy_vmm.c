/* host/legacy_vmm_policy.c: the verified vmm-present handler shape and the process policy, on
   fixtures instead of a kernel. From liukaixiang817/Henge's codex/icloud-macos15-26-27. */
#include "legacy_vmm.h"

#include <stdio.h>
#include <string.h>

static int checks, failures;
static void check(const char *name, int got, int want) {
    checks++;
    if (got != want) {
        printf("FAIL %s: %d != %d\n", name, got, want);
        failures++;
    }
}

int main(void) {
    /* A measured ARM64_VMAPPLE handler, not a kernel-address fixture. */
    uint32_t code[] = {0xd503237f, 0xd100c3ff, 0xa9014ff4, 0xa9027bfd,
        0x910083fd, 0xaa0303f3, 0xb9000fff, 0xf0ff66c0, 0x912b3800,
        0x910033e1, 0x52800082, 0x94046ed8, 0xb9400fe8, 0x7100011f,
        0x1a9f07e8, 0xb9000fe8, 0xf9401668, 0x910033e1, 0xaa1303e0,
        0x52800082, 0xd28d04f1, 0xd73f0911, 0xa9427bfd, 0xa9414ff4,
        0x9100c3ff, 0xd65f0fff};
    check("measured handler", hv_legacy_vmm_match((uint8_t *)code, sizeof code), 1);
    for (size_t n = 0; n < sizeof code; n++)
        check("truncated handler rejected", hv_legacy_vmm_match((uint8_t *)code, n), 0);
    for (size_t n = 0; n < sizeof code / 4; n++) {
        uint32_t saved = code[n];
        code[n] ^= 0x80000000;
        check("changed instruction rejected", hv_legacy_vmm_match((uint8_t *)code, sizeof code), 0);
        code[n] = saved;
    }
    uint8_t proc[2048] = {0};
    const char *name = NULL;
    check("kernel caller", hv_legacy_vmm_process(NULL, 0, &name), 0);
    check("unknown proc", hv_legacy_vmm_process(proc, sizeof proc, &name), 0);
    memcpy(proc + HV_LEGACY_PROC_COMM, "akd", 4);
    check("single incidental name", hv_legacy_vmm_process(proc, sizeof proc, &name), 0);
    memcpy(proc + HV_LEGACY_PROC_COMM + 17, "akd", 4);
    check("paired process fields", hv_legacy_vmm_process(proc, sizeof proc, &name), 1);
    check("recognized name", name && !strcmp(name, "akd"), 1);
    check("truncated process fields", hv_legacy_vmm_process(proc, HV_LEGACY_PROC_COMM + 20, &name), 0);
    memset(proc, 0, sizeof proc);
    memcpy(proc + HV_LEGACY_PROC_COMM, "WindowServer", 13);
    memcpy(proc + HV_LEGACY_PROC_COMM + 17, "WindowServer", 13);
    check("graphics keeps VMM", hv_legacy_vmm_process(proc, sizeof proc, &name), 0);
    memset(proc, 0, sizeof proc);
    memcpy(proc + HV_LEGACY_PROC_COMM, "softwareupdated", 16);
    memcpy(proc + HV_LEGACY_PROC_COMM + 17, "softwareupdated", 16);
    check("updates keep VMM", hv_legacy_vmm_process(proc, sizeof proc, &name), 0);
    memset(proc, 0, sizeof proc);
    memcpy(proc + HV_LEGACY_PROC_COMM, "akdx", 5);
    memcpy(proc + HV_LEGACY_PROC_COMM + 17, "akdx", 5);
    check("process prefix rejected", hv_legacy_vmm_process(proc, sizeof proc, &name), 0);
    memset(proc, 0, sizeof proc);
    memcpy(proc + 100, "akd", 4);
    memcpy(proc + 117, "akd", 4);
    check("neighboring object names ignored", hv_legacy_vmm_process(proc, sizeof proc, &name), 0);
    memset(proc, 0, sizeof proc);
    memcpy(proc + HV_LEGACY_PROC_COMM, "identityservices", 17);
    memcpy(proc + HV_LEGACY_PROC_COMM + 17, "identityservicesd", 18);
    check("long process short-name field", hv_legacy_vmm_process(proc, sizeof proc, &name), 1);
    memset(proc, 0, sizeof proc);
    memcpy(proc + HV_LEGACY_PROC_COMM, "AppleIDSettings", 16);
    memcpy(proc + HV_LEGACY_PROC_COMM + 17, "AppleIDSettings", 16);
    check("account settings extension", hv_legacy_vmm_process(proc, sizeof proc, &name), 1);
    const char *services[] = {"mobileactivationd", "fairplaydeviceidentityd", "AKFollowUpExtension",
        "appstoreagent", "Messages", "FaceTime", "cloudd", "CloudKeychainProxy", "cdpd", "secd", "Passwords",
        "AppSSOAgent", "AppSSODaemon", "itunescloudd"};
    for (unsigned i = 0; i < sizeof services / sizeof *services; i++) {
        size_t n = strlen(services[i]), short_n = n < 16 ? n : 16;
        memset(proc, 0, sizeof proc);
        memcpy(proc + HV_LEGACY_PROC_COMM, services[i], short_n);
        memcpy(proc + HV_LEGACY_PROC_COMM + 17, services[i], n + 1);
        check("activation and cloud service selects the software identity",
              hv_legacy_vmm_process(proc, sizeof proc, &name), 1);
    }
    const char *preserve[] = {"kernel_task", "bluetoothd", "WindowServer", "softwareupdated", "sysctl", "unknown"};
    for (unsigned i = 0; i < sizeof preserve / sizeof *preserve; i++) {
        size_t n = strlen(preserve[i]);
        memset(proc, 0, sizeof proc);
        memcpy(proc + HV_LEGACY_PROC_COMM, preserve[i], n + 1);
        memcpy(proc + HV_LEGACY_PROC_COMM + 17, preserve[i], n + 1);
        check("unrelated virtual-device behavior is preserved", hv_legacy_vmm_process(proc, sizeof proc, &name), 0);
    }
    memset(proc, 0, sizeof proc);
    memcpy(proc + 0x5bc, "akd", 4);
    memcpy(proc + 0x5bc + 17, "akd", 4);
    check("27.2 measured layout selects the account service", hv_legacy_vmm_process_at(proc, sizeof proc, 0x5bc, &name), 1);
    check("the 27.2 fields are not read at another offset",
          hv_legacy_vmm_process_at(proc, sizeof proc, 0x5cc, &name), 0);
    check("an off-by-one offset is not read either", hv_legacy_vmm_process_at(proc, sizeof proc, 0x5bd, &name), 0);
    check("the offset is found from the fields", hv_legacy_vmm_find_offset(proc, sizeof proc), 0x5bc);
    check("uninitialized profile is rejected", hv_legacy_vmm_process_at(proc, sizeof proc, 0, &name), 0);
    check("overflowing offset is rejected", hv_legacy_vmm_process_at(proc, sizeof proc, (size_t)-1, &name), 0);
    check("truncated 27.2 fields rejected", hv_legacy_vmm_process_at(proc, 0x5bc + 49, 0x5bc, &name), 0);
    memset(proc + 0x5bc + 17, 0, 33);
    memcpy(proc + 0x5bc + 17, "adid", 5);
    check("inconsistent 27.2 names rejected", hv_legacy_vmm_process_at(proc, sizeof proc, 0x5bc, &name), 0);
    /* 27.3 measured layout: the full name at 0x5bc, command_t at 0x5ab (17 bytes before it). */
    memset(proc, 0, sizeof proc);
    memcpy(proc + 0x5ab, "akd", 4);
    memcpy(proc + 0x5ab + 17, "akd", 4);
    check("27.3 measured layout selects the account service",
          hv_legacy_vmm_process_at(proc, HV_LEGACY_PROC_SCAN, 0x5ab, &name), 1);
    check("the 27.3 fields are found in one proc_t", hv_legacy_vmm_find_offset(proc, HV_LEGACY_PROC_SCAN), 0x5ab);
    /* Only one proc_t is read: a routed process's name in the next allocation, past the window, is
       not taken for this process, so a caller the policy does not route keeps the true answer. */
    memset(proc, 0, sizeof proc);
    memcpy(proc + 0x5ab, "WindowServer", 13);
    memcpy(proc + 0x5ab + 17, "WindowServer", 13);
    memcpy(proc + 0x650, "akd", 4);
    memcpy(proc + 0x650 + 17, "akd", 4);
    check("the next allocation's routed name is not this process's",
          hv_legacy_vmm_find_offset(proc, HV_LEGACY_PROC_SCAN), 0);
    check("graphics keeps the true VMM answer with a routed neighbor",
          hv_legacy_vmm_process_at(proc, HV_LEGACY_PROC_SCAN, 0x5ab, &name), 0);
    check("the wider read would have found the neighbor", hv_legacy_vmm_find_offset(proc, sizeof proc), 0x650);
    /* An offset no measured kernel has: the scan finds it, so a new release needs no table entry. */
    memset(proc, 0, sizeof proc);
    memcpy(proc + 0x440, "akd", 4);
    memcpy(proc + 0x440 + 17, "akd", 4);
    check("an unmeasured layout is read at its own offset",
          hv_legacy_vmm_process_at(proc, sizeof proc, 0x440, &name), 1);
    check("the scan finds the unmeasured offset", hv_legacy_vmm_find_offset(proc, sizeof proc), 0x440);
    check("the scan reports the routed name", name && !strcmp(name, "akd"), 1);
    memset(proc, 0, sizeof proc);
    memcpy(proc + 0x601, "System Settings", 16);
    memcpy(proc + 0x601 + 17, "System Settings", 16);
    check("an odd offset is found too", hv_legacy_vmm_find_offset(proc, sizeof proc), 0x601);
    memset(proc, 0, sizeof proc);
    memcpy(proc + 0x700, "WindowServer", 13);
    memcpy(proc + 0x700 + 17, "WindowServer", 13);
    check("the scan ignores a name the policy does not route", hv_legacy_vmm_find_offset(proc, sizeof proc), 0);
    memset(proc, 0, sizeof proc);
    memcpy(proc + 0x300, "akd", 4);
    check("the scan wants both fields", hv_legacy_vmm_find_offset(proc, sizeof proc), 0);
    check("an empty process has no fields", hv_legacy_vmm_find_offset(proc, 0), 0);
    printf("legacy VMM: %d checks, %d failures\n", checks, failures);
    return failures ? 1 : 0;
}
