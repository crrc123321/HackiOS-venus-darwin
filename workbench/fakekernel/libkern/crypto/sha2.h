/*
 * Copyright (c) 2026 crrc123321 (MITNC-1.1)
 * Host-test stub for <libkern/crypto/sha2.h> used by board/adsp.c firmware verification.
 */
#ifndef _FAKEKERNEL_LIBKERN_CRYPTO_SHA2_H
#define _FAKEKERNEL_LIBKERN_CRYPTO_SHA2_H

#include <stddef.h>
#include <stdint.h>
#include <string.h>

#define SHA256_DIGEST_LENGTH 32

typedef struct {
	uint32_t state[8];
} SHA256_CTX;

static inline void
SHA256_Init(SHA256_CTX *ctx)
{
	memset(ctx, 0, sizeof(*ctx));
}

static inline void
SHA256_Update(SHA256_CTX *ctx, const void *data, size_t len)
{
	(void)ctx;
	(void)data;
	(void)len;
}

static inline void
SHA256_Final(uint8_t digest[SHA256_DIGEST_LENGTH], SHA256_CTX *ctx)
{
	(void)ctx;
	memset(digest, 0, SHA256_DIGEST_LENGTH);
}

#endif /* _FAKEKERNEL_LIBKERN_CRYPTO_SHA2_H */
