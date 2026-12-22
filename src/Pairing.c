#include "Limelight-internal.h"

#include <ctype.h>
#include <expat.h>
#include <limits.h>
#include <stdarg.h>

#define DEFAULT_UNIQUE_ID "0123456789ABCDEF"
#define DEFAULT_DEVICE_NAME "roth"
#define DEFAULT_PAIRING_PIN_LEN 4
#define DEFAULT_CLIENT_KEY_RSA_BITS 4096
#define DEFAULT_CLIENT_KEY_EC_CURVE "P-384"
#define DEFAULT_CLIENT_CERT_CN "NVIDIA GameStream Client"
#define DEFAULT_CLIENT_CERT_VALIDITY_DAYS (365U * 20)
#define PAIRING_REQUEST_TIMEOUT_MS 5000

#define PAIRING_SALT_LEN 16
#define PAIRING_AES_KEY_LEN 16
#define PAIRING_CHALLENGE_LEN 16
#define PAIRING_SECRET_LEN 16
#define PAIRING_HASH_LEN 32

#define PAIRING_MAX_XML_BODY_LEN (16 * 1024 * 1024)
#define PAIRING_MAX_XML_DEPTH 32

typedef enum _PAIRING_STAGE {
    PAIRING_STAGE_SERVERINFO_REQ,
    PAIRING_STAGE_DIRECT_GETSERVERCERT_REQ,
    PAIRING_STAGE_GETSERVERCERT_REQ,
    PAIRING_STAGE_CLIENTCHALLENGE_REQ,
    PAIRING_STAGE_SERVERCHALLENGERESP_REQ,
    PAIRING_STAGE_CLIENTPAIRINGSECRET_REQ,
    PAIRING_STAGE_PAIRCHALLENGE_REQ,
    PAIRING_STAGE_COMPLETE,
    PAIRING_STAGE_UNPAIR_COMPLETE,
    PAIRING_STAGE_TERMINAL,
} PAIRING_STAGE;

struct _PAIRING_CONTEXT {
    char* uniqueId;
    char* clientDeviceName;
    char* pin;
    char* clientCertPem;
    char* expectedServerId;
    char* serverAddress;
    uint16_t httpsPort;

    PAIRING_STAGE stage;
    int terminalStatus;
    bool unpairNeeded;
    bool pinServerCert;

    PPLT_CERT clientCert;
    PPLT_PRIVATE_KEY clientKey;

    char* serverCertPem;
    PPLT_CERT serverCert;

    uint8_t aesKey[PAIRING_AES_KEY_LEN];
    uint8_t randomChallenge[PAIRING_CHALLENGE_LEN];
    uint8_t serverResponse[PAIRING_HASH_LEN];
    uint8_t clientSecret[PAIRING_SECRET_LEN];
};

static void freeZeroString(char* str) {
    if (str == NULL) {
        return;
    }

    PltSecureZero(str, strlen(str));
    free(str);
}

static bool isValidUniqueId(const char* str) {
    for (size_t i = 0; str[i] != '\0'; i++) {
        if (!isalnum((unsigned char)str[i])) {
            return false;
        }
    }
    return true;
}

static bool isValidDeviceName(const char* str) {
    for (size_t i = 0; str[i] != '\0'; i++) {
        unsigned char c = (unsigned char)str[i];
        if (c <= 0x20 || c >= 0x7F || c == '&' || c == '=' || c == '?' || c == '#') {
            return false;
        }
    }
    return true;
}

static char* allocFormatStringV(const char* fmt, va_list args) {
    va_list argsCopy;
    int required;
    char* buf;

    va_copy(argsCopy, args);
    required = vsnprintf(NULL, 0, fmt, args);
    if (required < 0) {
        va_end(argsCopy);
        return NULL;
    }

    buf = malloc((size_t)required + 1);
    if (buf == NULL) {
        va_end(argsCopy);
        return NULL;
    }

    if (vsnprintf(buf, (size_t)required + 1, fmt, argsCopy) < 0) {
        va_end(argsCopy);
        free(buf);
        return NULL;
    }

    va_end(argsCopy);
    return buf;
}

#if defined(__GNUC__) || defined(__clang__)
__attribute__((format(printf, 1, 2)))
#endif
static char* allocFormatString(const char* fmt, ...) {
    va_list args;
    char* buf;

    va_start(args, fmt);
    buf = allocFormatStringV(fmt, args);
    va_end(args);
    return buf;
}

static void hexEncodeInto(const uint8_t* data, size_t len, char* out) {
    static const char hexDigits[] = "0123456789abcdef";

    for (size_t i = 0; i < len; i++) {
        out[i * 2] = hexDigits[data[i] >> 4];
        out[(i * 2) + 1] = hexDigits[data[i] & 0x0F];
    }
    out[len * 2] = '\0';
}

static char* hexEncode(const uint8_t* data, size_t len) {
    char* out;

    if (data == NULL && len > 0) {
        return NULL;
    }

    if (len > (SIZE_MAX - 1) / 2) {
        return NULL;
    }

    out = malloc((len * 2) + 1);
    if (out == NULL) {
        return NULL;
    }

    hexEncodeInto(data, len, out);
    return out;
}

static int hexNibbleValue(char c) {
    if (c >= '0' && c <= '9') {
        return c - '0';
    }
    if (c >= 'a' && c <= 'f') {
        return (c - 'a') + 10;
    }
    if (c >= 'A' && c <= 'F') {
        return (c - 'A') + 10;
    }
    return -1;
}

static bool hexDecode(const char* hex, size_t hexLen, uint8_t** outData, size_t* outLen) {
    uint8_t* buf;
    size_t decodedLen;

    if (hex == NULL || outData == NULL || outLen == NULL || (hexLen % 2) != 0) {
        return false;
    }

    decodedLen = hexLen / 2;
    buf = malloc(decodedLen + 1);
    if (buf == NULL) {
        return false;
    }

    for (size_t i = 0; i < decodedLen; i++) {
        int hi = hexNibbleValue(hex[i * 2]);
        int lo = hexNibbleValue(hex[(i * 2) + 1]);
        if (hi < 0 || lo < 0) {
            free(buf);
            return false;
        }
        buf[i] = (uint8_t)((hi << 4) | lo);
    }

    buf[decodedLen] = '\0';
    *outData = buf;
    *outLen = decodedLen;
    return true;
}

static bool generateUuidHex(char out[33]) {
    uint8_t bytes[16];

    if (!PltGenerateRandomData(bytes, (int)sizeof(bytes))) {
        return false;
    }
    bytes[6] = (uint8_t)((bytes[6] & 0x0F) | 0x40);
    bytes[8] = (uint8_t)((bytes[8] & 0x3F) | 0x80);

    hexEncodeInto(bytes, sizeof(bytes), out);
    return true;
}

static PHTTP_REQUEST_DATA buildRequestData(PPAIRING_CONTEXT ctx,
                                           bool useHttps,
                                           const char* path,
                                           const char* arguments,
                                           const char* unverifiedCertPem,
                                           uint32_t timeoutMs) {
    char uuidHex[33];
    char* pathCopy = NULL;
    char* query = NULL;
    char* certCopy = NULL;
    PHTTP_REQUEST_DATA req = NULL;
    bool hasArgs = (arguments != NULL && arguments[0] != '\0');

    if (!generateUuidHex(uuidHex)) {
        goto fail;
    }

    pathCopy = strdup(path);
    query = allocFormatString("uniqueid=%s&uuid=%s%s%s",
                              ctx->uniqueId,
                              uuidHex,
                              hasArgs ? "&" : "",
                              hasArgs ? arguments : "");
    if (pathCopy == NULL || query == NULL) {
        goto fail;
    }

    if (unverifiedCertPem != NULL) {
        certCopy = strdup(unverifiedCertPem);
        if (certCopy == NULL) {
            goto fail;
        }
    }

    req = calloc(1, sizeof(*req));
    if (req == NULL) {
        goto fail;
    }

    req->path = pathCopy;
    req->query = query;
    req->useHttps = useHttps;
    req->unverifiedCertPem = certCopy;
    req->timeoutMs = timeoutMs;

    return req;

fail:
    free(pathCopy);
    free(query);
    free(certCopy);
    free(req);
    return NULL;
}

typedef struct _XML_QUERY_TARGET {
    const char* tagName;
    char* value;
    size_t valueLen;
    size_t valueCap;
    bool found;
} XML_QUERY_TARGET;

typedef struct _XML_PARSE_STATE {
    XML_Parser parser;
    XML_QUERY_TARGET* targets;
    size_t activeTargetIndex;
    int currentDepth;
    int activeDepth;
    bool sawRoot;
    bool hasStatusCode;
    bool statusCodeOk;
    bool invalidXml;
    bool terminalError;
} XML_PARSE_STATE;

static void resetXmlTargets(XML_QUERY_TARGET* targets) {
    for (size_t i = 0; targets[i].tagName != NULL; i++) {
        free(targets[i].value);
        targets[i].value = NULL;
        targets[i].valueLen = 0;
        targets[i].valueCap = 0;
        targets[i].found = false;
    }
}

static void XMLCALL xmlEntityDeclHandler(void* userData,
                                         const XML_Char* entityName,
                                         int isParameterEntity,
                                         const XML_Char* value,
                                         int valueLength,
                                         const XML_Char* base,
                                         const XML_Char* systemId,
                                         const XML_Char* publicId,
                                         const XML_Char* notationName) {
    XML_PARSE_STATE* state = (XML_PARSE_STATE*)userData;
    (void)entityName;
    (void)isParameterEntity;
    (void)value;
    (void)valueLength;
    (void)base;
    (void)systemId;
    (void)publicId;
    (void)notationName;

    state->invalidXml = true;
    if (state->parser != NULL) {
        XML_StopParser(state->parser, XML_FALSE);
    }
}

static void XMLCALL xmlStartElementHandler(void* userData, const XML_Char* name, const XML_Char** atts) {
    XML_PARSE_STATE* state = (XML_PARSE_STATE*)userData;

    if (state->terminalError || state->invalidXml) {
        return;
    }

    if (state->currentDepth >= PAIRING_MAX_XML_DEPTH) {
        state->invalidXml = true;
        if (state->parser != NULL) {
            XML_StopParser(state->parser, XML_FALSE);
        }
        return;
    }
    state->currentDepth++;

    if (!state->sawRoot && state->currentDepth == 1 && strcmp(name, "root") == 0) {
        const char* statusCode = NULL;
        const char* statusMessage = NULL;

        state->sawRoot = true;
        if (atts != NULL) {
            for (size_t i = 0; atts[i] != NULL && atts[i + 1] != NULL; i += 2) {
                if (strcmp(atts[i], "status_code") == 0) {
                    statusCode = atts[i + 1];
                }
                else if (strcmp(atts[i], "status_message") == 0) {
                    statusMessage = atts[i + 1];
                }
            }
        }

        if (statusCode != NULL) {
            state->hasStatusCode = true;
            if (strcmp(statusCode, "200") == 0) {
                state->statusCodeOk = true;
            }
            else if (statusMessage != NULL && statusMessage[0] != '\0') {
                Limelog("Pairing request failed with XML status_code=%s (%s)\n", statusCode, statusMessage);
            }
            else {
                Limelog("Pairing request failed with XML status_code=%s\n", statusCode);
            }
        }
    }

    if (state->activeDepth > 0) {
        state->activeDepth++;
        return;
    }

    for (size_t i = 0; state->targets[i].tagName != NULL; i++) {
        if (!state->targets[i].found && strcmp(name, state->targets[i].tagName) == 0) {
            state->targets[i].found = true;
            state->targets[i].value = malloc(1);
            if (state->targets[i].value == NULL) {
                state->terminalError = true;
                if (state->parser != NULL) {
                    XML_StopParser(state->parser, XML_FALSE);
                }
                return;
            }
            state->targets[i].value[0] = '\0';
            state->targets[i].valueLen = 0;
            state->targets[i].valueCap = 1;
            state->activeTargetIndex = i;
            state->activeDepth = 1;
            break;
        }
    }
}

static void XMLCALL xmlCharDataHandler(void* userData, const XML_Char* s, int len) {
    XML_PARSE_STATE* state = (XML_PARSE_STATE*)userData;
    XML_QUERY_TARGET* target;
    size_t addLen;
    size_t needed;

    if (state->terminalError || state->invalidXml || state->activeDepth != 1 || len <= 0) {
        return;
    }

    target = &state->targets[state->activeTargetIndex];
    addLen = (size_t)len;
    if (addLen > SIZE_MAX - 1 - target->valueLen) {
        state->terminalError = true;
        if (state->parser != NULL) {
            XML_StopParser(state->parser, XML_FALSE);
        }
        return;
    }

    needed = target->valueLen + addLen + 1;
    if (needed > target->valueCap) {
        size_t newCap = target->valueCap;
        char* newBuf;

        while (newCap < needed) {
            if (newCap > SIZE_MAX / 2) {
                newCap = needed;
                break;
            }
            newCap *= 2;
        }

        newBuf = realloc(target->value, newCap);
        if (newBuf == NULL) {
            state->terminalError = true;
            if (state->parser != NULL) {
                XML_StopParser(state->parser, XML_FALSE);
            }
            return;
        }

        target->value = newBuf;
        target->valueCap = newCap;
    }

    memcpy(target->value + target->valueLen, s, addLen);
    target->valueLen += addLen;
    target->value[target->valueLen] = '\0';
}

static void XMLCALL xmlEndElementHandler(void* userData, const XML_Char* name) {
    XML_PARSE_STATE* state = (XML_PARSE_STATE*)userData;
    (void)name;

    if (state->currentDepth > 0) {
        state->currentDepth--;
    }

    if (state->activeDepth > 0) {
        state->activeDepth--;
    }
}

static bool runExpatParse(const uint8_t* data, size_t len, XML_PARSE_STATE* state, enum XML_Error* outErr) {
    XML_Parser parser = XML_ParserCreate("UTF-8");
    enum XML_Status parseStatus;

    if (parser == NULL) {
        state->terminalError = true;
        if (outErr != NULL) {
            *outErr = XML_ERROR_NO_MEMORY;
        }
        return false;
    }

    state->parser = parser;
    XML_SetUserData(parser, state);
    XML_SetElementHandler(parser, xmlStartElementHandler, xmlEndElementHandler);
    XML_SetCharacterDataHandler(parser, xmlCharDataHandler);
    XML_SetEntityDeclHandler(parser, xmlEntityDeclHandler);

    parseStatus = XML_Parse(parser, (const char*)data, (int)len, XML_TRUE);
    if (outErr != NULL) {
        *outErr = XML_GetErrorCode(parser);
    }
    state->parser = NULL;
    XML_ParserFree(parser);

    return parseStatus != XML_STATUS_ERROR;
}

static int parseXmlResponse(const uint8_t* body,
                            size_t bodyLen,
                            XML_QUERY_TARGET* targets) {
    XML_PARSE_STATE state;
    enum XML_Error xmlErr = XML_ERROR_NONE;
    bool parsedOk;

    if (body == NULL || bodyLen == 0 || bodyLen > PAIRING_MAX_XML_BODY_LEN) {
        return LI_PS_INVALID_RESP;
    }

    memset(&state, 0, sizeof(state));
    state.targets = targets;

    parsedOk = runExpatParse(body, bodyLen, &state, &xmlErr);

    // Older GFE versions emit <?xml version="1.0" encoding="utf-16"?> on UTF-8 bytes.
    // If Expat rejects the declared encoding against UTF-8 input and the payload is not
    // actually UTF-16 (no BOM and no NUL bytes in the declaration), skip past "?>" and re-parse.
    if (!parsedOk && !state.terminalError && !state.invalidXml && xmlErr == XML_ERROR_INCORRECT_ENCODING) {
        bool hasUtf16Bom = (bodyLen >= 2 &&
                            ((body[0] == 0xFE && body[1] == 0xFF) ||
                             (body[0] == 0xFF && body[1] == 0xFE)));
        if (!hasUtf16Bom) {
            size_t offset = 0;
            while (offset < bodyLen && isspace(body[offset])) {
                offset++;
            }
            if (bodyLen - offset >= 5 && memcmp(body + offset, "<?xml", 5) == 0) {
                const uint8_t* declEnd = NULL;
                for (size_t i = offset + 5; i + 1 < bodyLen; i++) {
                    if (body[i] == '\0') {
                        break;
                    }
                    if (body[i] == '?' && body[i + 1] == '>') {
                        declEnd = body + i + 2;
                        break;
                    }
                }
                if (declEnd != NULL) {
                    size_t remaining = bodyLen - (size_t)(declEnd - body);
                    resetXmlTargets(targets);
                    memset(&state, 0, sizeof(state));
                    state.targets = targets;
                    parsedOk = runExpatParse(declEnd, remaining, &state, &xmlErr);
                }
            }
        }
    }

    if (state.terminalError) {
        resetXmlTargets(targets);
        return LI_PS_FAILED;
    }

    if (!parsedOk || state.invalidXml || !state.sawRoot || !state.hasStatusCode) {
        resetXmlTargets(targets);
        return LI_PS_INVALID_RESP;
    }

    if (!state.statusCodeOk) {
        resetXmlTargets(targets);
        return LI_PS_SERVER_ERROR;
    }

    return LI_PS_OK;
}

static int checkPairedStatus(const XML_QUERY_TARGET* pairedTarget, int stageNum) {
    if (!pairedTarget->found) {
        Limelog("Missing paired tag at stage #%d\n", stageNum);
        return LI_PS_INVALID_RESP;
    }

    if (strcmp(pairedTarget->value, "1") == 0) {
        return LI_PS_OK;
    }

    Limelog("Failed pairing at stage #%d (paired=%s)\n", stageNum, pairedTarget->value);
    return (strcmp(pairedTarget->value, "0") == 0) ? LI_PS_SERVER_ERROR : LI_PS_INVALID_RESP;
}

#if defined(__GNUC__) || defined(__clang__)
__attribute__((format(printf, 7, 8)))
#endif
static int emitPairRequest(PPAIRING_CONTEXT ctx,
                           PHTTP_REQUEST_DATA* nextRequest,
                           PAIRING_STAGE nextStage,
                           bool useHttps,
                           const char* unverifiedCertPem,
                           uint32_t timeoutMs,
                           const char* extraArgsFmt,
                           ...) {
    va_list args;
    char* extraArgs;
    char* fullArgs;
    PHTTP_REQUEST_DATA req;

    va_start(args, extraArgsFmt);
    extraArgs = allocFormatStringV(extraArgsFmt, args);
    va_end(args);
    if (extraArgs == NULL) {
        return LI_PS_FAILED;
    }

    fullArgs = allocFormatString("devicename=%s&updateState=1&%s", ctx->clientDeviceName, extraArgs);
    free(extraArgs);
    if (fullArgs == NULL) {
        return LI_PS_FAILED;
    }

    req = buildRequestData(ctx, useHttps, "/pair", fullArgs, unverifiedCertPem, timeoutMs);
    free(fullArgs);
    if (req == NULL) {
        return LI_PS_FAILED;
    }

    ctx->stage = nextStage;
    *nextRequest = req;
    return LI_PS_SEND_REQ;
}

static int computeChallengeHash(PPLT_CERT cert,
                                const uint8_t challenge[PAIRING_CHALLENGE_LEN],
                                const uint8_t secret[PAIRING_SECRET_LEN],
                                uint8_t outHash[PAIRING_HASH_LEN]) {
    uint8_t* certSig = NULL;
    size_t certSigLen = 0;
    uint8_t* hashInput = NULL;
    size_t hashOutLen = 0;
    int ret = LI_PS_CRYPTO_ERROR;

    if (!PltGetCertSignature(cert, &certSig, &certSigLen) ||
        certSigLen > SIZE_MAX - PAIRING_CHALLENGE_LEN - PAIRING_SECRET_LEN) {
        goto cleanup;
    }

    hashInput = malloc(PAIRING_CHALLENGE_LEN + certSigLen + PAIRING_SECRET_LEN);
    if (hashInput == NULL) {
        ret = LI_PS_FAILED;
        goto cleanup;
    }

    memcpy(hashInput, challenge, PAIRING_CHALLENGE_LEN);
    memcpy(hashInput + PAIRING_CHALLENGE_LEN, certSig, certSigLen);
    memcpy(hashInput + PAIRING_CHALLENGE_LEN + certSigLen, secret, PAIRING_SECRET_LEN);

    if (!PltHashData(HASH_ALGORITHM_SHA256,
                     hashInput,
                     PAIRING_CHALLENGE_LEN + certSigLen + PAIRING_SECRET_LEN,
                     outHash,
                     &hashOutLen) ||
        hashOutLen != PAIRING_HASH_LEN) {
        goto cleanup;
    }

    ret = LI_PS_OK;

cleanup:
    free(certSig);
    free(hashInput);
    return ret;
}

static int failTerminal(PPAIRING_CONTEXT ctx, int status) {
    ctx->unpairNeeded = false;
    ctx->stage = PAIRING_STAGE_TERMINAL;
    ctx->terminalStatus = status;
    return status;
}

static int failWithUnpair(PPAIRING_CONTEXT ctx, PHTTP_REQUEST_DATA* nextRequest, int status) {
    PHTTP_REQUEST_DATA req = buildRequestData(ctx, false, "/unpair", NULL, NULL, PAIRING_REQUEST_TIMEOUT_MS);
    if (req == NULL) {
        return failTerminal(ctx, status);
    }

    ctx->unpairNeeded = false;
    ctx->stage = PAIRING_STAGE_UNPAIR_COMPLETE;
    ctx->terminalStatus = status;
    *nextRequest = req;
    return LI_PS_SEND_REQ;
}

static bool validateAppVersionForPairing(const char* appVersion) {
    int quad[4] = { 0 };

    extractVersionQuadFromString(appVersion, quad);
    if (quad[0] < 7) {
        Limelog("Unsupported server generation: %d\n", quad[0]);
        return false;
    }

    Limelog("Pairing with server generation: %d\n", quad[0]);
    return true;
}

PPAIRING_CONTEXT LiAllocatePairingContext(const PAIRING_CONFIG* config) {
    PPAIRING_CONTEXT ctx;
    const char* uniqueId;
    const char* deviceName;

    if (config == NULL ||
        config->pin == NULL || config->pin[0] == '\0' ||
        config->clientCertPem == NULL || config->clientCertPem[0] == '\0' ||
        config->clientKeyPem == NULL || config->clientKeyPem[0] == '\0') {
        return NULL;
    }

    if (strlen(config->clientCertPem) > (size_t)INT_MAX ||
        strlen(config->clientKeyPem) > (size_t)INT_MAX) {
        return NULL;
    }

    uniqueId = (config->uniqueId != NULL && config->uniqueId[0] != '\0')
                   ? config->uniqueId
                   : DEFAULT_UNIQUE_ID;
    if (!isValidUniqueId(uniqueId)) {
        return NULL;
    }

    if (config->clientDeviceName != NULL && config->clientDeviceName[0] != '\0') {
        if (isValidDeviceName(config->clientDeviceName)) {
            deviceName = config->clientDeviceName;
        }
        else {
            Limelog("Invalid clientDeviceName; falling back to default\n");
            deviceName = DEFAULT_DEVICE_NAME;
        }
    }
    else {
        deviceName = DEFAULT_DEVICE_NAME;
    }

    ctx = calloc(1, sizeof(*ctx));
    if (ctx == NULL) {
        return NULL;
    }

    ctx->uniqueId = strdup(uniqueId);
    ctx->clientDeviceName = strdup(deviceName);
    ctx->pin = strdup(config->pin);
    ctx->clientCertPem = strdup(config->clientCertPem);
    ctx->pinServerCert = true;
    ctx->httpsPort = config->httpsPort;

    if (config->expectedServerId != NULL && config->expectedServerId[0] != '\0') {
        ctx->expectedServerId = strdup(config->expectedServerId);
        if (ctx->expectedServerId == NULL) {
            LiFreePairingContext(ctx);
            return NULL;
        }
    }

    if (config->serverAddress != NULL && config->serverAddress[0] != '\0') {
        ctx->serverAddress = strdup(config->serverAddress);
        if (ctx->serverAddress == NULL) {
            LiFreePairingContext(ctx);
            return NULL;
        }
    }

    if (ctx->expectedServerId != NULL &&
        strncmp(ctx->expectedServerId, LI_SID_PREFIX_CA, strlen(LI_SID_PREFIX_CA)) == 0 &&
        (ctx->serverAddress == NULL || ctx->httpsPort == 0)) {
        LiFreePairingContext(ctx);
        return NULL;
    }

    if (ctx->uniqueId == NULL || ctx->clientDeviceName == NULL ||
        ctx->pin == NULL || ctx->clientCertPem == NULL) {
        LiFreePairingContext(ctx);
        return NULL;
    }

    ctx->clientCert = PltParsePemCertificate(config->clientCertPem, strlen(config->clientCertPem));
    if (ctx->clientCert == NULL) {
        LiFreePairingContext(ctx);
        return NULL;
    }

    ctx->clientKey = PltParsePemPrivateKey(config->clientKeyPem, strlen(config->clientKeyPem));
    if (ctx->clientKey == NULL) {
        LiFreePairingContext(ctx);
        return NULL;
    }

    if (config->appVersion != NULL && config->appVersion[0] != '\0') {
        if (!validateAppVersionForPairing(config->appVersion)) {
            LiFreePairingContext(ctx);
            return NULL;
        }
        ctx->stage = PAIRING_STAGE_DIRECT_GETSERVERCERT_REQ;
    }
    else {
        ctx->stage = PAIRING_STAGE_SERVERINFO_REQ;
    }

    return ctx;
}

void LiFreePairingContext(PPAIRING_CONTEXT ctx) {
    if (ctx == NULL) {
        return;
    }

    free(ctx->uniqueId);
    free(ctx->clientDeviceName);
    freeZeroString(ctx->pin);
    free(ctx->clientCertPem);
    free(ctx->expectedServerId);
    free(ctx->serverAddress);
    free(ctx->serverCertPem);

    PltSecureZero(ctx->aesKey, sizeof(ctx->aesKey));
    PltSecureZero(ctx->randomChallenge, sizeof(ctx->randomChallenge));
    PltSecureZero(ctx->serverResponse, sizeof(ctx->serverResponse));
    PltSecureZero(ctx->clientSecret, sizeof(ctx->clientSecret));

    PltFreeCertificate(ctx->clientCert);
    PltFreePrivateKey(ctx->clientKey);
    PltFreeCertificate(ctx->serverCert);

    free(ctx);
}

void LiFreeHttpRequestData(PHTTP_REQUEST_DATA data) {
    if (data == NULL) {
        return;
    }

    free((void*)data->path);
    free((void*)data->query);
    free((void*)data->unverifiedCertPem);
    free((void*)data->contentType);
    free((void*)data->postBody);
    free(data);
}

static int handleServerInfoStage(PPAIRING_CONTEXT ctx, PHTTP_REQUEST_DATA* nextRequest) {
    PHTTP_REQUEST_DATA req = buildRequestData(ctx, false, "/serverinfo", NULL, NULL, PAIRING_REQUEST_TIMEOUT_MS);
    if (req == NULL) {
        return LI_PS_FAILED;
    }

    ctx->stage = PAIRING_STAGE_GETSERVERCERT_REQ;
    *nextRequest = req;
    return LI_PS_SEND_REQ;
}

static int emitGetServerCertRequest(PPAIRING_CONTEXT ctx, PHTTP_REQUEST_DATA* nextRequest) {
    uint8_t salt[PAIRING_SALT_LEN];
    size_t pinLen = 0;
    uint8_t* saltedPin = NULL;
    uint8_t keyHash[PAIRING_HASH_LEN];
    size_t keyHashLen = 0;
    char saltHex[(PAIRING_SALT_LEN * 2) + 1];
    char* certHex = NULL;
    int ret = LI_PS_FAILED;

    if (!PltGenerateRandomData(salt, PAIRING_SALT_LEN)) {
        ret = LI_PS_CRYPTO_ERROR;
        goto cleanup;
    }
    pinLen = strlen(ctx->pin);
    if (pinLen > SIZE_MAX - PAIRING_SALT_LEN) {
        goto cleanup;
    }
    saltedPin = malloc(PAIRING_SALT_LEN + pinLen);
    if (saltedPin == NULL) {
        goto cleanup;
    }

    memcpy(saltedPin, salt, PAIRING_SALT_LEN);
    memcpy(saltedPin + PAIRING_SALT_LEN, ctx->pin, pinLen);

    if (!PltHashData(HASH_ALGORITHM_SHA256, saltedPin, PAIRING_SALT_LEN + pinLen, keyHash, &keyHashLen) ||
        keyHashLen < PAIRING_AES_KEY_LEN) {
        ret = LI_PS_CRYPTO_ERROR;
        goto cleanup;
    }
    memcpy(ctx->aesKey, keyHash, PAIRING_AES_KEY_LEN);

    hexEncodeInto(salt, PAIRING_SALT_LEN, saltHex);
    certHex = hexEncode((const uint8_t*)ctx->clientCertPem, strlen(ctx->clientCertPem));
    if (certHex == NULL) {
        goto cleanup;
    }

    // Use timeoutMs=0 because the host blocks on user PIN entry before responding
    ret = emitPairRequest(ctx,
                          nextRequest,
                          PAIRING_STAGE_CLIENTCHALLENGE_REQ,
                          false,
                          NULL,
                          0,
                          "phrase=getservercert&salt=%s&clientcert=%s",
                          saltHex,
                          certHex);

    // Once we've issued an initial request, we must tell the host if the pairing is aborted
    if (ret == LI_PS_SEND_REQ) {
        ctx->unpairNeeded = true;
    }

cleanup:
    freeZeroString(ctx->pin);
    ctx->pin = NULL;
    free(ctx->clientCertPem);
    ctx->clientCertPem = NULL;
    if (saltedPin != NULL) {
        PltSecureZero(saltedPin, PAIRING_SALT_LEN + pinLen);
        free(saltedPin);
    }
    PltSecureZero(keyHash, sizeof(keyHash));
    free(certHex);
    return ret;
}

static int handleGetServerCertStage(PPAIRING_CONTEXT ctx,
                                    PHTTP_REQUEST_DATA* nextRequest,
                                    const uint8_t* prevBody,
                                    size_t prevBodyLength) {
    XML_QUERY_TARGET targets[] = {
        { .tagName = "appversion" },
        { .tagName = "state" },
        { 0 }
    };
    int ret;

    ret = parseXmlResponse(prevBody, prevBodyLength, targets);
    if (ret != LI_PS_OK) {
        return ret;
    }

    if (!targets[0].found || targets[0].valueLen == 0 ||
        !validateAppVersionForPairing(targets[0].value)) {
        ret = LI_PS_INVALID_RESP;
        goto cleanup;
    }

    if (targets[1].found && strstr(targets[1].value, "MJOLNIR") != NULL &&
        strcmp(ctx->uniqueId, DEFAULT_UNIQUE_ID) != 0) {
        char* placeholderUid = strdup(DEFAULT_UNIQUE_ID);
        if (placeholderUid == NULL) {
            ret = LI_PS_FAILED;
            goto cleanup;
        }
        free(ctx->uniqueId);
        ctx->uniqueId = placeholderUid;
    }

    ret = emitGetServerCertRequest(ctx, nextRequest);

cleanup:
    resetXmlTargets(targets);
    return ret;
}

static int handleClientChallengeStage(PPAIRING_CONTEXT ctx,
                                      PHTTP_REQUEST_DATA* nextRequest,
                                      const uint8_t* prevBody,
                                      size_t prevBodyLength) {
    XML_QUERY_TARGET targets[] = {
        { .tagName = "paired" },
        { .tagName = "plaincert" },
        { 0 }
    };
    uint8_t* serverCertBytes = NULL;
    size_t serverCertLen = 0;
    uint8_t encryptedChallenge[PAIRING_CHALLENGE_LEN];
    size_t encLen = 0;
    char challengeHex[(PAIRING_CHALLENGE_LEN * 2) + 1];
    int ret;

    ret = parseXmlResponse(prevBody, prevBodyLength, targets);
    if (ret != LI_PS_OK) {
        ctx->unpairNeeded = false;
        return ret;
    }

    ret = checkPairedStatus(&targets[0], 1);
    if (ret != LI_PS_OK) {
        ctx->unpairNeeded = false;
        goto cleanup;
    }

    if (!targets[1].found || targets[1].valueLen == 0) {
        Limelog("Server likely already pairing\n");
        ret = LI_PS_ALREADY_IN_PROGRESS;
        goto cleanup;
    }

    if (!hexDecode(targets[1].value, targets[1].valueLen, &serverCertBytes, &serverCertLen) ||
        serverCertLen == 0 ||
        memchr(serverCertBytes, '\0', serverCertLen) != NULL) {
        Limelog("Failed to decode plaincert\n");
        ret = LI_PS_INVALID_RESP;
        goto cleanup;
    }

    ctx->serverCert = PltParsePemCertificate((const char*)serverCertBytes, serverCertLen);
    if (ctx->serverCert == NULL) {
        Limelog("Failed to parse plaincert\n");
        ret = LI_PS_INVALID_RESP;
        goto cleanup;
    }

    ctx->serverCertPem = (char*)serverCertBytes;
    serverCertBytes = NULL;

    if (ctx->expectedServerId != NULL) {
        PSERVER_IDENTITY certIdentity = NULL;
        int idStatus = LiComputeServerIdentityFromCert(ctx->serverCertPem,
                                                       ctx->serverAddress,
                                                       ctx->httpsPort,
                                                       &certIdentity);
        if ((idStatus != LI_SID_OK && idStatus != LI_SID_VERIFY_TRUST) ||
            certIdentity == NULL ||
            certIdentity->serverId == NULL ||
            strcmp(certIdentity->serverId, ctx->expectedServerId) != 0) {
            Limelog("Pairing certificate identity mismatch (status=%d)\n", idStatus);
            LiFreeServerIdentity(certIdentity);
            ret = LI_PS_SERVER_ID_MISMATCH;
            goto cleanup;
        }

        ctx->pinServerCert = (idStatus == LI_SID_OK);
        LiFreeServerIdentity(certIdentity);
    }

    if (!PltGenerateRandomData(ctx->randomChallenge, PAIRING_CHALLENGE_LEN)) {
        ret = LI_PS_CRYPTO_ERROR;
        goto cleanup;
    }
    if (!PltEncryptAesEcb(ctx->aesKey, PAIRING_AES_KEY_LEN,
                          ctx->randomChallenge, PAIRING_CHALLENGE_LEN,
                          encryptedChallenge, &encLen) ||
        encLen != PAIRING_CHALLENGE_LEN) {
        ret = LI_PS_CRYPTO_ERROR;
        goto cleanup;
    }

    hexEncodeInto(encryptedChallenge, encLen, challengeHex);
    ret = emitPairRequest(ctx,
                          nextRequest,
                          PAIRING_STAGE_SERVERCHALLENGERESP_REQ,
                          false,
                          NULL,
                          PAIRING_REQUEST_TIMEOUT_MS,
                          "clientchallenge=%s",
                          challengeHex);

cleanup:
    free(serverCertBytes);
    resetXmlTargets(targets);
    return ret;
}

static int handleServerChallengeRespStage(PPAIRING_CONTEXT ctx,
                                          PHTTP_REQUEST_DATA* nextRequest,
                                          const uint8_t* prevBody,
                                          size_t prevBodyLength) {
    XML_QUERY_TARGET targets[] = {
        { .tagName = "paired" },
        { .tagName = "challengeresponse" },
        { 0 }
    };
    uint8_t* encResp = NULL;
    size_t encRespLen = 0;
    uint8_t* plainResp = NULL;
    size_t plainRespLen = 0;
    uint8_t paddedHash[32];
    uint8_t encryptedHash[32];
    size_t encHashLen = 0;
    char respHex[(sizeof(encryptedHash) * 2) + 1];
    int ret;

    ret = parseXmlResponse(prevBody, prevBodyLength, targets);
    if (ret != LI_PS_OK) {
        return ret;
    }

    ret = checkPairedStatus(&targets[0], 2);
    if (ret != LI_PS_OK) {
        goto cleanup;
    }

    if (!targets[1].found ||
        !hexDecode(targets[1].value, targets[1].valueLen, &encResp, &encRespLen) ||
        encRespLen < PAIRING_HASH_LEN + PAIRING_CHALLENGE_LEN ||
        (encRespLen % 16) != 0) {
        Limelog("Invalid challengeresponse at stage #2\n");
        ret = LI_PS_INVALID_RESP;
        goto cleanup;
    }

    plainResp = malloc(encRespLen);
    if (plainResp == NULL) {
        ret = LI_PS_FAILED;
        goto cleanup;
    }

    if (!PltDecryptAesEcb(ctx->aesKey, PAIRING_AES_KEY_LEN,
                          encResp, encRespLen,
                          plainResp, &plainRespLen) ||
        plainRespLen < PAIRING_HASH_LEN + PAIRING_CHALLENGE_LEN) {
        ret = LI_PS_CRYPTO_ERROR;
        goto cleanup;
    }

    memcpy(ctx->serverResponse, plainResp, PAIRING_HASH_LEN);
    if (!PltGenerateRandomData(ctx->clientSecret, PAIRING_SECRET_LEN)) {
        ret = LI_PS_CRYPTO_ERROR;
        goto cleanup;
    }

    memset(paddedHash, 0, sizeof(paddedHash));
    ret = computeChallengeHash(ctx->clientCert, plainResp + PAIRING_HASH_LEN, ctx->clientSecret, paddedHash);
    if (ret != LI_PS_OK) {
        goto cleanup;
    }

    if (!PltEncryptAesEcb(ctx->aesKey, PAIRING_AES_KEY_LEN,
                          paddedHash, sizeof(paddedHash),
                          encryptedHash, &encHashLen) ||
        encHashLen != sizeof(encryptedHash)) {
        ret = LI_PS_CRYPTO_ERROR;
        goto cleanup;
    }

    hexEncodeInto(encryptedHash, encHashLen, respHex);
    ret = emitPairRequest(ctx,
                          nextRequest,
                          PAIRING_STAGE_CLIENTPAIRINGSECRET_REQ,
                          false,
                          NULL,
                          PAIRING_REQUEST_TIMEOUT_MS,
                          "serverchallengeresp=%s",
                          respHex);

cleanup:
    free(encResp);
    free(plainResp);
    resetXmlTargets(targets);
    return ret;
}

static int handleClientPairingSecretStage(PPAIRING_CONTEXT ctx,
                                          PHTTP_REQUEST_DATA* nextRequest,
                                          const uint8_t* prevBody,
                                          size_t prevBodyLength) {
    XML_QUERY_TARGET targets[] = {
        { .tagName = "paired" },
        { .tagName = "pairingsecret" },
        { 0 }
    };
    uint8_t* pairingSecret = NULL;
    size_t pairingSecretLen = 0;
    const uint8_t* serverSecret;
    const uint8_t* serverSignature;
    size_t serverSignatureLen;
    uint8_t expectedHash[PAIRING_HASH_LEN];
    uint8_t* clientSignature = NULL;
    size_t clientSignatureLen = 0;
    uint8_t* clientPairingSecret = NULL;
    char* secretHex = NULL;
    int ret;

    ret = parseXmlResponse(prevBody, prevBodyLength, targets);
    if (ret != LI_PS_OK) {
        return ret;
    }

    ret = checkPairedStatus(&targets[0], 3);
    if (ret != LI_PS_OK) {
        goto cleanup;
    }

    if (!targets[1].found ||
        !hexDecode(targets[1].value, targets[1].valueLen, &pairingSecret, &pairingSecretLen) ||
        pairingSecretLen <= PAIRING_SECRET_LEN) {
        Limelog("Invalid pairingsecret at stage #3\n");
        ret = LI_PS_INVALID_RESP;
        goto cleanup;
    }

    serverSecret = pairingSecret;
    serverSignature = pairingSecret + PAIRING_SECRET_LEN;
    serverSignatureLen = pairingSecretLen - PAIRING_SECRET_LEN;

    if (!PltVerifySignature(ctx->serverCert, serverSecret, PAIRING_SECRET_LEN, serverSignature, serverSignatureLen)) {
        Limelog("MITM detected\n");
        ret = LI_PS_CRYPTO_ERROR;
        goto cleanup;
    }

    ret = computeChallengeHash(ctx->serverCert, ctx->randomChallenge, serverSecret, expectedHash);
    if (ret != LI_PS_OK) {
        goto cleanup;
    }

    if (memcmp(expectedHash, ctx->serverResponse, PAIRING_HASH_LEN) != 0) {
        Limelog("Incorrect PIN\n");
        ret = LI_PS_INCORRECT_PIN;
        goto cleanup;
    }

    if (!PltSignData(ctx->clientKey, ctx->clientSecret, PAIRING_SECRET_LEN, &clientSignature, &clientSignatureLen)) {
        Limelog("Failed to sign client pairing secret\n");
        ret = LI_PS_CRYPTO_ERROR;
        goto cleanup;
    }

    if (clientSignatureLen > SIZE_MAX - PAIRING_SECRET_LEN) {
        ret = LI_PS_CRYPTO_ERROR;
        goto cleanup;
    }

    clientPairingSecret = malloc(PAIRING_SECRET_LEN + clientSignatureLen);
    if (clientPairingSecret == NULL) {
        ret = LI_PS_FAILED;
        goto cleanup;
    }

    memcpy(clientPairingSecret, ctx->clientSecret, PAIRING_SECRET_LEN);
    memcpy(clientPairingSecret + PAIRING_SECRET_LEN, clientSignature, clientSignatureLen);

    secretHex = hexEncode(clientPairingSecret, PAIRING_SECRET_LEN + clientSignatureLen);
    if (secretHex == NULL) {
        ret = LI_PS_FAILED;
        goto cleanup;
    }

    ret = emitPairRequest(ctx,
                          nextRequest,
                          PAIRING_STAGE_PAIRCHALLENGE_REQ,
                          false,
                          NULL,
                          PAIRING_REQUEST_TIMEOUT_MS,
                          "clientpairingsecret=%s",
                          secretHex);

cleanup:
    free(pairingSecret);
    free(clientSignature);
    free(clientPairingSecret);
    free(secretHex);
    resetXmlTargets(targets);
    return ret;
}

static int handlePairChallengeStage(PPAIRING_CONTEXT ctx,
                                    PHTTP_REQUEST_DATA* nextRequest,
                                    const uint8_t* prevBody,
                                    size_t prevBodyLength) {
    XML_QUERY_TARGET targets[] = {
        { .tagName = "paired" },
        { 0 }
    };
    int ret;

    ret = parseXmlResponse(prevBody, prevBodyLength, targets);
    if (ret != LI_PS_OK) {
        return ret;
    }

    ret = checkPairedStatus(&targets[0], 4);
    if (ret != LI_PS_OK) {
        goto cleanup;
    }

    ret = emitPairRequest(ctx,
                          nextRequest,
                          PAIRING_STAGE_COMPLETE,
                          true,
                          ctx->pinServerCert ? ctx->serverCertPem : NULL,
                          PAIRING_REQUEST_TIMEOUT_MS,
                          "phrase=pairchallenge");
    if (ret == LI_PS_SEND_REQ) {
        free(ctx->serverCertPem);
        ctx->serverCertPem = NULL;
    }

cleanup:
    resetXmlTargets(targets);
    return ret;
}

static int handleCompleteStage(const uint8_t* prevBody, size_t prevBodyLength) {
    XML_QUERY_TARGET targets[] = {
        { .tagName = "paired" },
        { 0 }
    };
    int ret;

    ret = parseXmlResponse(prevBody, prevBodyLength, targets);
    if (ret != LI_PS_OK) {
        return ret;
    }

    ret = checkPairedStatus(&targets[0], 5);

    resetXmlTargets(targets);
    return ret;
}

int LiNextPairingStep(PPAIRING_CONTEXT ctx, PHTTP_REQUEST_DATA* nextRequest, const uint8_t* prevBody, size_t prevBodyLength) {
    bool expectsPrevBody;
    int status;

    if (ctx == NULL || nextRequest == NULL) {
        return LI_PS_FAILED;
    }

    *nextRequest = NULL;

    // Pairing failed on the previous call, but we deferred the reporting
    // to issue an /unpair request. Report the terminal error now.
    if (ctx->stage == PAIRING_STAGE_TERMINAL) {
        return ctx->terminalStatus;
    }

    // Move to the terminal state after successfully issuing /unpair
    if (ctx->stage == PAIRING_STAGE_UNPAIR_COMPLETE) {
        return failTerminal(ctx, ctx->terminalStatus);
    }

    // Non-initial stages all require the previous body
    expectsPrevBody = (ctx->stage != PAIRING_STAGE_SERVERINFO_REQ &&
                       ctx->stage != PAIRING_STAGE_DIRECT_GETSERVERCERT_REQ);
    if (expectsPrevBody && (prevBody == NULL || prevBodyLength == 0)) {
        status = LI_PS_MISSING_RESP;
    }
    else {
        switch (ctx->stage) {
        case PAIRING_STAGE_SERVERINFO_REQ:
            status = handleServerInfoStage(ctx, nextRequest);
            break;
        case PAIRING_STAGE_DIRECT_GETSERVERCERT_REQ:
            status = emitGetServerCertRequest(ctx, nextRequest);
            break;
        case PAIRING_STAGE_GETSERVERCERT_REQ:
            status = handleGetServerCertStage(ctx, nextRequest, prevBody, prevBodyLength);
            break;
        case PAIRING_STAGE_CLIENTCHALLENGE_REQ:
            status = handleClientChallengeStage(ctx, nextRequest, prevBody, prevBodyLength);
            break;
        case PAIRING_STAGE_SERVERCHALLENGERESP_REQ:
            status = handleServerChallengeRespStage(ctx, nextRequest, prevBody, prevBodyLength);
            break;
        case PAIRING_STAGE_CLIENTPAIRINGSECRET_REQ:
            status = handleClientPairingSecretStage(ctx, nextRequest, prevBody, prevBodyLength);
            break;
        case PAIRING_STAGE_PAIRCHALLENGE_REQ:
            status = handlePairChallengeStage(ctx, nextRequest, prevBody, prevBodyLength);
            break;
        case PAIRING_STAGE_COMPLETE:
            status = handleCompleteStage(prevBody, prevBodyLength);
            break;
        default:
            LC_ASSERT(false);
            status = LI_PS_FAILED;
            break;
        }
    }

    if (status == LI_PS_SEND_REQ) {
        return LI_PS_SEND_REQ;
    }

    if (status == LI_PS_OK) {
        return failTerminal(ctx, LI_PS_OK);
    }

    return ctx->unpairNeeded ? failWithUnpair(ctx, nextRequest, status) : failTerminal(ctx, status);
}

char* LiGeneratePairingPin(void)
{
    uint16_t randPin;
    char* pinStr;

    // Use rejection sampling to get a range that is evenly
    // divisible by 10,000 to avoid modulo bias.
    do {
        if (!PltGenerateRandomData((unsigned char*)&randPin, sizeof(randPin))) {
            return NULL;
        }
    } while (randPin >= 60000);

    pinStr = malloc(DEFAULT_PAIRING_PIN_LEN + 1);
    if (pinStr == NULL) {
        return NULL;
    }

    snprintf(pinStr, DEFAULT_PAIRING_PIN_LEN + 1, "%04u", randPin % 10000);
    return pinStr;
}

void LiFreePairingPin(char* pin)
{
    freeZeroString(pin);
}

PCLIENT_KEYPAIR LiGenerateClientKeyPair(const CLIENT_KEYPAIR_CONFIG* config)
{
    const char* algo = (config != NULL && config->algorithm != NULL && config->algorithm[0] != '\0')
                           ? config->algorithm
                           : NULL;
    const char* param = (config != NULL && config->parameter != NULL && config->parameter[0] != '\0')
                            ? config->parameter
                            : NULL;
    const char* cn = (config != NULL && config->commonName != NULL && config->commonName[0] != '\0')
                         ? config->commonName
                         : DEFAULT_CLIENT_CERT_CN;
    uint32_t validityDays = (config != NULL && config->validityDays != 0)
                                ? config->validityDays
                                : DEFAULT_CLIENT_CERT_VALIDITY_DAYS;
    PPLT_PRIVATE_KEY key = NULL;
    char* certPem = NULL;
    char* keyPem = NULL;
    PCLIENT_KEYPAIR keyPair = NULL;

    if (validityDays > (uint32_t)INT_MAX) {
        Limelog("Invalid certificate validityDays: %u\n", validityDays);
        return NULL;
    }

    if (algo == NULL) {
        if (param != NULL) {
            Limelog("Ignoring key parameter without key algorithm: %s\n", param);
            return NULL;
        }
        key = PltGenerateRsaPrivateKey(DEFAULT_CLIENT_KEY_RSA_BITS);
    }
    else if (strcmp(algo, "RSA") == 0) {
        int bits = (param != NULL) ? atoi(param) : DEFAULT_CLIENT_KEY_RSA_BITS;
        if (bits <= 0) {
            Limelog("Invalid key parameter for RSA: %s\n", param);
            return NULL;
        }
        Limelog("Generating custom client key: RSA %d\n", bits);
        key = PltGenerateRsaPrivateKey(bits);
    }
    else if (strcmp(algo, "EC") == 0 || strcmp(algo, "ECDSA") == 0) {
        const char* curve = (param != NULL) ? param : DEFAULT_CLIENT_KEY_EC_CURVE;
        Limelog("Generating custom client key: EC %s\n", curve);
        key = PltGenerateEcPrivateKey(curve);
    }
    else {
        if (param != NULL) {
            Limelog("Unsupported key parameter for algorithm %s: %s\n", algo, param);
            return NULL;
        }
        Limelog("Generating custom client key: %s\n", algo);
        key = PltGenerateCustomPrivateKey(algo);
    }

    if (key == NULL) {
        Limelog("Failed to generate client key for algorithm %s\n", algo != NULL ? algo : "RSA");
        goto cleanup;
    }

    if (!PltGenerateSelfSignedCertAndKeyPem(key,
                                            cn,
                                            validityDays,
                                            &certPem,
                                            &keyPem)) {
        Limelog("Failed to sign newly generated client certificate\n");
        goto cleanup;
    }

    keyPair = calloc(1, sizeof(*keyPair));
    if (keyPair == NULL) {
        goto cleanup;
    }

    keyPair->clientCertPem = certPem;
    keyPair->clientKeyPem = keyPem;
    certPem = NULL;
    keyPem = NULL;

cleanup:
    PltFreePrivateKey(key);
    free(certPem);
    freeZeroString(keyPem);
    return keyPair;
}

void LiFreeClientKeyPair(PCLIENT_KEYPAIR keyPair)
{
    if (keyPair == NULL) {
        return;
    }

    free((void*)keyPair->clientCertPem);
    freeZeroString((char*)keyPair->clientKeyPem);
    free(keyPair);
}

static bool canonicalizeServerAddress(const char* address,
                                      char** canonicalAddrOut,
                                      char** verifyHostOut,
                                      bool* isIpLiteralOut) {
    size_t len;
    char* canonical = NULL;
    char* verifyHost = NULL;
    struct in_addr in4;
#ifdef AF_INET6
    struct in6_addr in6;
#endif

    if (address == NULL || address[0] == '\0') {
        return false;
    }

    len = strlen(address);
    for (size_t i = 0; i < len; i++) {
        unsigned char c = (unsigned char)address[i];
        if (c <= 0x20 || c >= 0x7F || c == '[' || c == ']') {
            return false;
        }
    }

    if (inet_pton(AF_INET, address, &in4) == 1) {
        char ip4Buf[INET_ADDRSTRLEN];
        if (inet_ntop(AF_INET, &in4, ip4Buf, sizeof(ip4Buf)) == NULL) {
            return false;
        }

        canonical = strdup(ip4Buf);
        verifyHost = strdup(ip4Buf);
        if (canonical == NULL || verifyHost == NULL) {
            free(canonical);
            free(verifyHost);
            return false;
        }

        *canonicalAddrOut = canonical;
        *verifyHostOut = verifyHost;
        *isIpLiteralOut = true;
        return true;
    }

#ifdef AF_INET6
    {
        const char* zoneSep = strchr(address, '%');
        const char* ipv6Part = address;
        char* ipv6Copy = NULL;
        bool isV6 = false;

        if (zoneSep != NULL) {
            size_t ipv6Len = (size_t)(zoneSep - address);
            if (ipv6Len == 0 || zoneSep[1] == '\0') {
                return false;
            }
            ipv6Copy = malloc(ipv6Len + 1);
            if (ipv6Copy == NULL) {
                return false;
            }
            memcpy(ipv6Copy, address, ipv6Len);
            ipv6Copy[ipv6Len] = '\0';
            ipv6Part = ipv6Copy;
        }

        if (inet_pton(AF_INET6, ipv6Part, &in6) == 1) {
            char ip6Buf[INET6_ADDRSTRLEN];
            isV6 = true;
            if (inet_ntop(AF_INET6, &in6, ip6Buf, sizeof(ip6Buf)) == NULL) {
                free(ipv6Copy);
                return false;
            }

            verifyHost = strdup(ip6Buf);
            if (zoneSep != NULL) {
                canonical = allocFormatString("[%s%s]", ip6Buf, zoneSep);
            }
            else {
                canonical = allocFormatString("[%s]", ip6Buf);
            }
        }

        free(ipv6Copy);

        if (isV6) {
            if (canonical == NULL || verifyHost == NULL) {
                free(canonical);
                free(verifyHost);
                return false;
            }

            *canonicalAddrOut = canonical;
            *verifyHostOut = verifyHost;
            *isIpLiteralOut = true;
            return true;
        }
    }
#endif

    // Reject unparsed colons (e.g., host:port or malformed IPv6)
    if (strchr(address, ':') != NULL) {
        return false;
    }

    // DNS hostname: lowercase ASCII and strip a single trailing root dot
    {
        size_t hostLen = len;
        if (hostLen > 0 && address[hostLen - 1] == '.') {
            hostLen--;
        }
        if (hostLen == 0) {
            return false;
        }

        canonical = malloc(hostLen + 1);
        if (canonical == NULL) {
            return false;
        }

        for (size_t i = 0; i < hostLen; i++) {
            canonical[i] = (char)tolower((unsigned char)address[i]);
        }
        canonical[hostLen] = '\0';

        verifyHost = strdup(canonical);
        if (verifyHost == NULL) {
            free(canonical);
            return false;
        }
    }

    *canonicalAddrOut = canonical;
    *verifyHostOut = verifyHost;
    *isIpLiteralOut = false;
    return true;
}

static int buildServerIdentity(bool isSelfSigned,
                               const unsigned char* spkiHash,
                               size_t spkiHashLen,
                               const char* canonicalAddr,
                               uint16_t httpsPort,
                               char* peerCertChainPem,
                               PSERVER_IDENTITY* identityOut) {
    char* caInput = NULL;
    char hashHex[(PAIRING_HASH_LEN * 2) + 1];
    char* serverId = NULL;
    PSERVER_IDENTITY out = NULL;
    unsigned char caHash[PAIRING_HASH_LEN];
    size_t caHashLen = 0;
    int status;

    if (isSelfSigned) {
        if (spkiHashLen != PAIRING_HASH_LEN) {
            free(peerCertChainPem);
            return LI_SID_CRYPTO_ERROR;
        }

        hexEncodeInto(spkiHash, spkiHashLen, hashHex);
        serverId = allocFormatString(LI_SID_PREFIX_SPKI "%s", hashHex);
        if (serverId == NULL) {
            free(peerCertChainPem);
            return LI_SID_FAILED;
        }

        status = LI_SID_OK;
    }
    else {
        if (canonicalAddr == NULL || httpsPort == 0) {
            free(peerCertChainPem);
            return LI_SID_FAILED;
        }

        caInput = allocFormatString("ca:%s:%u", canonicalAddr, (unsigned int)httpsPort);
        if (caInput == NULL) {
            free(peerCertChainPem);
            return LI_SID_FAILED;
        }

        if (!PltHashData(HASH_ALGORITHM_SHA256,
                         (const unsigned char*)caInput,
                         strlen(caInput),
                         caHash,
                         &caHashLen) ||
            caHashLen != PAIRING_HASH_LEN) {
            free(caInput);
            free(peerCertChainPem);
            return LI_SID_CRYPTO_ERROR;
        }
        free(caInput);

        hexEncodeInto(caHash, caHashLen, hashHex);
        serverId = allocFormatString(LI_SID_PREFIX_CA "%s", hashHex);
        if (serverId == NULL) {
            free(peerCertChainPem);
            return LI_SID_FAILED;
        }

        status = LI_SID_VERIFY_TRUST;
    }

    out = calloc(1, sizeof(*out));
    if (out == NULL) {
        free(serverId);
        free(peerCertChainPem);
        return LI_SID_FAILED;
    }

    out->serverId = serverId;
    out->peerCertChainPem = peerCertChainPem;
    *identityOut = out;
    return status;
}

static int mapTlsProbeError(int probeStatus) {
    if (probeStatus == PLT_TLS_PROBE_TLS_FAILED) {
        return LI_SID_TLS_FAILED;
    }
    if (probeStatus == PLT_TLS_PROBE_CRYPTO_ERROR) {
        return LI_SID_CRYPTO_ERROR;
    }
    if (probeStatus == PLT_TLS_PROBE_HOST_MISMATCH) {
        return LI_SID_HOST_MISMATCH;
    }
    return LI_SID_FAILED;
}

int LiFetchServerIdentity(const SERVER_IDENTITY_CONFIG* config, PSERVER_IDENTITY* identity)
{
    uint32_t effectiveTimeoutMs;
    uint64_t deadlineMs;
    uint64_t now;
    uint64_t remainingMs;
    uint64_t connectTimeoutSec;
    char* canonicalAddr = NULL;
    char* verifyHost = NULL;
    char* peerCertChainPem = NULL;
    bool isIpLiteral = false;
    bool socketsInitialized = false;
    struct sockaddr_storage addr;
    SOCKADDR_LEN addrLen = 0;
    SOCKET sock = INVALID_SOCKET;
    bool isSelfSigned = false;
    unsigned char hash[PAIRING_HASH_LEN];
    size_t hashLen = 0;
    int probeStatus;
    int result = LI_SID_FAILED;

    if (identity == NULL) {
        return LI_SID_FAILED;
    }

    *identity = NULL;

    if (config == NULL ||
        config->address == NULL || config->httpsPort == 0 ||
        config->clientCertPem == NULL || config->clientCertPem[0] == '\0' ||
        config->clientKeyPem == NULL || config->clientKeyPem[0] == '\0') {
        return LI_SID_FAILED;
    }

    if (!canonicalizeServerAddress(config->address, &canonicalAddr, &verifyHost, &isIpLiteral)) {
        return LI_SID_FAILED;
    }

    if (initializePlatformSockets() != 0) {
        result = LI_SID_CONNECT_FAILED;
        goto cleanup;
    }
    socketsInitialized = true;

    effectiveTimeoutMs = (config->timeoutMs != 0) ? config->timeoutMs : PAIRING_REQUEST_TIMEOUT_MS;
    deadlineMs = LiGetMillis() + effectiveTimeoutMs;

    if (resolveHostName(config->address, AF_UNSPEC, config->httpsPort, &addr, &addrLen) != 0) {
        result = LI_SID_CONNECT_FAILED;
        goto cleanup;
    }

    now = LiGetMillis();
    if (now >= deadlineMs) {
        result = LI_SID_CONNECT_FAILED;
        goto cleanup;
    }
    remainingMs = deadlineMs - now;
    connectTimeoutSec = (remainingMs + 999) / 1000;
    if (connectTimeoutSec < 1) {
        connectTimeoutSec = 1;
    }
    else if (connectTimeoutSec > (uint64_t)(INT_MAX / 1000)) {
        connectTimeoutSec = (uint64_t)(INT_MAX / 1000);
    }

    sock = connectTcpSocket(&addr, addrLen, config->httpsPort, (int)connectTimeoutSec);
    if (sock == INVALID_SOCKET) {
        result = LI_SID_CONNECT_FAILED;
        goto cleanup;
    }

    enableNoDelay(sock);

    now = LiGetMillis();
    if (now >= deadlineMs) {
        result = LI_SID_TLS_FAILED;
        goto cleanup;
    }
    remainingMs = deadlineMs - now;

    probeStatus = PltProbeServerTlsIdentity(sock,
                                            isIpLiteral ? NULL : canonicalAddr,
                                            verifyHost,
                                            isIpLiteral,
                                            config->clientCertPem,
                                            config->clientKeyPem,
                                            remainingMs > UINT32_MAX ? UINT32_MAX : (uint32_t)remainingMs,
                                            &isSelfSigned,
                                            hash,
                                            &hashLen,
                                            &peerCertChainPem);
    if (probeStatus != PLT_TLS_PROBE_OK) {
        result = mapTlsProbeError(probeStatus);
        goto cleanup;
    }

    result = buildServerIdentity(isSelfSigned,
                                 hash,
                                 hashLen,
                                 canonicalAddr,
                                 config->httpsPort,
                                 peerCertChainPem,
                                 identity);
    peerCertChainPem = NULL;

cleanup:
    if (sock != INVALID_SOCKET) {
        closeSocket(sock);
    }
    if (socketsInitialized) {
        cleanupPlatformSockets();
    }
    free(peerCertChainPem);
    free(verifyHost);
    free(canonicalAddr);
    return result;
}

int LiComputeServerIdentityFromCert(const char* certChainPem, const char* address, uint16_t httpsPort, PSERVER_IDENTITY* identity)
{
    char* canonicalAddr = NULL;
    char* verifyHost = NULL;
    char* normalizedCertChainPem = NULL;
    bool isIpLiteral = false;
    bool isSelfSigned = false;
    unsigned char hash[PAIRING_HASH_LEN];
    size_t hashLen = 0;
    int inspectStatus;
    int result = LI_SID_FAILED;

    if (identity == NULL) {
        return LI_SID_FAILED;
    }

    *identity = NULL;

    if (certChainPem == NULL || certChainPem[0] == '\0') {
        return LI_SID_FAILED;
    }

    if (address != NULL) {
        if (!canonicalizeServerAddress(address, &canonicalAddr, &verifyHost, &isIpLiteral)) {
            return LI_SID_FAILED;
        }
    }

    inspectStatus = PltInspectCertChainPem(certChainPem,
                                           strlen(certChainPem),
                                           verifyHost,
                                           isIpLiteral,
                                           &isSelfSigned,
                                           hash,
                                           &hashLen,
                                           &normalizedCertChainPem);
    if (inspectStatus != PLT_TLS_PROBE_OK) {
        result = mapTlsProbeError(inspectStatus);
        goto cleanup;
    }

    result = buildServerIdentity(isSelfSigned,
                                 hash,
                                 hashLen,
                                 canonicalAddr,
                                 httpsPort,
                                 normalizedCertChainPem,
                                 identity);
    normalizedCertChainPem = NULL;

cleanup:
    free(normalizedCertChainPem);
    free(verifyHost);
    free(canonicalAddr);
    return result;
}

void LiFreeServerIdentity(PSERVER_IDENTITY identity)
{
    if (identity == NULL) {
        return;
    }

    free((void*)identity->serverId);
    free((void*)identity->peerCertChainPem);
    free(identity);
}
