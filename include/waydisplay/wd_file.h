#pragma once
#include "waydisplay/wd_protocol.h"

#ifdef __cplusplus
extern "C" {
#endif

struct wd_file;
struct wd_file* wd_file_open(const char* path, bool sending);
void            wd_file_close(struct wd_file* file);
/* Called by the owner of the selection channel. NULL input initiates a
 * transfer on the client. Output must hold sizeof(header)+WD_FILE_CHUNK. */
uint32_t wd_file_step(struct wd_file* file, uint8_t session, uint64_t token, const void* data, uint32_t length, void* output);

#ifdef __cplusplus
}
#endif
