// SPDX-License-Identifier: GPL-2.0-only
/* Independent host-side AES-XTS reference on two disposable test blocks. */
#include <assert.h>
#include <openssl/evp.h>
#include <stdio.h>
#include <string.h>

int main(void)
{
	unsigned char key[64], plain[4096], cipher[4096 + EVP_MAX_BLOCK_LENGTH];
	EVP_CIPHER_CTX *ctx = EVP_CIPHER_CTX_new();

	assert(ctx && fread(key, 1, sizeof(key), stdin) == sizeof(key));
	for (unsigned int i = 0; i < 2; i++) {
		/* 4096 512-byte IV sectors correspond to 512 4 KiB units. */
		unsigned char tweak[16] = { i, 2 };
		int written, tail;

		assert(fread(plain, 1, sizeof(plain), stdin) == sizeof(plain));
		assert(EVP_EncryptInit_ex(ctx, EVP_aes_256_xts(), NULL, key, tweak) == 1);
		assert(EVP_EncryptUpdate(ctx, cipher, &written, plain, sizeof(plain)) == 1);
		assert(EVP_EncryptFinal_ex(ctx, cipher + written, &tail) == 1);
		assert(written + tail == sizeof(plain));
		assert(fwrite(cipher, 1, sizeof(plain), stdout) == sizeof(plain));
	}
	OPENSSL_cleanse(key, sizeof(key));
	EVP_CIPHER_CTX_free(ctx);
	return 0;
}
