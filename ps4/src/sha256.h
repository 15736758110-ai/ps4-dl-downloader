#ifndef DL_SHA256_H
#define DL_SHA256_H

/* 自包含 SHA-256 实现：替换原先的 polarssl/sha256.h 依赖。
   API 与 polarssl 1.x 保持同名同签名，调用方无需改动逻辑。 */

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    uint32_t state[8];
    uint64_t bitlen;
    unsigned char buf[64];
    size_t buflen;
} sha256_context;

void sha256_init(sha256_context *ctx);
void sha256_starts(sha256_context *ctx, int is224);
void sha256_update(sha256_context *ctx, const unsigned char *data, size_t len);
void sha256_finish(sha256_context *ctx, unsigned char *out);
void sha256_free(sha256_context *ctx);

#ifdef __cplusplus
}
#endif

#endif /* DL_SHA256_H */
