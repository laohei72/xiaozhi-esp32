#pragma once

#include <stdint.h>

#define XIAOZHI_BUILD_META_MAGIC "XZBLD001"
#define XIAOZHI_BUILD_META_MAGIC_SIZE 8

// Fixed-layout project metadata embedded in each application image.
// OTA reads this record from the inactive partition before rebooting.
typedef struct __attribute__((packed)) {
    char magic[XIAOZHI_BUILD_META_MAGIC_SIZE];
    uint32_t format;
    char version[32];
    char build_datetime[20]; // YYYY-MM-DD HH:MM:SS, UTC+8
    char git_commit[13];     // 12 hexadecimal characters plus NUL
} XiaozhiBuildMetadata;

#ifdef __cplusplus
extern "C" {
#endif
extern const XiaozhiBuildMetadata xiaozhiBuildMetadata;
#ifdef __cplusplus
}
#endif
