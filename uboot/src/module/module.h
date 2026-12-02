#ifndef RESCUE_MODULE_H
#define RESCUE_MODULE_H
#include <stdint.h>
#define RESCUE_MANIFEST_MAGIC 0x52414d52u
#define REQUIRED_GUARDS 15u
struct interval { uint64_t start, end; };
struct rescue_manifest {
    uint32_t magic, version, size, guards;
    uint64_t boot_base, module_base, dram_start, dram_end, load_address;
    uint32_t load_capacity, service_timeout_ms, reserved_count, boot_nonce;
    uint64_t return_handler;
    uint64_t allocation_base;
    uint32_t allocation_bytes, heap_owned;
    struct interval reserved[8];
    uint8_t server_mac[6], peer_mac[6], ip[4], mask[4], client_ip[4], expected_sha256[32];
};
struct rescue_report {
    uint32_t installed, running, code_hooked, received, sha_ok, fit_ok;
    int32_t error;
    uint32_t original_instruction_restored;
    uint8_t sha256[32];
};
extern struct rescue_manifest module_manifest;
extern struct rescue_report module_report;
int module_install(void *, int, int, char *const []);
int module_command(void *, int, int, char *const []);
int module_frontend(void *, int, int, char *const []);
void module_packet_hook(uint8_t *, uint32_t);
int fit_validate(const uint8_t *, uint32_t);
#endif
