#ifndef SR7410_RESCUE_PROTOCOL_H
#define SR7410_RESCUE_PROTOCOL_H
#include <stdint.h>

/* tx must consume/copy its Ethernet frame synchronously before returning. */
typedef int (*rescue_tx_fn)(void *, const uint8_t *, uint32_t);
enum rescue_transfer { RESCUE_IDLE, RESCUE_RECEIVING, RESCUE_DALLY, RESCUE_COMPLETE };
struct rescue_config {
    uint8_t mac[6], ip[4], mask[4], client_ip[4];
    uint8_t *ram;
    uint32_t ram_capacity;
    rescue_tx_fn tx;
    void *tx_context;
};
struct rescue_state {
    struct rescue_config cfg;
    uint8_t lease_mac[6], peer_mac[6], peer_ip[4];
    uint8_t lease_state, address_declined, retry_count;
    uint32_t lease_time, decline_time, offer_xid, transfer_time, completed_time;
    uint32_t received, total_blocks;
    uint16_t peer_port, local_port, last_ack;
    enum rescue_transfer transfer;
    int last_tx_error;
};
/* The platform adapter must certify the RAM range and port isolation FIRST. */
int rescue_init(struct rescue_state *, const struct rescue_config *);
void rescue_receive(struct rescue_state *, const uint8_t *, uint32_t, uint32_t);
void rescue_tick(struct rescue_state *, uint32_t);
/* COMPLETE means transport complete, NOT a trusted/bootable FIT. Never boot here. */
#endif
