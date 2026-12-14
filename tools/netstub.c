/* Debug tool, not part of the app: link stand-ins so the CLI tool and boot
   probes link on a Mac with no libslirp and no restore stack (Homebrew cannot
   build libslirp in this prefix). The guest boots with no NIC (hv_net_attach
   answers -1 and vm.c carries on) and no installer. */
#include "install.h"
#include "net_slirp.h"

uint64_t hv_net_tx_frames, hv_net_rx_frames;
void hv_net_set_share_socket(const char *path) { (void)path; }
int hv_net_attach(HvMachine *m, HvVirtioNet *n) { (void)m; (void)n; return -1; }
void hv_net_detach(void) {}
void hv_net_poll(void) {}
void hv_net_set_mdns_handler(hv_net_mdns_tx_cb cb) { (void)cb; }
void hv_net_inject_mdns_ipv4(const uint8_t *payload, uint32_t len, uint32_t src_ip_be, uint16_t src_port) {
    (void)payload; (void)len; (void)src_ip_be; (void)src_port;
}

int hv_install_start(HvVirtioUsb *usb, const char *ipsw, const char *workdir, uint64_t ecid, HvInstallProgress cb,
                     void *user) {
    (void)usb; (void)ipsw; (void)workdir; (void)ecid; (void)cb; (void)user;
    return -1;
}
int hv_install_result(void) { return -1; }
