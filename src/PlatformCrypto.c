#include "Limelight-internal.h"

#ifdef USE_PSA_CRYPTO
#include <psa/crypto.h>
#include <stdlib.h>

#define PSA_INIT_NOT_STARTED 0
#define PSA_INIT_IN_PROGRESS 1
#define PSA_INIT_COMPLETED   2

static atomic_int psaInitState = PSA_INIT_NOT_STARTED;

static bool ensurePsaCryptoInit(void) {
    if (atomic_load_explicit(&psaInitState, memory_order_acquire) == PSA_INIT_COMPLETED) {
        return true;
    }

    for (;;) {
        int expected = PSA_INIT_NOT_STARTED;
        if (atomic_compare_exchange_strong_explicit(&psaInitState, &expected,
                PSA_INIT_IN_PROGRESS, memory_order_acq_rel, memory_order_acquire)) {
            if (psa_crypto_init() == PSA_SUCCESS) {
                atomic_store_explicit(&psaInitState, PSA_INIT_COMPLETED, memory_order_release);
                return true;
            }
            else {
                atomic_store_explicit(&psaInitState, PSA_INIT_NOT_STARTED, memory_order_release);
                return false;
            }
        }
        else if (expected == PSA_INIT_COMPLETED) {
            return true;
        }
        else {
            PltSleepMs(1);
        }
    }
}
#else
#include <limits.h>
#include <time.h>
#include <openssl/asn1.h>
#include <openssl/bio.h>
#include <openssl/bn.h>
#include <openssl/buffer.h>
#include <openssl/crypto.h>
#include <openssl/err.h>
#include <openssl/evp.h>
#if (OPENSSL_VERSION_NUMBER >= 0x10100000L) && !defined(OPENSSL_NO_EC)
#include <openssl/ec.h>
#endif
#include <openssl/objects.h>
#include <openssl/opensslv.h>
#if OPENSSL_VERSION_NUMBER >= 0x30000000L
#include <openssl/core_names.h>
#include <openssl/encoder.h>
#include <openssl/params.h>
#endif
#include <openssl/pem.h>
#include <openssl/rand.h>
#include <openssl/rsa.h>
#include <openssl/ssl.h>
#include <openssl/x509.h>
#include <openssl/x509_vfy.h>
#include <openssl/x509v3.h>
#endif

static int addPkcs7PaddingInPlace(unsigned char* plaintext, int plaintextLen) {
    int paddedLength = ROUND_TO_PKCS7_PADDED_LEN(plaintextLen);
    unsigned char paddingByte = (unsigned char)(16 - (plaintextLen % 16));

    memset(&plaintext[plaintextLen], paddingByte, paddedLength - plaintextLen);

    return paddedLength;
}

// When CIPHER_FLAG_PAD_TO_BLOCK_SIZE is used, inputData buffer must be allocated such that
// the buffer length is at least ROUND_TO_PKCS7_PADDED_LEN(inputDataLength) and inputData
// buffer may be modified! If CIPHER_FLAG_PAD_TO_BLOCK_SIZE is used, it must be passed to
// all invocations of PltEncryptMessage() on the same crypto context (mixing padded and
// non-padded encryption is not allowed).
//
// CIPHER_FLAG_PAD_TO_BLOCK_SIZE and CIPHER_FLAG_FINISH may not be used on the same context.
//
// When CIPHER_FLAG_FINISH is used with CBC encryption, the output buffer size must be at
// least ROUND_TO_PKCS7_PADDED_LEN(inputDataLength).
//
// For GCM, the IV can change from message to message without CIPHER_FLAG_RESET_IV.
// CIPHER_FLAG_RESET_IV is only required for GCM when the IV length changes.
//
// Changing the key between encrypt/decrypt calls on a single context is not supported.
// Using the same crypto context for both encryption and decryption is not supported.
bool PltEncryptMessage(PPLT_CRYPTO_CONTEXT ctx, int algorithm, int flags,
                       unsigned char* key, int keyLength,
                       unsigned char* iv, int ivLength,
                       unsigned char* tag, int tagLength,
                       unsigned char* inputData, int inputDataLength,
                       unsigned char* outputData, int* outputDataLength) {
#ifdef USE_PSA_CRYPTO
    if (algorithm == ALGORITHM_AES_GCM) {
        LC_ASSERT(tag != NULL);
        LC_ASSERT(tagLength > 0);

        if (!ctx->initialized) {
            if (!ensurePsaCryptoInit()) {
                return false;
            }

            psa_key_attributes_t attributes = PSA_KEY_ATTRIBUTES_INIT;
            psa_set_key_type(&attributes, PSA_KEY_TYPE_AES);
            psa_set_key_bits(&attributes, keyLength * 8);
            psa_set_key_usage_flags(&attributes, PSA_KEY_USAGE_ENCRYPT);
            psa_set_key_algorithm(&attributes, PSA_ALG_GCM);

            if (psa_import_key(&attributes, key, keyLength, &ctx->key) != PSA_SUCCESS) {
                psa_reset_key_attributes(&attributes);
                return false;
            }

            psa_reset_key_attributes(&attributes);
            ctx->initialized = true;
        }

        psa_aead_operation_t aeadOp = PSA_AEAD_OPERATION_INIT;
        if (psa_aead_encrypt_setup(&aeadOp, ctx->key, PSA_ALG_GCM) != PSA_SUCCESS) {
            return false;
        }

        if (psa_aead_set_lengths(&aeadOp, 0, inputDataLength) != PSA_SUCCESS) {
            psa_aead_abort(&aeadOp);
            return false;
        }

        if (psa_aead_set_nonce(&aeadOp, iv, ivLength) != PSA_SUCCESS) {
            psa_aead_abort(&aeadOp);
            return false;
        }

        size_t outLen = 0;
        if (psa_aead_update(&aeadOp, inputData, inputDataLength, outputData, inputDataLength, &outLen) != PSA_SUCCESS) {
            psa_aead_abort(&aeadOp);
            return false;
        }

        size_t finishLen = 0;
        size_t tagOutLen = 0;
        if (psa_aead_finish(&aeadOp, outputData + outLen, inputDataLength - outLen, &finishLen, tag, tagLength, &tagOutLen) != PSA_SUCCESS) {
            psa_aead_abort(&aeadOp);
            return false;
        }

        LC_ASSERT(tagOutLen == (size_t)tagLength);
        *outputDataLength = (int)(outLen + finishLen);
        return true;
    }
    else if (algorithm == ALGORITHM_AES_CBC) {
        psa_algorithm_t alg = (flags & CIPHER_FLAG_PAD_TO_BLOCK_SIZE) ? PSA_ALG_CBC_NO_PADDING : PSA_ALG_CBC_PKCS7;

        LC_ASSERT(tag == NULL);
        LC_ASSERT(tagLength == 0);

        if (!ctx->initialized) {
            if (!ensurePsaCryptoInit()) {
                return false;
            }

            psa_key_attributes_t attributes = PSA_KEY_ATTRIBUTES_INIT;
            psa_set_key_type(&attributes, PSA_KEY_TYPE_AES);
            psa_set_key_bits(&attributes, keyLength * 8);
            psa_set_key_usage_flags(&attributes, PSA_KEY_USAGE_ENCRYPT);
            psa_set_key_algorithm(&attributes, alg);

            if (psa_import_key(&attributes, key, keyLength, &ctx->key) != PSA_SUCCESS) {
                psa_reset_key_attributes(&attributes);
                return false;
            }

            psa_reset_key_attributes(&attributes);
            ctx->initialized = true;
        }

        if (!ctx->cipherOpActive || (flags & CIPHER_FLAG_RESET_IV)) {
            if (ctx->cipherOpActive) {
                psa_cipher_abort(&ctx->cipherOp);
                ctx->cipherOpActive = false;
            }

            if (psa_cipher_encrypt_setup(&ctx->cipherOp, ctx->key, alg) != PSA_SUCCESS) {
                return false;
            }

            if (psa_cipher_set_iv(&ctx->cipherOp, iv, ivLength) != PSA_SUCCESS) {
                psa_cipher_abort(&ctx->cipherOp);
                return false;
            }

            ctx->cipherOpActive = true;
        }

        if (flags & CIPHER_FLAG_PAD_TO_BLOCK_SIZE) {
            inputDataLength = addPkcs7PaddingInPlace(inputData, inputDataLength);
        }

        // NB: We do not use ROUND_TO_PKCS7_PADDED_LEN() here because outputData size is
        // only guaranteed to be padded to PKCS7 length when CIPHER_FLAG_FINISH is used.
        size_t outLen = 0;
        if (psa_cipher_update(&ctx->cipherOp, inputData, inputDataLength, outputData, inputDataLength, &outLen) != PSA_SUCCESS) {
            psa_cipher_abort(&ctx->cipherOp);
            ctx->cipherOpActive = false;
            return false;
        }

        if (flags & CIPHER_FLAG_FINISH) {
            size_t finishLength = 0;

            if (psa_cipher_finish(&ctx->cipherOp, outputData + outLen, ROUND_TO_PKCS7_PADDED_LEN(inputDataLength) - outLen, &finishLength) != PSA_SUCCESS) {
                psa_cipher_abort(&ctx->cipherOp);
                ctx->cipherOpActive = false;
                return false;
            }

            ctx->cipherOpActive = false;
            outLen += finishLength;
        }

        *outputDataLength = (int)outLen;
        return true;
    }
    else {
        LC_ASSERT(false);
        return false;
    }
#else
    LC_ASSERT(keyLength == 16);

    if (algorithm == ALGORITHM_AES_GCM) {
        LC_ASSERT(tag != NULL);
        LC_ASSERT(tagLength > 0);

        if (!ctx->initialized || (flags & CIPHER_FLAG_RESET_IV)) {
            // Perform a full initialization. This codepath also allows
            // us to change the IV length if required.
            if (EVP_EncryptInit_ex(ctx->ctx, EVP_aes_128_gcm(), NULL, NULL, NULL) != 1) {
                return false;
            }

            if (EVP_CIPHER_CTX_ctrl(ctx->ctx, EVP_CTRL_GCM_SET_IVLEN, ivLength, NULL) != 1) {
                return false;
            }

            if (EVP_EncryptInit_ex(ctx->ctx, NULL, NULL, key, iv) != 1) {
                return false;
            }

            ctx->initialized = true;
        }
        else {
            // Calling with cipher == NULL results in a parameter change
            // without requiring a reallocation of the internal cipher ctx.
            if (EVP_EncryptInit_ex(ctx->ctx, NULL, NULL, NULL, iv) != 1) {
                return false;
            }
        }
    }
    else if (algorithm == ALGORITHM_AES_CBC) {
        LC_ASSERT(tag == NULL);
        LC_ASSERT(tagLength == 0);

        if (!ctx->initialized) {
            // Perform a full initialization
            if (EVP_EncryptInit_ex(ctx->ctx, EVP_aes_128_cbc(), NULL, key, iv) != 1) {
                return false;
            }

            ctx->initialized = true;
        }
        else if (flags & CIPHER_FLAG_RESET_IV) {
            // Calling with cipher == NULL results in a parameter change
            // without requiring a reallocation of the internal cipher ctx.
            if (EVP_EncryptInit_ex(ctx->ctx, NULL, NULL, NULL, iv) != 1) {
                return false;
            }
        }

        if (flags & CIPHER_FLAG_PAD_TO_BLOCK_SIZE) {
            inputDataLength = addPkcs7PaddingInPlace(inputData, inputDataLength);
        }
    }
    else {
        LC_ASSERT(false);
        return false;
    }

    if (EVP_EncryptUpdate(ctx->ctx, outputData, outputDataLength, inputData, inputDataLength) != 1) {
        return false;
    }

    if (algorithm == ALGORITHM_AES_GCM) {
        int len;

        // GCM encryption won't ever fill ciphertext here but we have to call it anyway
        if (EVP_EncryptFinal_ex(ctx->ctx, outputData, &len) != 1) {
            return false;
        }
        LC_ASSERT(len == 0);

        if (EVP_CIPHER_CTX_ctrl(ctx->ctx, EVP_CTRL_GCM_GET_TAG, tagLength, tag) != 1) {
            return false;
        }
    }
    else if (flags & CIPHER_FLAG_FINISH) {
        int len;

        if (EVP_EncryptFinal_ex(ctx->ctx, &outputData[*outputDataLength], &len) != 1) {
            return false;
        }

        *outputDataLength += len;
    }

    return true;
#endif
}

static bool isReplayedMessage(PPLT_CRYPTO_CONTEXT ctx, int algorithm, int flags, unsigned char replayWindowIndex, unsigned int sequenceNumber) {
    if (algorithm == ALGORITHM_AES_CBC || (flags & CIPHER_FLAG_NO_REPLAY_CHECK)) {
        return false;
    }

    if (replayWindowIndex >= ctx->replayWindowCount) {
        LC_ASSERT(false);
        return true;
    }

    PREPLAY_WINDOW window = &ctx->replayWindows[replayWindowIndex];
    if (!window->decryptedAuthedMessage) {
        return false;
    }

    uint32_t diff = sequenceNumber - window->lastDecryptedAuthedSeqNum;
    if (diff > 0 && diff < 0x80000000) {
        // Newer sequence number
        return false;
    }

    if (diff == 0) {
        // Duplicate of highest received sequence number
        return true;
    }

    // Packet is older than lastDecryptedAuthedSeqNum
    uint32_t offset = window->lastDecryptedAuthedSeqNum - sequenceNumber;
    if (offset >= REPLAY_WINDOW_SIZE) {
        return true;
    }

    int wordIndex = (int)(offset / 64);
    int bitIndex = (int)(offset % 64);
    return (window->replayWindow[wordIndex] & ((uint64_t)1 << bitIndex)) != 0;
}

static void shiftReplayWindow(PREPLAY_WINDOW window, uint32_t shift) {
    if (shift >= REPLAY_WINDOW_SIZE) {
        memset(window->replayWindow, 0, sizeof(window->replayWindow));
        window->replayWindow[0] = 1;
        return;
    }

    int wordShift = (int)(shift / 64);
    int bitShift = (int)(shift % 64);

    for (int i = REPLAY_WINDOW_WORDS - 1; i >= 0; i--) {
        uint64_t val = 0;
        if (i >= wordShift) {
            val = window->replayWindow[i - wordShift] << bitShift;
            if (bitShift > 0 && i > wordShift) {
                val |= window->replayWindow[i - wordShift - 1] >> (64 - bitShift);
            }
        }
        window->replayWindow[i] = val;
    }

    window->replayWindow[0] |= 1;
}

static void recordSuccessfulAuthenticatedDecryption(PPLT_CRYPTO_CONTEXT ctx, int flags, unsigned char replayWindowIndex, unsigned int sequenceNumber) {
    if (flags & CIPHER_FLAG_NO_REPLAY_CHECK) {
        return;
    }

    if (replayWindowIndex >= ctx->replayWindowCount) {
        LC_ASSERT(false);
        return;
    }

    PREPLAY_WINDOW window = &ctx->replayWindows[replayWindowIndex];
    if (!window->decryptedAuthedMessage) {
        window->decryptedAuthedMessage = true;
        window->lastDecryptedAuthedSeqNum = sequenceNumber;
        memset(window->replayWindow, 0, sizeof(window->replayWindow));
        window->replayWindow[0] = 1;
        return;
    }

    uint32_t diff = sequenceNumber - window->lastDecryptedAuthedSeqNum;
    if (diff > 0 && diff < 0x80000000) {
        shiftReplayWindow(window, diff);
        window->lastDecryptedAuthedSeqNum = sequenceNumber;
    }
    else if (diff >= 0x80000000) {
        uint32_t offset = window->lastDecryptedAuthedSeqNum - sequenceNumber;
        LC_ASSERT(offset < REPLAY_WINDOW_SIZE);
        int wordIndex = (int)(offset / 64);
        int bitIndex = (int)(offset % 64);
        window->replayWindow[wordIndex] |= ((uint64_t)1 << bitIndex);
    }
}

// When CBC is used, outputData buffer must be allocated such that the buffer length is
// at least ROUND_TO_PKCS7_PADDED_LEN(inputDataLength) to allow room for PKCS7 padding.
//
// For GCM, the IV can change from message to message without CIPHER_FLAG_RESET_IV.
// CIPHER_FLAG_RESET_IV is only required for GCM when the IV length changes.
//
// Changing the key between encrypt/decrypt calls on a single context is not supported.
// Using the same crypto context for both encryption and decryption is not supported.
bool PltDecryptMessage(PPLT_CRYPTO_CONTEXT ctx, int algorithm, int flags,
                       unsigned char replayWindowIndex,
                       unsigned int sequenceNumber,
                       unsigned char* key, int keyLength,
                       unsigned char* iv, int ivLength,
                       unsigned char* tag, int tagLength,
                       unsigned char* inputData, int inputDataLength,
                       unsigned char* outputData, int* outputDataLength) {
    if (isReplayedMessage(ctx, algorithm, flags, replayWindowIndex, sequenceNumber)) {
        return false;
    }

#ifdef USE_PSA_CRYPTO
    if (algorithm == ALGORITHM_AES_GCM) {
        LC_ASSERT(tag != NULL);
        LC_ASSERT(tagLength > 0);

        if (!ctx->initialized) {
            if (!ensurePsaCryptoInit()) {
                return false;
            }

            psa_key_attributes_t attributes = PSA_KEY_ATTRIBUTES_INIT;
            psa_set_key_type(&attributes, PSA_KEY_TYPE_AES);
            psa_set_key_bits(&attributes, keyLength * 8);
            psa_set_key_usage_flags(&attributes, PSA_KEY_USAGE_DECRYPT);
            psa_set_key_algorithm(&attributes, PSA_ALG_GCM);

            if (psa_import_key(&attributes, key, keyLength, &ctx->key) != PSA_SUCCESS) {
                psa_reset_key_attributes(&attributes);
                return false;
            }

            psa_reset_key_attributes(&attributes);
            ctx->initialized = true;
        }

        psa_aead_operation_t aeadOp = PSA_AEAD_OPERATION_INIT;
        if (psa_aead_decrypt_setup(&aeadOp, ctx->key, PSA_ALG_GCM) != PSA_SUCCESS) {
            return false;
        }

        if (psa_aead_set_lengths(&aeadOp, 0, inputDataLength) != PSA_SUCCESS) {
            psa_aead_abort(&aeadOp);
            return false;
        }

        if (psa_aead_set_nonce(&aeadOp, iv, ivLength) != PSA_SUCCESS) {
            psa_aead_abort(&aeadOp);
            return false;
        }

        size_t outLen = 0;
        if (psa_aead_update(&aeadOp, inputData, inputDataLength, outputData, inputDataLength, &outLen) != PSA_SUCCESS) {
            psa_aead_abort(&aeadOp);
            return false;
        }

        size_t verifyLen = 0;
        if (psa_aead_verify(&aeadOp, outputData + outLen, inputDataLength - outLen, &verifyLen, tag, tagLength) != PSA_SUCCESS) {
            psa_aead_abort(&aeadOp);
            return false;
        }

        recordSuccessfulAuthenticatedDecryption(ctx, flags, replayWindowIndex, sequenceNumber);
        *outputDataLength = (int)(outLen + verifyLen);
        return true;
    }
    else if (algorithm == ALGORITHM_AES_CBC) {
        LC_ASSERT(tag == NULL);
        LC_ASSERT(tagLength == 0);

        if (!ctx->initialized) {
            if (!ensurePsaCryptoInit()) {
                return false;
            }

            psa_key_attributes_t attributes = PSA_KEY_ATTRIBUTES_INIT;
            psa_set_key_type(&attributes, PSA_KEY_TYPE_AES);
            psa_set_key_bits(&attributes, keyLength * 8);
            psa_set_key_usage_flags(&attributes, PSA_KEY_USAGE_DECRYPT);
            psa_set_key_algorithm(&attributes, PSA_ALG_CBC_PKCS7);

            if (psa_import_key(&attributes, key, keyLength, &ctx->key) != PSA_SUCCESS) {
                psa_reset_key_attributes(&attributes);
                return false;
            }

            psa_reset_key_attributes(&attributes);
            ctx->initialized = true;
        }

        if (!ctx->cipherOpActive || (flags & CIPHER_FLAG_RESET_IV)) {
            if (ctx->cipherOpActive) {
                psa_cipher_abort(&ctx->cipherOp);
                ctx->cipherOpActive = false;
            }

            if (psa_cipher_decrypt_setup(&ctx->cipherOp, ctx->key, PSA_ALG_CBC_PKCS7) != PSA_SUCCESS) {
                return false;
            }

            if (psa_cipher_set_iv(&ctx->cipherOp, iv, ivLength) != PSA_SUCCESS) {
                psa_cipher_abort(&ctx->cipherOp);
                return false;
            }

            ctx->cipherOpActive = true;
        }

        size_t outBufferSize = ROUND_TO_PKCS7_PADDED_LEN(inputDataLength);
        size_t outLen = 0;
        if (psa_cipher_update(&ctx->cipherOp, inputData, inputDataLength, outputData, outBufferSize, &outLen) != PSA_SUCCESS) {
            psa_cipher_abort(&ctx->cipherOp);
            ctx->cipherOpActive = false;
            return false;
        }

        if (flags & CIPHER_FLAG_FINISH) {
            size_t finishLength = 0;

            if (psa_cipher_finish(&ctx->cipherOp, outputData + outLen, outBufferSize - outLen, &finishLength) != PSA_SUCCESS) {
                psa_cipher_abort(&ctx->cipherOp);
                ctx->cipherOpActive = false;
                return false;
            }

            ctx->cipherOpActive = false;
            outLen += finishLength;
        }

        *outputDataLength = (int)outLen;
        return true;
    }
    else {
        LC_ASSERT(false);
        return false;
    }
#else
    LC_ASSERT(keyLength == 16);

    if (algorithm == ALGORITHM_AES_GCM) {
        LC_ASSERT(tag != NULL);
        LC_ASSERT(tagLength > 0);

        if (!ctx->initialized || (flags & CIPHER_FLAG_RESET_IV)) {
            // Perform a full initialization. This codepath also allows
            // us to change the IV length if required.
            if (EVP_DecryptInit_ex(ctx->ctx, EVP_aes_128_gcm(), NULL, NULL, NULL) != 1) {
                return false;
            }

            if (EVP_CIPHER_CTX_ctrl(ctx->ctx, EVP_CTRL_GCM_SET_IVLEN, ivLength, NULL) != 1) {
                return false;
            }

            if (EVP_DecryptInit_ex(ctx->ctx, NULL, NULL, key, iv) != 1) {
                return false;
            }

            ctx->initialized = true;
        }
        else {
            // Calling with cipher == NULL results in a parameter change
            // without requiring a reallocation of the internal cipher ctx.
            if (EVP_DecryptInit_ex(ctx->ctx, NULL, NULL, NULL, iv) != 1) {
                return false;
            }
        }
    }
    else if (algorithm == ALGORITHM_AES_CBC) {
        LC_ASSERT(tag == NULL);
        LC_ASSERT(tagLength == 0);

        if (!ctx->initialized) {
            // Perform a full initialization
            if (EVP_DecryptInit_ex(ctx->ctx, EVP_aes_128_cbc(), NULL, key, iv) != 1) {
                return false;
            }

            ctx->initialized = true;
        }
        else if (flags & CIPHER_FLAG_RESET_IV) {
            // Calling with cipher == NULL results in a parameter change
            // without requiring a reallocation of the internal cipher ctx.
            if (EVP_DecryptInit_ex(ctx->ctx, NULL, NULL, NULL, iv) != 1) {
                return false;
            }
        }
    }
    else {
        LC_ASSERT(false);
        return false;
    }

    if (EVP_DecryptUpdate(ctx->ctx, outputData, outputDataLength, inputData, inputDataLength) != 1) {
        return false;
    }

    if (algorithm == ALGORITHM_AES_GCM) {
        int len;

        // Set the GCM tag before calling EVP_DecryptFinal_ex()
        if (EVP_CIPHER_CTX_ctrl(ctx->ctx, EVP_CTRL_GCM_SET_TAG, tagLength, tag) != 1) {
            return false;
        }

        // GCM will never have additional plaintext here, but we need to call it to
        // ensure that the GCM authentication tag is correct for this data.
        if (EVP_DecryptFinal_ex(ctx->ctx, outputData, &len) != 1) {
            return false;
        }
        LC_ASSERT(len == 0);

        recordSuccessfulAuthenticatedDecryption(ctx, flags, replayWindowIndex, sequenceNumber);
    }
    else if (flags & CIPHER_FLAG_FINISH) {
        int len;

        if (EVP_DecryptFinal_ex(ctx->ctx, &outputData[*outputDataLength], &len) != 1) {
            return false;
        }

        *outputDataLength += len;
    }

    return true;
#endif
}

PPLT_CRYPTO_CONTEXT PltCreateCryptoContext(unsigned char replayWindowCount) {
    PPLT_CRYPTO_CONTEXT ctx = calloc(1, sizeof(*ctx) + (replayWindowCount * sizeof(REPLAY_WINDOW)));
    if (!ctx) {
        return NULL;
    }

    ctx->replayWindowCount = replayWindowCount;

#ifdef USE_PSA_CRYPTO
    ctx->key = PSA_KEY_ID_NULL;
    ctx->cipherOp = psa_cipher_operation_init();
    ctx->cipherOpActive = false;
#else
    ctx->ctx = EVP_CIPHER_CTX_new();
    if (!ctx->ctx) {
        free(ctx);
        return NULL;
    }
#endif

    return ctx;
}

void PltDestroyCryptoContext(PPLT_CRYPTO_CONTEXT ctx) {
    if (!ctx) {
        return;
    }

#ifdef USE_PSA_CRYPTO
    if (ctx->cipherOpActive) {
        psa_cipher_abort(&ctx->cipherOp);
    }

    if (ctx->initialized) {
        psa_destroy_key(ctx->key);
    }
#else
    EVP_CIPHER_CTX_free(ctx->ctx);
#endif
    free(ctx);
}

bool PltGenerateRandomData(unsigned char* data, int length) {
    if (length == 0) {
        return true;
    }
    if (data == NULL || length < 0) {
        return false;
    }

#ifdef USE_PSA_CRYPTO
    if (!ensurePsaCryptoInit()) {
        Limelog("Initializing PSA crypto failed!\n");
        LC_ASSERT(false);
        return false;
    }

    if (psa_generate_random(data, length) != PSA_SUCCESS) {
        Limelog("Generating random data failed!\n");
        LC_ASSERT(false);
        return false;
    }
#else
    if (RAND_bytes(data, length) != 1) {
        Limelog("Generating random data failed!\n");
        LC_ASSERT(false);
        return false;
    }
#endif

    return true;
}

void PltSecureZero(void* ptr, size_t len) {
    if (ptr == NULL || len == 0) {
        return;
    }

#ifdef USE_PSA_CRYPTO
    volatile unsigned char* p = (volatile unsigned char*)ptr;
    while (len-- > 0) {
        *p++ = 0;
    }
#else
    OPENSSL_cleanse(ptr, len);
#endif
}

#ifdef USE_PSA_CRYPTO

bool PltHashData(int algorithm, const unsigned char* inputData, size_t inputDataLength,
                 unsigned char* outputHash, size_t* outputHashLength) {
    (void)algorithm;
    (void)inputData;
    (void)inputDataLength;
    (void)outputHash;
    (void)outputHashLength;
    return false;
}

bool PltEncryptAesEcb(const unsigned char* key, int keyLength,
                      const unsigned char* inputData, size_t inputDataLength,
                      unsigned char* outputData, size_t* outputDataLength) {
    (void)key;
    (void)keyLength;
    (void)inputData;
    (void)inputDataLength;
    (void)outputData;
    (void)outputDataLength;
    return false;
}

bool PltDecryptAesEcb(const unsigned char* key, int keyLength,
                      const unsigned char* inputData, size_t inputDataLength,
                      unsigned char* outputData, size_t* outputDataLength) {
    (void)key;
    (void)keyLength;
    (void)inputData;
    (void)inputDataLength;
    (void)outputData;
    (void)outputDataLength;
    return false;
}

PPLT_CERT PltParsePemCertificate(const char* certPem, size_t certPemLength) {
    (void)certPem;
    (void)certPemLength;
    return NULL;
}

void PltFreeCertificate(PPLT_CERT cert) {
    (void)cert;
}

bool PltGetCertSignature(PPLT_CERT cert, unsigned char** signature, size_t* signatureLength) {
    (void)cert;
    (void)signature;
    (void)signatureLength;
    return false;
}

PPLT_PRIVATE_KEY PltParsePemPrivateKey(const char* keyPem, size_t keyPemLength) {
    (void)keyPem;
    (void)keyPemLength;
    return NULL;
}

void PltFreePrivateKey(PPLT_PRIVATE_KEY key) {
    (void)key;
}

bool PltSignData(PPLT_PRIVATE_KEY key,
                 const unsigned char* data, size_t dataLength,
                 unsigned char** signature, size_t* signatureLength) {
    (void)key;
    (void)data;
    (void)dataLength;
    (void)signature;
    (void)signatureLength;
    return false;
}

bool PltVerifySignature(PPLT_CERT cert,
                        const unsigned char* data, size_t dataLength,
                        const unsigned char* signature, size_t signatureLength) {
    (void)cert;
    (void)data;
    (void)dataLength;
    (void)signature;
    (void)signatureLength;
    return false;
}

PPLT_PRIVATE_KEY PltGenerateRsaPrivateKey(int bits) {
    (void)bits;
    return NULL;
}

PPLT_PRIVATE_KEY PltGenerateEcPrivateKey(const char* curve) {
    (void)curve;
    return NULL;
}

PPLT_PRIVATE_KEY PltGenerateCustomPrivateKey(const char* algorithm) {
    (void)algorithm;
    return NULL;
}

bool PltGenerateSelfSignedCertAndKeyPem(PPLT_PRIVATE_KEY key,
                                        const char* commonName,
                                        uint32_t validityDays,
                                        char** certPem,
                                        char** keyPem) {
    (void)key;
    (void)commonName;
    (void)validityDays;
    (void)certPem;
    (void)keyPem;
    return false;
}

int PltProbeServerTlsIdentity(SOCKET sock,
                              const char* sniHost,
                              const char* verifyHost,
                              bool verifyHostIsIp,
                              const char* clientCertPem,
                              const char* clientKeyPem,
                              uint32_t timeoutMs,
                              bool* isSelfSigned,
                              unsigned char* spkiSha256,
                              size_t* spkiSha256Length,
                              char** peerCertChainPem) {
    (void)sock;
    (void)sniHost;
    (void)verifyHost;
    (void)verifyHostIsIp;
    (void)clientCertPem;
    (void)clientKeyPem;
    (void)timeoutMs;
    (void)isSelfSigned;
    (void)spkiSha256;
    (void)spkiSha256Length;
    (void)peerCertChainPem;
    return PLT_TLS_PROBE_UNSUPPORTED;
}

int PltInspectCertChainPem(const char* certChainPem,
                           size_t certChainPemLength,
                           const char* verifyHost,
                           bool verifyHostIsIp,
                           bool* isSelfSigned,
                           unsigned char* spkiSha256,
                           size_t* spkiSha256Length,
                           char** normalizedCertChainPem) {
    (void)certChainPem;
    (void)certChainPemLength;
    (void)verifyHost;
    (void)verifyHostIsIp;
    (void)isSelfSigned;
    (void)spkiSha256;
    (void)spkiSha256Length;
    (void)normalizedCertChainPem;
    return PLT_TLS_PROBE_UNSUPPORTED;
}

#else /* OpenSSL */

struct _PLT_CERT {
    X509* x509;
};

struct _PLT_PRIVATE_KEY {
    EVP_PKEY* pkey;
};

#if (OPENSSL_VERSION_NUMBER < 0x10100000L)
#define EVP_MD_CTX_new() EVP_MD_CTX_create()
#define EVP_MD_CTX_free(ctx) EVP_MD_CTX_destroy((ctx))
#define X509_getm_notBefore(x) X509_get_notBefore((x))
#define X509_getm_notAfter(x) X509_get_notAfter((x))
#define ASN1_STRING_get0_data(x) ASN1_STRING_data((ASN1_STRING*)(x))

static inline void X509_get0_signature(const ASN1_BIT_STRING** psig, const X509_ALGOR** palg, const X509* x) {
    if (psig != NULL) {
        *psig = x->signature;
    }
    if (palg != NULL) {
        *palg = x->sig_alg;
    }
}
#endif

#if (OPENSSL_VERSION_NUMBER < 0x10101000L)
#define EVP_DigestVerify(ctx, sigret, siglen, tbs, tbslen) \
    (EVP_DigestVerifyUpdate((ctx), (tbs), (tbslen)) > 0 ? \
     EVP_DigestVerifyFinal((ctx), (unsigned char*)(sigret), (siglen)) : -1)
#define EVP_DigestSign(ctx, sigret, siglen, tbs, tbslen) \
    (((sigret) == NULL || EVP_DigestSignUpdate((ctx), (tbs), (tbslen)) > 0) ? \
     EVP_DigestSignFinal((ctx), (sigret), (siglen)) : 0)
#endif

#if (OPENSSL_VERSION_NUMBER < 0x30000000L)
#define EVP_MD_get_size(md) EVP_MD_size((md))
#define EVP_PKEY_get_bits(pkey) EVP_PKEY_bits((pkey))

static inline EVP_PKEY* EVP_RSA_gen(int bits) {
    EVP_PKEY_CTX* ctx = EVP_PKEY_CTX_new_id(EVP_PKEY_RSA, NULL);
    EVP_PKEY* pk = NULL;

    if (ctx == NULL) {
        return NULL;
    }

    if (EVP_PKEY_keygen_init(ctx) <= 0 ||
        EVP_PKEY_CTX_set_rsa_keygen_bits(ctx, bits) <= 0 ||
        EVP_PKEY_keygen(ctx, &pk) <= 0) {
        EVP_PKEY_free(pk);
        pk = NULL;
    }

    EVP_PKEY_CTX_free(ctx);
    return pk;
}

#if (OPENSSL_VERSION_NUMBER >= 0x10100000L) && !defined(OPENSSL_NO_EC)
static inline EVP_PKEY* EVP_EC_gen(const char* curve) {
    EVP_PKEY_CTX* ctx = EVP_PKEY_CTX_new_id(EVP_PKEY_EC, NULL);
    EVP_PKEY* pk = NULL;

    if (ctx == NULL) {
        return NULL;
    }

    if (EVP_PKEY_keygen_init(ctx) <= 0 ||
        EVP_PKEY_CTX_ctrl_str(ctx, "ec_paramgen_curve", curve) <= 0 ||
        EVP_PKEY_CTX_set_ec_param_enc(ctx, OPENSSL_EC_NAMED_CURVE) <= 0 ||
        EVP_PKEY_keygen(ctx, &pk) <= 0) {
        EVP_PKEY_free(pk);
        pk = NULL;
    }

    EVP_PKEY_CTX_free(ctx);
    return pk;
}
#endif
#endif

#if (OPENSSL_VERSION_NUMBER < 0x40100000L)
#define ASN1_STRING_get_length(x) ASN1_STRING_length((x))
#endif

static BIO* createBioFromBuffer(const char* data, size_t len) {
#if (OPENSSL_VERSION_NUMBER < 0x10100000L)
    return BIO_new_mem_buf((void*)data, (int)len);
#else
    return BIO_new_mem_buf(data, (int)len);
#endif
}

static const EVP_MD* getDigestForKey(EVP_PKEY* pkey) {
    const EVP_MD* md = NULL;
    int ret = 0;

#if (OPENSSL_VERSION_NUMBER >= 0x30000000L)
    char defaultMdName[64] = { 0 };
    ret = EVP_PKEY_get_default_digest_name(pkey, defaultMdName, sizeof(defaultMdName));
    if (ret == 2 && strcmp(defaultMdName, "UNDEF") == 0) {
        return NULL;
    }
    if (ret > 0) {
        md = EVP_get_digestbyname(defaultMdName);
    }
#else
    int mdNid = NID_undef;
    ret = EVP_PKEY_get_default_digest_nid(pkey, &mdNid);
    if (ret == 2 && mdNid == NID_undef) {
        return NULL;
    }
    if (ret > 0 && mdNid != NID_undef) {
        md = EVP_get_digestbynid(mdNid);
    }
#endif

    // Honor mandatory default digests
    if (ret == 2 && md != NULL) {
        return md;
    }

    // Match ECDSA digest strength to curve size (OpenSSL defaults all EC curves to SHA-256)
#if (OPENSSL_VERSION_NUMBER >= 0x30000000L)
    if (EVP_PKEY_is_a(pkey, "EC")) {
#else
    if (EVP_PKEY_base_id(pkey) == EVP_PKEY_EC) {
#endif
        int bits = EVP_PKEY_get_bits(pkey);
        if (bits > 384) {
            return EVP_sha512();
        }
        else if (bits > 256) {
            return EVP_sha384();
        }
        else {
            return EVP_sha256();
        }
    }

    // Enforce >= 256-bit digest (OpenSSL 1.0.x defaults RSA to SHA-1)
    if (md != NULL && EVP_MD_get_size(md) >= 32) {
        return md;
    }

    return EVP_sha256();
}

bool PltHashData(int algorithm, const unsigned char* inputData, size_t inputDataLength,
                 unsigned char* outputHash, size_t* outputHashLength) {
    const EVP_MD* md;
    unsigned int outLen = 0;

    LC_ASSERT(inputData != NULL || inputDataLength == 0);
    LC_ASSERT(outputHash != NULL);
    LC_ASSERT(outputHashLength != NULL);

    switch (algorithm) {
    case HASH_ALGORITHM_SHA256:
        md = EVP_sha256();
        break;
    default:
        LC_ASSERT(false);
        return false;
    }

    if (EVP_Digest(inputData, inputDataLength, outputHash, &outLen, md, NULL) != 1) {
        return false;
    }

    *outputHashLength = (size_t)outLen;
    return true;
}

static bool aesEcbCrypt(bool encrypt, const unsigned char* key, int keyLength,
                        const unsigned char* inputData, size_t inputDataLength,
                        unsigned char* outputData, size_t* outputDataLength) {
    EVP_CIPHER_CTX* cipher;
    int outLen = 0;
    int finalLen = 0;
    int ok;

    LC_ASSERT(key != NULL);
    LC_ASSERT(keyLength == 16);
    LC_ASSERT(inputData != NULL);
    LC_ASSERT(inputDataLength > 0 && (inputDataLength % 16) == 0);
    LC_ASSERT(inputDataLength <= (size_t)INT_MAX);
    LC_ASSERT(outputData != NULL);
    LC_ASSERT(outputDataLength != NULL);
    (void)keyLength;

    if (inputDataLength == 0 || (inputDataLength % 16) != 0 || inputDataLength > (size_t)INT_MAX) {
        return false;
    }

    cipher = EVP_CIPHER_CTX_new();
    if (cipher == NULL) {
        return false;
    }

    ok = encrypt ? EVP_EncryptInit_ex(cipher, EVP_aes_128_ecb(), NULL, key, NULL)
                 : EVP_DecryptInit_ex(cipher, EVP_aes_128_ecb(), NULL, key, NULL);
    if (ok != 1) {
        EVP_CIPHER_CTX_free(cipher);
        return false;
    }

    EVP_CIPHER_CTX_set_padding(cipher, 0);

    ok = encrypt ? EVP_EncryptUpdate(cipher, outputData, &outLen, inputData, (int)inputDataLength)
                 : EVP_DecryptUpdate(cipher, outputData, &outLen, inputData, (int)inputDataLength);
    if (ok != 1) {
        EVP_CIPHER_CTX_free(cipher);
        return false;
    }

    ok = encrypt ? EVP_EncryptFinal_ex(cipher, outputData + outLen, &finalLen)
                 : EVP_DecryptFinal_ex(cipher, outputData + outLen, &finalLen);
    EVP_CIPHER_CTX_free(cipher);
    if (ok != 1 || outLen + finalLen != (int)inputDataLength) {
        return false;
    }

    *outputDataLength = (size_t)(outLen + finalLen);
    return true;
}

bool PltEncryptAesEcb(const unsigned char* key, int keyLength,
                      const unsigned char* inputData, size_t inputDataLength,
                      unsigned char* outputData, size_t* outputDataLength) {
    return aesEcbCrypt(true, key, keyLength, inputData, inputDataLength, outputData, outputDataLength);
}

bool PltDecryptAesEcb(const unsigned char* key, int keyLength,
                      const unsigned char* inputData, size_t inputDataLength,
                      unsigned char* outputData, size_t* outputDataLength) {
    return aesEcbCrypt(false, key, keyLength, inputData, inputDataLength, outputData, outputDataLength);
}

PPLT_CERT PltParsePemCertificate(const char* certPem, size_t certPemLength) {
    BIO* bio;
    X509* x509;
    PPLT_CERT cert;

    LC_ASSERT(certPem != NULL);
    LC_ASSERT(certPemLength > 0);
    LC_ASSERT(certPemLength <= (size_t)INT_MAX);

    if (certPem == NULL || certPemLength == 0 || certPemLength > (size_t)INT_MAX) {
        return NULL;
    }

    bio = createBioFromBuffer(certPem, certPemLength);
    if (bio == NULL) {
        return NULL;
    }

    x509 = PEM_read_bio_X509(bio, NULL, NULL, NULL);
    BIO_free_all(bio);
    if (x509 == NULL) {
        return NULL;
    }

    cert = malloc(sizeof(*cert));
    if (cert == NULL) {
        X509_free(x509);
        return NULL;
    }

    cert->x509 = x509;
    return cert;
}

void PltFreeCertificate(PPLT_CERT cert) {
    if (cert == NULL) {
        return;
    }

    X509_free(cert->x509);
    free(cert);
}

bool PltGetCertSignature(PPLT_CERT cert, unsigned char** signature, size_t* signatureLength) {
    const ASN1_BIT_STRING* asnSignature = NULL;
    int len;
    unsigned char* copy;

    LC_ASSERT(cert != NULL);
    LC_ASSERT(signature != NULL);
    LC_ASSERT(signatureLength != NULL);

    X509_get0_signature(&asnSignature, NULL, cert->x509);
    if (asnSignature == NULL) {
        return false;
    }

    len = ASN1_STRING_get_length(asnSignature);
    if (len <= 0) {
        return false;
    }

    copy = malloc((size_t)len);
    if (copy == NULL) {
        return false;
    }

    memcpy(copy, ASN1_STRING_get0_data(asnSignature), (size_t)len);
    *signature = copy;
    *signatureLength = (size_t)len;
    return true;
}

static PPLT_PRIVATE_KEY wrapEvpPrivateKey(EVP_PKEY* pkey) {
    PPLT_PRIVATE_KEY key;

    if (pkey == NULL) {
        return NULL;
    }

    key = malloc(sizeof(*key));
    if (key == NULL) {
        EVP_PKEY_free(pkey);
        return NULL;
    }

    key->pkey = pkey;
    return key;
}

PPLT_PRIVATE_KEY PltParsePemPrivateKey(const char* keyPem, size_t keyPemLength) {
    BIO* bio;
    EVP_PKEY* pkey;

    LC_ASSERT(keyPem != NULL);
    LC_ASSERT(keyPemLength > 0);
    LC_ASSERT(keyPemLength <= (size_t)INT_MAX);

    if (keyPem == NULL || keyPemLength == 0 || keyPemLength > (size_t)INT_MAX) {
        return NULL;
    }

    bio = createBioFromBuffer(keyPem, keyPemLength);
    if (bio == NULL) {
        return NULL;
    }

    pkey = PEM_read_bio_PrivateKey(bio, NULL, NULL, NULL);
    BIO_free_all(bio);
    return wrapEvpPrivateKey(pkey);
}

void PltFreePrivateKey(PPLT_PRIVATE_KEY key) {
    if (key == NULL) {
        return;
    }

    EVP_PKEY_free(key->pkey);
    free(key);
}

PPLT_PRIVATE_KEY PltGenerateRsaPrivateKey(int bits) {
    if (bits <= 0) {
        return NULL;
    }

    return wrapEvpPrivateKey(EVP_RSA_gen(bits));
}

PPLT_PRIVATE_KEY PltGenerateEcPrivateKey(const char* curve) {
    if (curve == NULL || curve[0] == '\0') {
        return NULL;
    }

#if (OPENSSL_VERSION_NUMBER >= 0x10100000L) && !defined(OPENSSL_NO_EC)
    return wrapEvpPrivateKey(EVP_EC_gen(curve));
#else
    Limelog("Custom client key algorithm EC requires OpenSSL 1.1+\n");
    return NULL;
#endif
}

PPLT_PRIVATE_KEY PltGenerateCustomPrivateKey(const char* algorithm) {
    if (algorithm == NULL || algorithm[0] == '\0') {
        return NULL;
    }

#if (OPENSSL_VERSION_NUMBER >= 0x30000000L)
    // "RSA" and "EC" require extra variadic arguments in EVP_PKEY_Q_keygen()
    if (OPENSSL_strcasecmp(algorithm, "RSA") == 0 ||
        OPENSSL_strcasecmp(algorithm, "EC") == 0) {
        return NULL;
    }

    return wrapEvpPrivateKey(EVP_PKEY_Q_keygen(NULL, NULL, algorithm));
#else
    Limelog("Custom client key algorithm %s requires OpenSSL 3.0+\n", algorithm);
    return NULL;
#endif
}

static char* copyBioToString(BIO* bio) {
    BUF_MEM* mem = NULL;
    char* str;

    if (BIO_get_mem_ptr(bio, &mem) <= 0 || mem == NULL || mem->length == 0 || mem->length >= SIZE_MAX) {
        return NULL;
    }

    str = malloc(mem->length + 1);
    if (str == NULL) {
        return NULL;
    }

    memcpy(str, mem->data, mem->length);
    str[mem->length] = '\0';
    return str;
}

#define CERT_SERIAL_BYTES 20
#define CERT_NOT_BEFORE_BACKDATE_DAYS 2

static bool setRandomCertSerial(X509* cert) {
    unsigned char serialBytes[CERT_SERIAL_BYTES];
    BIGNUM* bn;
    bool ok;

    if (!PltGenerateRandomData(serialBytes, sizeof(serialBytes))) {
        return false;
    }

    // RFC 5280 4.1.2.2: serial number must be positive
    serialBytes[0] = (unsigned char)((serialBytes[0] & 0x7F) | 0x40);

    bn = BN_bin2bn(serialBytes, sizeof(serialBytes), NULL);
    if (bn == NULL) {
        return false;
    }

    ok = (BN_to_ASN1_INTEGER(bn, X509_get_serialNumber(cert)) != NULL);
    BN_free(bn);
    return ok;
}

static bool addCertExtension(X509* cert, X509V3_CTX* ctx, int nid, const char* value) {
    X509_EXTENSION* ext;
    int added;

#if (OPENSSL_VERSION_NUMBER < 0x10100000L)
    ext = X509V3_EXT_nconf_nid(NULL, ctx, nid, (char*)value);
#else
    ext = X509V3_EXT_nconf_nid(NULL, ctx, nid, value);
#endif
    if (ext == NULL) {
        return false;
    }

    added = X509_add_ext(cert, ext, -1);
    X509_EXTENSION_free(ext);
    return added == 1;
}

static bool writePrivateKeyPem(BIO* biokey, EVP_PKEY* pkey) {
#if defined(OSSL_PKEY_PARAM_OUTPUT_FORMATS)
    OSSL_ENCODER_CTX* ectx = OSSL_ENCODER_CTX_new_for_pkey(
        pkey, EVP_PKEY_KEYPAIR, "PEM", "PrivateKeyInfo", NULL);
    if (ectx != NULL) {
        OSSL_PARAM params[] = {
            OSSL_PARAM_construct_utf8_string(OSSL_PKEY_PARAM_OUTPUT_FORMATS, "seed-only", 0),
            OSSL_PARAM_construct_end()
        };

        if (OSSL_ENCODER_CTX_set_params(ectx, params) == 1) {
            bool ok = OSSL_ENCODER_to_bio(ectx, biokey) == 1;
            OSSL_ENCODER_CTX_free(ectx);
            return ok;
        }

        OSSL_ENCODER_CTX_free(ectx);
    }
#endif

    return PEM_write_bio_PrivateKey(biokey, pkey, NULL, NULL, 0, NULL, NULL) == 1;
}

bool PltGenerateSelfSignedCertAndKeyPem(PPLT_PRIVATE_KEY key,
                                        const char* commonName,
                                        uint32_t validityDays,
                                        char** certPem,
                                        char** keyPem) {
    X509* cert = NULL;
    X509_NAME* name = NULL;
    X509V3_CTX extCtx;
    BIO* biokey = NULL;
    BIO* biocert = NULL;
    char* outCertPem = NULL;
    char* outKeyPem = NULL;
    time_t now;
    bool success = false;

    LC_ASSERT(key != NULL);
    LC_ASSERT(commonName != NULL && commonName[0] != '\0');
    LC_ASSERT(validityDays > 0 && validityDays <= (uint32_t)(INT_MAX - CERT_NOT_BEFORE_BACKDATE_DAYS));
    LC_ASSERT(certPem != NULL);
    LC_ASSERT(keyPem != NULL);

    *certPem = NULL;
    *keyPem = NULL;

    now = time(NULL);
    if (now == (time_t)-1) {
        return false;
    }

    cert = X509_new();
    if (cert == NULL) {
        goto cleanup;
    }

    if (X509_set_version(cert, 2) != 1 ||
        !setRandomCertSerial(cert) ||
        ASN1_TIME_adj(X509_getm_notBefore(cert), now, -CERT_NOT_BEFORE_BACKDATE_DAYS, 0) == NULL ||
        ASN1_TIME_adj(X509_getm_notAfter(cert), now, (int)validityDays, 0) == NULL ||
        X509_set_pubkey(cert, key->pkey) != 1) {
        goto cleanup;
    }

    name = X509_NAME_new();
    if (name == NULL) {
        goto cleanup;
    }

    if (X509_NAME_add_entry_by_txt(name, "CN", MBSTRING_UTF8,
                                   (const unsigned char*)commonName, -1, -1, 0) != 1 ||
        X509_set_subject_name(cert, name) != 1 ||
        X509_set_issuer_name(cert, name) != 1) {
        goto cleanup;
    }

    X509V3_set_ctx(&extCtx, cert, cert, NULL, NULL, 0);
    X509V3_set_nconf(&extCtx, NULL);

    if (!addCertExtension(cert, &extCtx, NID_basic_constraints, "critical,CA:FALSE") ||
        !addCertExtension(cert, &extCtx, NID_key_usage, "critical,digitalSignature") ||
        !addCertExtension(cert, &extCtx, NID_ext_key_usage, "clientAuth") ||
        !addCertExtension(cert, &extCtx, NID_subject_key_identifier, "hash") ||
        !addCertExtension(cert, &extCtx, NID_authority_key_identifier, "keyid:always")) {
        goto cleanup;
    }

    if (X509_sign(cert, key->pkey, getDigestForKey(key->pkey)) <= 0) {
        goto cleanup;
    }

    biokey = BIO_new(BIO_s_mem());
    biocert = BIO_new(BIO_s_mem());
    if (biokey == NULL || biocert == NULL) {
        goto cleanup;
    }

    if (!writePrivateKeyPem(biokey, key->pkey) ||
        PEM_write_bio_X509(biocert, cert) != 1) {
        goto cleanup;
    }

    outKeyPem = copyBioToString(biokey);
    outCertPem = copyBioToString(biocert);
    if (outKeyPem == NULL || outCertPem == NULL) {
        goto cleanup;
    }

    *certPem = outCertPem;
    *keyPem = outKeyPem;
    outCertPem = NULL;
    outKeyPem = NULL;
    success = true;

cleanup:
    if (biokey != NULL) {
        BUF_MEM* keyMem = NULL;
        if (BIO_get_mem_ptr(biokey, &keyMem) > 0 && keyMem != NULL &&
            keyMem->data != NULL && keyMem->length > 0) {
            PltSecureZero(keyMem->data, keyMem->length);
        }
        BIO_free(biokey);
    }
    BIO_free(biocert);
    X509_NAME_free(name);
    X509_free(cert);
    free(outCertPem);
    if (outKeyPem != NULL) {
        PltSecureZero(outKeyPem, strlen(outKeyPem));
        free(outKeyPem);
    }
    return success;
}

bool PltSignData(PPLT_PRIVATE_KEY key,
                 const unsigned char* data, size_t dataLength,
                 unsigned char** signature, size_t* signatureLength) {
    EVP_MD_CTX* ctx;
    size_t sigLen = 0;
    unsigned char* sigBuf;

    LC_ASSERT(key != NULL);
    LC_ASSERT(data != NULL || dataLength == 0);
    LC_ASSERT(signature != NULL);
    LC_ASSERT(signatureLength != NULL);

    ctx = EVP_MD_CTX_new();
    if (ctx == NULL) {
        return false;
    }

    if (EVP_DigestSignInit(ctx, NULL, getDigestForKey(key->pkey), NULL, key->pkey) <= 0) {
        EVP_MD_CTX_free(ctx);
        return false;
    }

    if (EVP_DigestSign(ctx, NULL, &sigLen, data, dataLength) <= 0 || sigLen == 0) {
        EVP_MD_CTX_free(ctx);
        return false;
    }

    sigBuf = malloc(sigLen);
    if (sigBuf == NULL) {
        EVP_MD_CTX_free(ctx);
        return false;
    }

    if (EVP_DigestSign(ctx, sigBuf, &sigLen, data, dataLength) <= 0 || sigLen == 0) {
        free(sigBuf);
        EVP_MD_CTX_free(ctx);
        return false;
    }

    EVP_MD_CTX_free(ctx);
    *signature = sigBuf;
    *signatureLength = sigLen;
    return true;
}

static bool verifySignatureWithDigest(EVP_PKEY* pubKey,
                                      const EVP_MD* md,
                                      const unsigned char* data,
                                      size_t dataLength,
                                      const unsigned char* signature,
                                      size_t signatureLength) {
    EVP_MD_CTX* mdctx = EVP_MD_CTX_new();
    int result;

    if (mdctx == NULL) {
        return false;
    }

    result = EVP_DigestVerifyInit(mdctx, NULL, md, NULL, pubKey);
    if (result > 0) {
        result = EVP_DigestVerify(mdctx, signature, signatureLength, data, dataLength);
    }

    EVP_MD_CTX_free(mdctx);
    return result > 0;
}

bool PltVerifySignature(PPLT_CERT cert,
                        const unsigned char* data, size_t dataLength,
                        const unsigned char* signature, size_t signatureLength) {
    EVP_PKEY* pubKey;
    const EVP_MD* defaultMd;
    bool verified = false;

    LC_ASSERT(cert != NULL);
    LC_ASSERT(data != NULL || dataLength == 0);
    LC_ASSERT(signature != NULL);

    if (signatureLength == 0) {
        return false;
    }

    pubKey = X509_get_pubkey(cert->x509);
    if (pubKey == NULL) {
        return false;
    }

    defaultMd = getDigestForKey(pubKey);
    if (defaultMd == NULL) {
        verified = verifySignatureWithDigest(pubKey, NULL, data, dataLength, signature, signatureLength);
    }
    else {
        const EVP_MD* candidates[4];
        size_t candidateCount = 0;
        const EVP_MD* fallbackMds[3] = { EVP_sha256(), EVP_sha384(), EVP_sha512() };

        candidates[candidateCount++] = defaultMd;
        for (size_t i = 0; i < 3; i++) {
            bool alreadyPresent = false;
            for (size_t j = 0; j < candidateCount; j++) {
                if (candidates[j] == fallbackMds[i]) {
                    alreadyPresent = true;
                    break;
                }
            }
            if (!alreadyPresent) {
                candidates[candidateCount++] = fallbackMds[i];
            }
        }

        for (size_t i = 0; i < candidateCount; i++) {
            if (verifySignatureWithDigest(pubKey, candidates[i], data, dataLength, signature, signatureLength)) {
                verified = true;
                break;
            }
        }
    }

    EVP_PKEY_free(pubKey);
    return verified;
}

static bool isSingleSelfSignedCert(X509* leafCert, STACK_OF(X509)* chain) {
    int chainLen = (chain != NULL) ? sk_X509_num(chain) : 1;
    const X509_NAME* subject;
    const X509_NAME* issuer;
    EVP_PKEY* pubKey;
    bool selfSigned;

    if (chainLen != 1) {
        return false;
    }

    subject = X509_get_subject_name(leafCert);
    issuer = X509_get_issuer_name(leafCert);
    if (subject == NULL || issuer == NULL || X509_NAME_cmp(issuer, subject) != 0) {
        return false;
    }

    pubKey = X509_get_pubkey(leafCert);
    if (pubKey == NULL) {
        return false;
    }

    selfSigned = (X509_verify(leafCert, pubKey) == 1);
    EVP_PKEY_free(pubKey);
    return selfSigned;
}

static char* serializeCertChainPem(X509* leafCert, STACK_OF(X509)* chain) {
    BIO* bio = BIO_new(BIO_s_mem());
    char* pem = NULL;

    if (bio == NULL) {
        return NULL;
    }

    if (chain != NULL && sk_X509_num(chain) > 0) {
        int count = sk_X509_num(chain);
        for (int i = 0; i < count; i++) {
            X509* cert = sk_X509_value(chain, i);
            if (cert == NULL || PEM_write_bio_X509(bio, cert) != 1) {
                BIO_free(bio);
                return NULL;
            }
        }
    }
    else {
        if (PEM_write_bio_X509(bio, leafCert) != 1) {
            BIO_free(bio);
            return NULL;
        }
    }

    pem = copyBioToString(bio);
    BIO_free(bio);
    return pem;
}

static int hostMatchOnlyVerifyCb(int ok, X509_STORE_CTX* ctx) {
    if (!ok) {
        int err = X509_STORE_CTX_get_error(ctx);
        if (err == X509_V_ERR_HOSTNAME_MISMATCH || err == X509_V_ERR_IP_ADDRESS_MISMATCH) {
            return 0;
        }
    }
    return 1;
}

static bool certMatchesHost(X509* leafCert, const char* verifyHost, bool verifyHostIsIp) {
    X509_STORE* store = NULL;
    X509_STORE_CTX* ctx = NULL;
    X509_VERIFY_PARAM* param;
    bool matched = false;

    if (verifyHost == NULL || verifyHost[0] == '\0') {
        return false;
    }

    store = X509_STORE_new();
    ctx = X509_STORE_CTX_new();
    if (store == NULL || ctx == NULL || X509_STORE_CTX_init(ctx, store, leafCert, NULL) != 1) {
        goto cleanup;
    }

    param = X509_STORE_CTX_get0_param(ctx);
    if (param == NULL) {
        goto cleanup;
    }

    if (verifyHostIsIp) {
        if (X509_VERIFY_PARAM_set1_ip_asc(param, verifyHost) != 1) {
            goto cleanup;
        }
    }
    else {
        X509_VERIFY_PARAM_set_hostflags(param, X509_CHECK_FLAG_NO_PARTIAL_WILDCARDS);
        if (X509_VERIFY_PARAM_set1_host(param, verifyHost, strlen(verifyHost)) != 1) {
            goto cleanup;
        }
    }

    X509_STORE_CTX_set_verify_cb(ctx, hostMatchOnlyVerifyCb);
    matched = (X509_verify_cert(ctx) == 1);

cleanup:
    X509_STORE_CTX_free(ctx);
    X509_STORE_free(store);
    ERR_clear_error();
    return matched;
}

static int inspectPeerCertChain(X509* leafCert,
                                STACK_OF(X509)* chain,
                                const char* verifyHost,
                                bool verifyHostIsIp,
                                bool* isSelfSigned,
                                unsigned char* spkiSha256,
                                size_t* spkiSha256Length,
                                char** outChainPem) {
    unsigned char* spkiDer = NULL;
    char* chainPem = NULL;

    *isSelfSigned = false;
    *spkiSha256Length = 0;
    *outChainPem = NULL;

    if (isSingleSelfSignedCert(leafCert, chain)) {
#if (OPENSSL_VERSION_NUMBER >= 0x30000000L)
        const X509_PUBKEY* xpk = X509_get_X509_PUBKEY(leafCert);
#else
        X509_PUBKEY* xpk = X509_get_X509_PUBKEY(leafCert);
#endif
        int spkiLen = (xpk != NULL) ? i2d_X509_PUBKEY(xpk, NULL) : -1;
        unsigned char* derPtr;

        if (spkiLen <= 0) {
            return PLT_TLS_PROBE_CRYPTO_ERROR;
        }

        spkiDer = malloc((size_t)spkiLen);
        if (spkiDer == NULL) {
            return PLT_TLS_PROBE_CRYPTO_ERROR;
        }

        derPtr = spkiDer;
        if (i2d_X509_PUBKEY(xpk, &derPtr) != spkiLen ||
            !PltHashData(HASH_ALGORITHM_SHA256, spkiDer, (size_t)spkiLen, spkiSha256, spkiSha256Length)) {
            free(spkiDer);
            return PLT_TLS_PROBE_CRYPTO_ERROR;
        }

        free(spkiDer);
        *isSelfSigned = true;
    }
    else if (verifyHost != NULL && !certMatchesHost(leafCert, verifyHost, verifyHostIsIp)) {
        return PLT_TLS_PROBE_HOST_MISMATCH;
    }

    chainPem = serializeCertChainPem(leafCert, chain);
    if (chainPem == NULL) {
        return PLT_TLS_PROBE_CRYPTO_ERROR;
    }

    *outChainPem = chainPem;
    return PLT_TLS_PROBE_OK;
}

static bool configureClientCredentials(SSL_CTX* sslCtx,
                                       const char* clientCertPem,
                                       const char* clientKeyPem) {
    BIO* certBio = NULL;
    BIO* keyBio = NULL;
    X509* leafCert = NULL;
    EVP_PKEY* privateKey = NULL;
    size_t certLen;
    size_t keyLen;
    bool success = false;

    if (clientCertPem == NULL || clientCertPem[0] == '\0' ||
        clientKeyPem == NULL || clientKeyPem[0] == '\0') {
        return false;
    }

    certLen = strlen(clientCertPem);
    keyLen = strlen(clientKeyPem);
    if (certLen > (size_t)INT_MAX || keyLen > (size_t)INT_MAX) {
        return false;
    }

    certBio = createBioFromBuffer(clientCertPem, certLen);
    keyBio = createBioFromBuffer(clientKeyPem, keyLen);
    if (certBio == NULL || keyBio == NULL) {
        goto cleanup;
    }

    ERR_clear_error();
    leafCert = PEM_read_bio_X509(certBio, NULL, NULL, NULL);
    if (leafCert == NULL || SSL_CTX_use_certificate(sslCtx, leafCert) != 1) {
        goto cleanup;
    }

    // Load any intermediate certificates in the client cert chain
    for (;;) {
        X509* extraCert = PEM_read_bio_X509(certBio, NULL, NULL, NULL);
        if (extraCert == NULL) {
            unsigned long err = ERR_peek_last_error();
            if (ERR_GET_LIB(err) == ERR_LIB_PEM &&
                ERR_GET_REASON(err) == PEM_R_NO_START_LINE) {
                ERR_clear_error();
                break;
            }
            goto cleanup;
        }

        // SSL_CTX_add_extra_chain_cert() takes ownership of extraCert on success
        if (SSL_CTX_add_extra_chain_cert(sslCtx, extraCert) != 1) {
            X509_free(extraCert);
            goto cleanup;
        }
    }

    privateKey = PEM_read_bio_PrivateKey(keyBio, NULL, NULL, (void*)"");
    if (privateKey == NULL ||
        SSL_CTX_use_PrivateKey(sslCtx, privateKey) != 1 ||
        SSL_CTX_check_private_key(sslCtx) != 1) {
        goto cleanup;
    }

    success = true;

cleanup:
    EVP_PKEY_free(privateKey);
    X509_free(leafCert);
    BIO_free_all(keyBio);
    BIO_free_all(certBio);
    ERR_clear_error();
    return success;
}

int PltProbeServerTlsIdentity(SOCKET sock,
                              const char* sniHost,
                              const char* verifyHost,
                              bool verifyHostIsIp,
                              const char* clientCertPem,
                              const char* clientKeyPem,
                              uint32_t timeoutMs,
                              bool* isSelfSigned,
                              unsigned char* spkiSha256,
                              size_t* spkiSha256Length,
                              char** peerCertChainPem) {
    SSL_CTX* sslCtx = NULL;
    SSL* ssl = NULL;
    X509* leafCert = NULL;
    uint64_t deadlineMs;
    int result = PLT_TLS_PROBE_TLS_FAILED;

    LC_ASSERT(sock != INVALID_SOCKET);
    LC_ASSERT(clientCertPem != NULL && clientCertPem[0] != '\0');
    LC_ASSERT(clientKeyPem != NULL && clientKeyPem[0] != '\0');
    LC_ASSERT(isSelfSigned != NULL);
    LC_ASSERT(spkiSha256 != NULL);
    LC_ASSERT(spkiSha256Length != NULL);
    LC_ASSERT(peerCertChainPem != NULL);

    *isSelfSigned = false;
    *spkiSha256Length = 0;
    *peerCertChainPem = NULL;

    if (sock == INVALID_SOCKET || (uint64_t)sock > (uint64_t)INT_MAX) {
        return PLT_TLS_PROBE_TLS_FAILED;
    }

#if (OPENSSL_VERSION_NUMBER < 0x10100000L)
    sslCtx = SSL_CTX_new(SSLv23_client_method());
#else
    sslCtx = SSL_CTX_new(TLS_client_method());
#endif
    if (sslCtx == NULL) {
        return PLT_TLS_PROBE_CRYPTO_ERROR;
    }

    // Do not perform CA verification here; callers verify CA trust when needed.
    // Disabling anonymous/null ciphers guarantees the server must prove
    // possession of the private key matching its leaf certificate during the
    // TLS handshake.
    SSL_CTX_set_verify(sslCtx, SSL_VERIFY_NONE, NULL);
    SSL_CTX_set_options(sslCtx, SSL_OP_NO_SSLv2 | SSL_OP_NO_SSLv3);
    if (SSL_CTX_set_cipher_list(sslCtx, "DEFAULT:!aNULL:!eNULL") != 1) {
        result = PLT_TLS_PROBE_CRYPTO_ERROR;
        goto cleanup;
    }

    if (!configureClientCredentials(sslCtx, clientCertPem, clientKeyPem)) {
        result = PLT_TLS_PROBE_CRYPTO_ERROR;
        goto cleanup;
    }

    ssl = SSL_new(sslCtx);
    if (ssl == NULL) {
        result = PLT_TLS_PROBE_CRYPTO_ERROR;
        goto cleanup;
    }

#ifdef SSL_CTRL_SET_TLSEXT_HOSTNAME
    if (sniHost != NULL && sniHost[0] != '\0') {
#if (OPENSSL_VERSION_NUMBER < 0x10100000L)
        if (SSL_set_tlsext_host_name(ssl, (char*)sniHost) != 1) {
#else
        if (SSL_set_tlsext_host_name(ssl, sniHost) != 1) {
#endif
            result = PLT_TLS_PROBE_CRYPTO_ERROR;
            goto cleanup;
        }
    }
#else
    (void)sniHost;
#endif

    if (setSocketNonBlocking(sock, true) != 0) {
        result = PLT_TLS_PROBE_TLS_FAILED;
        goto cleanup;
    }

    if (SSL_set_fd(ssl, (int)sock) != 1) {
        result = PLT_TLS_PROBE_TLS_FAILED;
        goto cleanup;
    }

    deadlineMs = LiGetMillis() + timeoutMs;
    for (;;) {
        ERR_clear_error();
        int ret = SSL_connect(ssl);
        if (ret == 1) {
            break;
        }

        int sslErr = SSL_get_error(ssl, ret);
        if (sslErr != SSL_ERROR_WANT_READ && sslErr != SSL_ERROR_WANT_WRITE) {
            Limelog("TLS handshake failed: SSL error %d\n", sslErr);
            result = PLT_TLS_PROBE_TLS_FAILED;
            goto cleanup;
        }

        uint64_t now = LiGetMillis();
        if (now >= deadlineMs) {
            Limelog("TLS handshake timed out\n");
            result = PLT_TLS_PROBE_TLS_FAILED;
            goto cleanup;
        }

        uint64_t remaining = deadlineMs - now;
        int pollTimeoutMs = (remaining > (uint64_t)INT_MAX) ? INT_MAX : (int)remaining;
        struct pollfd pfd;

        pfd.fd = sock;
        pfd.events = (sslErr == SSL_ERROR_WANT_READ) ? POLLIN : POLLOUT;
        pfd.revents = 0;

        int pollRet = pollSockets(&pfd, 1, pollTimeoutMs);
        if (pollRet <= 0) {
            Limelog("TLS handshake poll failed or timed out: %d\n", pollRet);
            result = PLT_TLS_PROBE_TLS_FAILED;
            goto cleanup;
        }
    }

#if (OPENSSL_VERSION_NUMBER >= 0x30000000L)
    leafCert = SSL_get1_peer_certificate(ssl);
#else
    leafCert = SSL_get_peer_certificate(ssl);
#endif
    if (leafCert == NULL) {
        Limelog("Server did not present a certificate during TLS handshake\n");
        result = PLT_TLS_PROBE_TLS_FAILED;
        goto cleanup;
    }

    result = inspectPeerCertChain(leafCert,
                                  SSL_get_peer_cert_chain(ssl),
                                  verifyHost,
                                  verifyHostIsIp,
                                  isSelfSigned,
                                  spkiSha256,
                                  spkiSha256Length,
                                  peerCertChainPem);

    // Best-effort polite TLS close notification
    SSL_shutdown(ssl);

cleanup:
    X509_free(leafCert);
    SSL_free(ssl);
    SSL_CTX_free(sslCtx);
    ERR_clear_error();
    return result;
}

int PltInspectCertChainPem(const char* certChainPem,
                           size_t certChainPemLength,
                           const char* verifyHost,
                           bool verifyHostIsIp,
                           bool* isSelfSigned,
                           unsigned char* spkiSha256,
                           size_t* spkiSha256Length,
                           char** normalizedCertChainPem) {
    BIO* bio = NULL;
    STACK_OF(X509)* chain = NULL;
    int result = PLT_TLS_PROBE_CRYPTO_ERROR;

    LC_ASSERT(isSelfSigned != NULL);
    LC_ASSERT(spkiSha256 != NULL);
    LC_ASSERT(spkiSha256Length != NULL);
    LC_ASSERT(normalizedCertChainPem != NULL);

    *isSelfSigned = false;
    *spkiSha256Length = 0;
    *normalizedCertChainPem = NULL;

    if (certChainPem == NULL || certChainPemLength == 0 || certChainPemLength > (size_t)INT_MAX) {
        return PLT_TLS_PROBE_CRYPTO_ERROR;
    }

    bio = createBioFromBuffer(certChainPem, certChainPemLength);
    chain = sk_X509_new_null();
    if (bio == NULL || chain == NULL) {
        goto cleanup;
    }

    ERR_clear_error();
    for (;;) {
        X509* cert = PEM_read_bio_X509(bio, NULL, NULL, NULL);
        if (cert == NULL) {
            unsigned long err = ERR_peek_last_error();
            if (sk_X509_num(chain) > 0 &&
                ERR_GET_LIB(err) == ERR_LIB_PEM &&
                ERR_GET_REASON(err) == PEM_R_NO_START_LINE) {
                ERR_clear_error();
                break;
            }
            ERR_clear_error();
            goto cleanup;
        }

        if (!sk_X509_push(chain, cert)) {
            X509_free(cert);
            goto cleanup;
        }
    }

    if (sk_X509_num(chain) == 0) {
        goto cleanup;
    }

    result = inspectPeerCertChain(sk_X509_value(chain, 0),
                                  chain,
                                  verifyHost,
                                  verifyHostIsIp,
                                  isSelfSigned,
                                  spkiSha256,
                                  spkiSha256Length,
                                  normalizedCertChainPem);

cleanup:
    if (chain != NULL) {
        sk_X509_pop_free(chain, X509_free);
    }
    BIO_free_all(bio);
    return result;
}

#endif
