#ifndef HENGEVM_NET_SLIRP_H
#define HENGEVM_NET_SLIRP_H

#include "machine.h"
#include "virtio_net.h"

/* Before hv_net_attach: the Unix socket behind the guest's 10.0.2.4:80 (share.c). */
void hv_net_set_share_socket(const char *path);
/* User-mode NAT for the guest's virtio-net (see net_slirp.c). Returns 0 on success. */
int hv_net_attach(HvMachine *m, HvVirtioNet *n);
/* CPUs must be stopped. Joins the network worker before its machine is freed. */
void hv_net_detach(void);
/* CPU thread, from the board's tick: hand frames for the guest to the device. */
void hv_net_poll(void);

extern uint64_t hv_net_tx_frames, hv_net_rx_frames;

/* Bonjour / mDNS: the guest's multicasts (UDP to 224.0.0.251:5353) don't route through
   libslirp — user-mode NAT has no multicast sockets. The handler takes each outgoing
   packet's payload (MdnsBridge, Sharing.swift, sends it on the device's network), and
   inject_* frames the guest's packets the device's network received the other way. */
typedef void (*hv_net_mdns_tx_cb)(const uint8_t *payload, uint32_t len);
void hv_net_set_mdns_handler(hv_net_mdns_tx_cb cb);
void hv_net_inject_mdns_ipv4(const uint8_t *payload, uint32_t len, uint32_t src_ip_be, uint16_t src_port);

#endif
