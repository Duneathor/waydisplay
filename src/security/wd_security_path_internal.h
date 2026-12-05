#pragma once
#include "wd_security_path.h"

/* Private scatter-seal transport gate. Also used to inject malformed inner
 * messages in hostile-peer tests; application producers use the tile API. */
int wd_security_path_seal_bulk(struct wd_security_path* path, enum wd_security_udp_class packet_class, const void* first, size_t first_size,
                               const void* second, size_t second_size, void* wire, size_t capacity, size_t* written, uint64_t now_ms);
