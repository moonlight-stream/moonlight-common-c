#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

// Retain backwards compatibility with older USE_MBEDTLS
#if defined(USE_MBEDTLS) && !defined(USE_PSA_CRYPTO)
#define USE_PSA_CRYPTO
#endif

#ifdef USE_PSA_CRYPTO
#include <psa/crypto.h>
#else
// Hide the real OpenSSL definition from other code
typedef struct evp_cipher_ctx_st EVP_CIPHER_CTX;
#endif

#define REPLAY_WINDOW_SIZE 512
#define REPLAY_WINDOW_WORDS (REPLAY_WINDOW_SIZE / 64)

typedef struct _REPLAY_WINDOW {
    bool decryptedAuthedMessage;
    unsigned int lastDecryptedAuthedSeqNum;
    uint64_t replayWindow[REPLAY_WINDOW_WORDS];
} REPLAY_WINDOW, *PREPLAY_WINDOW;

typedef struct _PLT_CRYPTO_CONTEXT {
#ifdef USE_PSA_CRYPTO
    psa_key_id_t key;
    psa_cipher_operation_t cipherOp;
    bool initialized;
    bool cipherOpActive;
#else
    EVP_CIPHER_CTX* ctx;
    bool initialized;
#endif
    unsigned char replayWindowCount;
    REPLAY_WINDOW replayWindows[];
} PLT_CRYPTO_CONTEXT, *PPLT_CRYPTO_CONTEXT;

#define ROUND_TO_PKCS7_PADDED_LEN(x) ((((x) / 16) + 1) * 16)

PPLT_CRYPTO_CONTEXT PltCreateCryptoContext(unsigned char replayWindowCount);
void PltDestroyCryptoContext(PPLT_CRYPTO_CONTEXT ctx);

#define ALGORITHM_AES_CBC 1
#define ALGORITHM_AES_GCM 2

#define CIPHER_FLAG_RESET_IV          0x01
#define CIPHER_FLAG_FINISH            0x02
#define CIPHER_FLAG_PAD_TO_BLOCK_SIZE 0x04
#define CIPHER_FLAG_NO_REPLAY_CHECK   0x08

bool PltEncryptMessage(PPLT_CRYPTO_CONTEXT ctx, int algorithm, int flags,
                       unsigned char* key, int keyLength,
                       unsigned char* iv, int ivLength,
                       unsigned char* tag, int tagLength,
                       unsigned char* inputData, int inputDataLength,
                       unsigned char* outputData, int* outputDataLength);

bool PltDecryptMessage(PPLT_CRYPTO_CONTEXT ctx, int algorithm, int flags,
                       unsigned char replayWindowIndex,
                       unsigned int sequenceNumber,
                       unsigned char* key, int keyLength,
                       unsigned char* iv, int ivLength,
                       unsigned char* tag, int tagLength,
                       unsigned char* inputData, int inputDataLength,
                       unsigned char* outputData, int* outputDataLength);

bool PltGenerateRandomData(unsigned char* data, int length);
void PltSecureZero(void* ptr, size_t len);

#define HASH_ALGORITHM_SHA256 2

typedef struct _PLT_CERT PLT_CERT, *PPLT_CERT;
typedef struct _PLT_PRIVATE_KEY PLT_PRIVATE_KEY, *PPLT_PRIVATE_KEY;

bool PltHashData(int algorithm, const unsigned char* inputData, size_t inputDataLength,
                 unsigned char* outputHash, size_t* outputHashLength);

bool PltEncryptAesEcb(const unsigned char* key, int keyLength,
                      const unsigned char* inputData, size_t inputDataLength,
                      unsigned char* outputData, size_t* outputDataLength);

bool PltDecryptAesEcb(const unsigned char* key, int keyLength,
                      const unsigned char* inputData, size_t inputDataLength,
                      unsigned char* outputData, size_t* outputDataLength);

PPLT_CERT PltParsePemCertificate(const char* certPem, size_t certPemLength);
void PltFreeCertificate(PPLT_CERT cert);
bool PltGetCertSignature(PPLT_CERT cert, unsigned char** signature, size_t* signatureLength);

PPLT_PRIVATE_KEY PltParsePemPrivateKey(const char* keyPem, size_t keyPemLength);
void PltFreePrivateKey(PPLT_PRIVATE_KEY key);

PPLT_PRIVATE_KEY PltGenerateRsaPrivateKey(int bits);
PPLT_PRIVATE_KEY PltGenerateEcPrivateKey(const char* curve);
PPLT_PRIVATE_KEY PltGenerateCustomPrivateKey(const char* algorithm);
bool PltGenerateSelfSignedCertAndKeyPem(PPLT_PRIVATE_KEY key,
                                        const char* commonName,
                                        uint32_t validityDays,
                                        char** certPem,
                                        char** keyPem);

bool PltSignData(PPLT_PRIVATE_KEY key,
                 const unsigned char* data, size_t dataLength,
                 unsigned char** signature, size_t* signatureLength);

bool PltVerifySignature(PPLT_CERT cert,
                        const unsigned char* data, size_t dataLength,
                        const unsigned char* signature, size_t signatureLength);

#define PLT_TLS_PROBE_OK            0
#define PLT_TLS_PROBE_UNSUPPORTED  -1
#define PLT_TLS_PROBE_TLS_FAILED   -2
#define PLT_TLS_PROBE_CRYPTO_ERROR -3
#define PLT_TLS_PROBE_HOST_MISMATCH -4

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
                              char** peerCertChainPem);

int PltInspectCertChainPem(const char* certChainPem,
                           size_t certChainPemLength,
                           const char* verifyHost,
                           bool verifyHostIsIp,
                           bool* isSelfSigned,
                           unsigned char* spkiSha256,
                           size_t* spkiSha256Length,
                           char** normalizedCertChainPem);
