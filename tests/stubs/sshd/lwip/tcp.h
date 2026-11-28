// Host stand-in for lwIP's tcp.h: the types and the one function src/ssh/sshd.c and
// pico-sshd.h use from it, for tests/fuzz/fuzz_sshd_auth.c only.
#pragma once

#include <stddef.h>
#include <stdint.h>

typedef int8_t err_t;
#define ERR_OK 0
typedef struct { uint32_t addr; } ip_addr_t;
#define IPADDR_STRLEN_MAX 16             // IPv4 only, as config/lwipopts.h builds lwIP
struct tcp_pcb;
struct pbuf;
char *ipaddr_ntoa_r(const ip_addr_t *addr, char *buf, int buflen);
