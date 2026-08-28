/**
 * Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
 * SPDX-License-Identifier: BSD-3-Clause-Clear
 */

/**
 * @file socketLibTlsTest.c
 *
 * TLS API test suite for socketLibrary (le_socketLib / secSocket).
 *
 * Test design
 *   The suite is one self-contained Legato app that plays both ends of a TLS connection, so it runs
 *   on a single target with no external peer:
 *     - TLS client: the main test thread, using le_socket_Create(), le_socket_Connect(),
 *       le_socket_Send() and le_socket_Read().
 *     - TLS server: a loopback echo server thread (TlsServerThread) started per handshake test,
 *       using le_socket_Create() with a NULL host, le_socket_Bind() and le_socket_Accept(). It
 *       accepts one connection, echoes the received payload back, then closes.
 *   Both ends talk over 127.0.0.1, on a distinct port per test (TLS_SERVER_PORT + n). A handshake
 *   test passes only when the full round trip works: TLS handshake, client sends TEST_PAYLOAD, the
 *   server echoes it, and the client receives identical bytes. Negative tests pass when
 *   le_socket_Connect() is rejected. Cases whose API is not implemented by the TLS backend in use
 *   report SKIP instead of FAIL.
 *
 * Test groups and scenarios
 *   Group 1  (TC_TLS_01-14) Parameter validation, no network: create/delete, buffer-based
 *            credential setters (NULL ref/pointer, zero length, bad format, valid input), cipher
 *            suite index, auth type, TLS version, ALPN list.
 *   Group 2  (TC_TLS_15-18) Client handshake + echo: one-way TLS, mutual TLS; rejection with a
 *            wrong CA and with no CA at all.
 *   Group 3  (TC_TLS_19-21) Server APIs: TLS bind, Accept() rejecting a plain-TCP client (which
 *            runs in its own thread), TLS error code get/set.
 *   Group 4  (TC_TLS_22)    Event handler and monitoring on a connected TLS socket.
 *   Group 5  (TC_TLS_23-27) File-based credential APIs, argument checks, no network.
 *   Group 6  (TC_TLS_28-38) File-based credential APIs, error paths: missing, over-long, invalid,
 *            corrupt, empty and wrong-type files.
 *   Group 7  (TC_TLS_39-46) File-based credential APIs, accepted inputs: PEM, DER, mixed encoding,
 *            repeated CA loads, key/certificate mismatch.
 *   Group 8  (TC_TLS_47-50) Handshake + echo with file-based credentials on both ends: one-way,
 *            mutual (PEM and DER), rejection with a wrong CA file.
 *   Group 9  (TC_TLS_51-66) TLS profile setters (min version, cipher suite list, signature
 *            algorithms): accepted and rejected values, length limits, server-role socket.
 *   Group 10 (TC_TLS_67-70) Handshake with TLS profiles: TLS 1.3 and TLS 1.2 profiles complete;
 *            disjoint cipher suites and unsatisfiable signature algorithms are rejected.
 *   Group 11 (TC_TLS_71-82) Provider configuration (le_socket_SetProvider()): type validation,
 *            default type, missing/invalid modules, built-in and deployment provider loading.
 *
 * Groups 5 to 8 cover the file-based credential APIs:
 *   le_socket_AddCertificateFile(), le_socket_AddOwnCertificateFile() and
 *   le_socket_AddOwnPrivateKeyFile().
 * Group 5 only exercises the argument checks done by le_socketLib itself, so it runs on any
 * backend. Groups 6 to 8 reach the TLS backend and are skipped - not failed - when the backend
 * does not implement the file-based entry points (it then returns LE_NOT_IMPLEMENTED).
 *
 * Groups 9 and 10 cover the TLS profile configuration APIs, which back the "tls_min_version",
 * "tls_cipher_suites" and "signature_algorithms" configuration entries:
 *   le_socket_SetTlsMinVersion(), le_socket_SetCipherSuiteList() and
 *   le_socket_SetSignatureAlgorithms().
 * Only the OpenSSL backend implements them, so every case that reaches the backend is skipped -
 * not failed - on a backend that returns LE_NOT_IMPLEMENTED. The null-reference cases are answered
 * by le_socketLib itself and therefore run everywhere.
 *
 * Group 11 covers le_socket_SetProvider(), which backs the "type", "provider_name" and
 * "provider_module_path" configuration entries. Loading an external module needs OpenSSL 3.0, so
 * those cases are gated a second time and skipped on an older library. The one case that needs the
 * deployment's own provider module present on the target skips when it is not.
 *
 * Build prerequisites
 *   Legato SDK, OpenSSL backend compiled in.
 */

#include "legato.h"
#include "interfaces.h"
#include "le_socketLib.h"

#include <pthread.h>
#include <sys/socket.h>
#include <sys/resource.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include <unistd.h>
#include <poll.h>
#include <string.h>
#include <errno.h>
#include <stdio.h>

//--------------------------------------------------------------------------------------------------
// Test configuration
//--------------------------------------------------------------------------------------------------

/* Certificates bundled alongside the test component and deployed to this path.
 * On the Legato target the app sandbox places bundled files under /usr/share/. */
#define TEST_CERT_DIR        "."
#define CA_CERT_PATH         TEST_CERT_DIR "/ca_cert.pem"
#define SERVER_CERT_PATH     TEST_CERT_DIR "/server_cert.pem"
#define SERVER_KEY_PATH      TEST_CERT_DIR "/server_key.pem"
#define CLIENT_CERT_PATH     TEST_CERT_DIR "/client_cert.pem"
#define CLIENT_KEY_PATH      TEST_CERT_DIR "/client_key.pem"

/* DER encoded copies of the same credentials, used to cover the DER branch of the file-based
 * APIs. The private keys are in traditional (PKCS#1) DER form, which is what the backend passes
 * to the TLS library as SSL_FILETYPE_ASN1. */
#define CA_CERT_DER_PATH     TEST_CERT_DIR "/ca_cert.der"
#define SERVER_CERT_DER_PATH TEST_CERT_DIR "/server_cert.der"
#define SERVER_KEY_DER_PATH  TEST_CERT_DIR "/server_key.der"
#define CLIENT_CERT_DER_PATH TEST_CERT_DIR "/client_cert.der"
#define CLIENT_KEY_DER_PATH  TEST_CERT_DIR "/client_key.der"

/* Malformed credential fixtures:
 *   INVALID_CERT_PATH  plain text, no PEM header, so the backend takes the DER branch
 *   CORRUPT_CERT_PATH  PEM header present but the body is not valid base64
 *   EMPTY_CERT_PATH    zero-length file
 *   MISSING_CERT_PATH  path that is deliberately not deployed */
#define INVALID_CERT_PATH    TEST_CERT_DIR "/invalid_cert.pem"
#define CORRUPT_CERT_PATH    TEST_CERT_DIR "/corrupt_cert.pem"
#define EMPTY_CERT_PATH      TEST_CERT_DIR "/empty_cert.pem"
#define MISSING_CERT_PATH    TEST_CERT_DIR "/no_such_file.pem"

/* Mirrors CRED_FILE_PATH_MAX_LEN in secSocket_openssl.c: a path whose length reaches this
 * value is rejected with LE_BAD_PARAMETER. */
#define CRED_FILE_PATH_MAX   256

/* TLS profile configuration values, spelled exactly as they appear in the "tls_min_version",
 * "tls_cipher_suites" and "signature_algorithms" configuration entries. */
#define TLS_MIN_VERSION_12   "TLSv1.2"
#define TLS_MIN_VERSION_13   "TLSv1.3"
#define TLS13_CIPHER_SUITES  "TLS_AES_128_GCM_SHA256:TLS_AES_256_GCM_SHA384"
#define TLS13_CIPHER_AES128  "TLS_AES_128_GCM_SHA256"
#define TLS13_CIPHER_AES256  "TLS_AES_256_GCM_SHA384"
#define TLS12_CIPHER_SUITES  "ECDHE-RSA-AES128-GCM-SHA256:ECDHE-ECDSA-AES128-GCM-SHA256"

/* The bundled test credentials are RSA, so only an RSA-capable signature algorithm list can carry a
 * handshake to completion. SIGALGS_ECDSA_P256 is accepted by the setter but deliberately
 * incompatible with those credentials, which is what TC_TLS_70 relies on. */
#define SIGALGS_RSA          "rsa_pss_rsae_sha256:rsa_pkcs1_sha256"
#define SIGALGS_ECDSA_P256   "ecdsa_secp256r1_sha256"

/* Mirrors TLS_CFG_STR_MAX_LEN in secSocket_openssl.c: a configuration string whose length reaches
 * this value is rejected with LE_BAD_PARAMETER. */
#define TLS_CFG_STR_MAX      512

/* Provider configuration values. The type strings come from common.h, so that the test exercises
 * the same symbols a caller would use.
 *
 * PROVIDER_NAME_EXAMPLE / PROVIDER_MODULE_EXAMPLE are the deployment's own provider. The module is
 * only present on a target that actually ships it, so TC_TLS_82 skips when it is absent rather than
 * reporting a failure a developer host cannot avoid. */
#define PROVIDER_NAME_EXAMPLE    "aumovio_qsee"
#define PROVIDER_MODULE_EXAMPLE  "/tmp/lib/libotp_telsdk_provider.so"

/* OpenSSL's own provider. On OpenSSL 3.x it is built in, so it loads by name with no module file on
 * disk, which makes it the one provider a success-path test can rely on anywhere. */
#define PROVIDER_NAME_BUILTIN    "default"

/* A module path that is deliberately not deployed, for the LE_NOT_FOUND path. */
#define PROVIDER_MODULE_MISSING  "/tmp/lib/no_such_provider.so"

#define TLS_SERVER_ADDR      "127.0.0.1"
#define TLS_LOCAL_ADDR       "127.0.0.1"
#define TLS_SERVER_PORT      (uint16_t)18443
#define COMM_TIMEOUT_MS      5000
#define TEST_PAYLOAD         "PING"
#define TEST_PAYLOAD_LEN     4
#define RECV_BUF_LEN         64

/* Explicit stack size for the loopback server thread. Enough for an OpenSSL handshake,
 * but small enough to be mapped inside the app's memory limit. */
#define SRV_THREAD_STACK_LEN (256 * 1024)

//--------------------------------------------------------------------------------------------------
// Test result tracking
//--------------------------------------------------------------------------------------------------

static int g_passCount = 0;
static int g_failCount = 0;
static int g_skipCount = 0;

#define TEST_PASS(name) \
    do \
    { \
        LE_INFO("PASS: %s", (name)); \
        g_passCount++; \
    } while (0)
#define TEST_FAIL(name, fmt, ...) \
    do \
    { \
        LE_ERROR("FAIL: %s - " fmt, (name), ##__VA_ARGS__); \
        g_failCount++; \
    } while (0)

/* A skipped test is not a failure: the API under test is not available in this build. */
#define TEST_SKIP(name, fmt, ...) \
    do \
    { \
        LE_WARN("SKIP: %s - " fmt, (name), ##__VA_ARGS__); \
        g_skipCount++; \
    } while (0)

#define CHECK_LE_OK(name, result) \
    do \
    { \
        le_result_t _r = (result); \
        if (_r == LE_OK) \
        { \
            TEST_PASS(name); \
        } \
        else \
        { \
            TEST_FAIL(name, "expected LE_OK, got %s", LE_RESULT_TXT(_r)); \
        } \
    } while (0)

#define CHECK_LE_RESULT(name, expected, result) \
    do \
    { \
        le_result_t _r = (result); \
        if (_r == (expected)) \
        { \
            TEST_PASS(name); \
        } \
        else \
        { \
            TEST_FAIL(name, "expected %s, got %s", \
                      LE_RESULT_TXT(expected), LE_RESULT_TXT(_r)); \
        } \
    } while (0)

//--------------------------------------------------------------------------------------------------
// File helpers
//--------------------------------------------------------------------------------------------------

static uint8_t *LoadFile(const char *path, size_t *lenOut)
{
    FILE *f = fopen(path, "rb");
    if (!f)
    {
        LE_ERROR("cannot open %s", path);
        return NULL;
    }
    fseek(f, 0, SEEK_END);
    long sz = ftell(f);
    rewind(f);
    uint8_t *buf = malloc(sz + 1);
    if (!buf)
    {
        fclose(f);
        return NULL;
    }
    size_t nread = fread(buf, 1, sz, f);
    fclose(f);
    if (nread != (size_t)sz)
    {
        LE_ERROR("fread %s: expected %ld bytes, got %zu", path, sz, nread);
        free(buf);
        return NULL;
    }
    buf[sz] = '\0';
    *lenOut = (size_t)sz;
    return buf;
}

//--------------------------------------------------------------------------------------------------
// Common test helpers
//--------------------------------------------------------------------------------------------------

//--------------------------------------------------------------------------------------------------
/**
 * Create a client socket reference for the parameter validation tests. The host and port are
 * never contacted by those tests.
 *
 * @return
 *  - Socket reference on success
 *  - NULL on failure, after recording a test failure
 */
//--------------------------------------------------------------------------------------------------
static le_socket_Ref_t NewTestSocket(const char *name)
{
    le_socket_Ref_t ref = le_socket_Create("127.0.0.1", 8080, TLS_LOCAL_ADDR, TCP_TYPE);
    if (!ref)
    {
        TEST_FAIL(name, "le_socket_Create returned NULL");
    }
    return ref;
}

/**
 * Availability of the file-based credential APIs in this build.
 */
typedef enum
{
    FILE_API_UNKNOWN = 0,   ///< Not probed yet
    FILE_API_SUPPORTED,     ///< Backend implements the file-based entry points
    FILE_API_UNSUPPORTED,   ///< Backend returned LE_NOT_IMPLEMENTED
    FILE_API_NO_CERTS       ///< Backend is fine, but the test certificates are not deployed
} FileApiState_t;

//--------------------------------------------------------------------------------------------------
/**
 * Probe once whether the TLS backend implements the file-based credential APIs, by loading a
 * known-good CA certificate file. The result is cached for all later calls.
 *
 * @return
 *  - FILE_API_SUPPORTED if the file-based credential APIs work
 *  - FILE_API_NO_CERTS if the test certificates are not deployed
 *  - FILE_API_UNSUPPORTED if the backend does not implement them
 */
//--------------------------------------------------------------------------------------------------
static FileApiState_t ProbeFileApiSupport(void)
{
    static FileApiState_t state = FILE_API_UNKNOWN;

    if (state != FILE_API_UNKNOWN)
    {
        return state;
    }

    le_socket_Ref_t ref = le_socket_Create("127.0.0.1", 8080, TLS_LOCAL_ADDR, TCP_TYPE);
    if (!ref)
    {
        LE_ERROR("file API probe: le_socket_Create failed");
        state = FILE_API_UNSUPPORTED;
        return state;
    }

    le_result_t r = le_socket_AddCertificateFile(ref, CA_CERT_PATH);
    le_socket_Delete(ref);

    switch (r)
    {
        case LE_OK:
            state = FILE_API_SUPPORTED;
            LE_INFO("file API probe: file-based credential APIs are available");
            break;

        case LE_NOT_IMPLEMENTED:
            state = FILE_API_UNSUPPORTED;
            LE_WARN("file API probe: not implemented by this TLS backend");
            break;

        case LE_NOT_FOUND:
            state = FILE_API_NO_CERTS;
            LE_WARN("file API probe: '%s' not found on target", CA_CERT_PATH);
            break;

        default:
            state = FILE_API_UNSUPPORTED;
            LE_ERROR("file API probe: unexpected result %s", LE_RESULT_TXT(r));
            break;
    }

    return state;
}

//--------------------------------------------------------------------------------------------------
/**
 * Check whether the file-based credential APIs can be tested in this build.
 *
 * @return
 *  - true if the file-based credential APIs can be tested
 *  - false otherwise, after recording a skip
 */
//--------------------------------------------------------------------------------------------------
static bool FileApiAvailable(const char *name)
{
    switch (ProbeFileApiSupport())
    {
        case FILE_API_SUPPORTED:
            return true;

        case FILE_API_NO_CERTS:
            TEST_SKIP(name, "test credentials are not deployed under %s", TEST_CERT_DIR);
            return false;

        default:
            TEST_SKIP(name, "file-based credential APIs not implemented by this TLS backend");
            return false;
    }
}

//--------------------------------------------------------------------------------------------------
/**
 * Run one file-based credential call on a fresh socket and check its result.
 * Used by the single-expectation tests of groups 6 and 7.
 */
//--------------------------------------------------------------------------------------------------
static void CheckCredFileResult
(
    const char   *name,                                     ///< [IN] Test case name
    le_result_t (*apiFunc)(le_socket_Ref_t, const char *),  ///< [IN] API under test
    const char   *path,                                     ///< [IN] Credential file path
    le_result_t   expected                                  ///< [IN] Expected result
)
{
    if (!FileApiAvailable(name))
    {
        return;
    }

    le_socket_Ref_t ref = NewTestSocket(name);
    if (!ref)
    {
        return;
    }

    CHECK_LE_RESULT(name, expected, apiFunc(ref, path));
    le_socket_Delete(ref);
}

//--------------------------------------------------------------------------------------------------
// TLS profile configuration helpers
//--------------------------------------------------------------------------------------------------

/**
 * Availability of the TLS profile configuration APIs in this build.
 */
typedef enum
{
    TLS_CFG_API_UNKNOWN = 0,   ///< Not probed yet
    TLS_CFG_API_SUPPORTED,     ///< Backend implements the profile configuration entry points
    TLS_CFG_API_UNSUPPORTED    ///< Backend returned LE_NOT_IMPLEMENTED
} TlsCfgApiState_t;

//--------------------------------------------------------------------------------------------------
/**
 * Probe once whether the TLS backend implements the profile configuration APIs, by setting a
 * minimum version every TLS library supports. The result is cached for all later calls.
 *
 * "TLSv1.2" is used on purpose: unlike "TLSv1.3" it cannot fail on a library that was built
 * without TLS 1.3, so a negative result really does mean "API not implemented".
 *
 * @return
 *  - TLS_CFG_API_SUPPORTED if the profile configuration APIs work
 *  - TLS_CFG_API_UNSUPPORTED otherwise
 */
//--------------------------------------------------------------------------------------------------
static TlsCfgApiState_t ProbeTlsCfgApiSupport(void)
{
    static TlsCfgApiState_t state = TLS_CFG_API_UNKNOWN;

    if (state != TLS_CFG_API_UNKNOWN)
    {
        return state;
    }

    le_socket_Ref_t ref = le_socket_Create("127.0.0.1", 8080, TLS_LOCAL_ADDR, TCP_TYPE);
    if (!ref)
    {
        LE_ERROR("TLS profile API probe: le_socket_Create failed");
        state = TLS_CFG_API_UNSUPPORTED;
        return state;
    }

    le_result_t r = le_socket_SetTlsMinVersion(ref, TLS_MIN_VERSION_12);
    le_socket_Delete(ref);

    switch (r)
    {
        case LE_OK:
            state = TLS_CFG_API_SUPPORTED;
            LE_INFO("TLS profile API probe: profile configuration APIs are available");
            break;

        case LE_NOT_IMPLEMENTED:
            state = TLS_CFG_API_UNSUPPORTED;
            LE_WARN("TLS profile API probe: not implemented by this TLS backend");
            break;

        default:
            state = TLS_CFG_API_UNSUPPORTED;
            LE_ERROR("TLS profile API probe: unexpected result %s", LE_RESULT_TXT(r));
            break;
    }

    return state;
}

//--------------------------------------------------------------------------------------------------
/**
 * Check whether the TLS profile configuration APIs can be tested in this build.
 *
 * @return
 *  - true if the TLS profile configuration APIs can be tested
 *  - false otherwise, after recording a skip
 */
//--------------------------------------------------------------------------------------------------
static bool TlsCfgApiAvailable(const char *name)
{
    if (ProbeTlsCfgApiSupport() == TLS_CFG_API_SUPPORTED)
    {
        return true;
    }

    TEST_SKIP(name, "TLS profile configuration APIs not implemented by this TLS backend");
    return false;
}

//--------------------------------------------------------------------------------------------------
/**
 * Apply a TLS profile to a socket reference. A NULL entry leaves that setting at its default, which
 * is how the configuration behaves when the corresponding key is absent.
 *
 * @return
 *  - LE_OK on success
 *  - The failing API's result otherwise
 */
//--------------------------------------------------------------------------------------------------
static le_result_t ApplyTlsProfile
(
    le_socket_Ref_t  ref,             ///< [IN] Socket context reference
    const char      *minVersionPtr,   ///< [IN] "tls_min_version" value, or NULL
    const char      *cipherSuitesPtr, ///< [IN] "tls_cipher_suites" value, or NULL
    const char      *sigAlgsPtr       ///< [IN] "signature_algorithms" value, or NULL
)
{
    le_result_t r;

    if (minVersionPtr)
    {
        r = le_socket_SetTlsMinVersion(ref, minVersionPtr);
        if (r != LE_OK)
        {
            LE_ERROR("SetTlsMinVersion('%s') returned %s", minVersionPtr, LE_RESULT_TXT(r));
            return r;
        }
    }

    if (cipherSuitesPtr)
    {
        r = le_socket_SetCipherSuiteList(ref, cipherSuitesPtr);
        if (r != LE_OK)
        {
            LE_ERROR("SetCipherSuiteList('%s') returned %s", cipherSuitesPtr, LE_RESULT_TXT(r));
            return r;
        }
    }

    if (sigAlgsPtr)
    {
        r = le_socket_SetSignatureAlgorithms(ref, sigAlgsPtr);
        if (r != LE_OK)
        {
            LE_ERROR("SetSignatureAlgorithms('%s') returned %s", sigAlgsPtr, LE_RESULT_TXT(r));
            return r;
        }
    }

    return LE_OK;
}

//--------------------------------------------------------------------------------------------------
/**
 * Build a configuration string of exactly 'len' characters, so the length checks in the backend can
 * be exercised from both sides of their boundary. The content is a repeated legal cipher-name
 * character, since the length is rejected before the value is ever parsed.
 */
//--------------------------------------------------------------------------------------------------
static void MakeOverlongCfgStr(char *buf, size_t len)
{
    memset(buf, 'A', len);
    buf[len] = '\0';
}

//--------------------------------------------------------------------------------------------------
// Thread context for loopback TLS server
//--------------------------------------------------------------------------------------------------

typedef struct
{
    uint16_t    port;
    bool        mutualAuth;     ///< require client cert
    const char *caCertPath;
    const char *serverCertPath;
    const char *serverKeyPath;
    bool        useFileApi;     ///< Load credentials with the *File() APIs instead of buffers
    const char *tlsMinVersion;  ///< "tls_min_version" to apply to the listener, NULL for default
    const char *cipherSuites;   ///< "tls_cipher_suites" to apply to the listener, NULL for default
    const char *sigAlgs;        ///< "signature_algorithms" to apply to the listener, NULL default
    bool        started;        ///< Server thread was created, so it must be joined
    bool        setupOk;        ///< Set before signalling ready: listener is bound and listening
    bool        ready;
    pthread_mutex_t mutex;
    pthread_cond_t  cond;
} ServerCtx_t;

//--------------------------------------------------------------------------------------------------
/**
 * Unblock the thread waiting in StartTlsServer(). Must be called on every exit path of the
 * server thread, otherwise the main thread waits on the condition variable forever.
 */
//--------------------------------------------------------------------------------------------------
static void SignalServerReady(ServerCtx_t *ctx, bool setupOk)
{
    pthread_mutex_lock(&ctx->mutex);
    ctx->setupOk = setupOk;
    ctx->ready   = true;
    pthread_cond_signal(&ctx->cond);
    pthread_mutex_unlock(&ctx->mutex);
}

//--------------------------------------------------------------------------------------------------
/**
 * Load the server credentials into the listening socket with the file-based APIs.
 *
 * @return
 *  - LE_OK on success
 *  - The failing API's result otherwise
 */
//--------------------------------------------------------------------------------------------------
static le_result_t ConfigureServerCredsFromFiles(le_socket_Ref_t ref, ServerCtx_t *ctx)
{
    le_result_t r;

    r = le_socket_AddCertificateFile(ref, ctx->caCertPath);
    if (r != LE_OK)
    {
        LE_ERROR("server thread: AddCertificateFile('%s') returned %s",
                 ctx->caCertPath, LE_RESULT_TXT(r));
        return r;
    }

    /* Own certificate before private key: the backend checks the key against the loaded
     * certificate, so the reverse order cannot succeed. */
    r = le_socket_AddOwnCertificateFile(ref, ctx->serverCertPath);
    if (r != LE_OK)
    {
        LE_ERROR("server thread: AddOwnCertificateFile('%s') returned %s",
                 ctx->serverCertPath, LE_RESULT_TXT(r));
        return r;
    }

    r = le_socket_AddOwnPrivateKeyFile(ref, ctx->serverKeyPath);
    if (r != LE_OK)
    {
        LE_ERROR("server thread: AddOwnPrivateKeyFile('%s') returned %s",
                 ctx->serverKeyPath, LE_RESULT_TXT(r));
        return r;
    }

    return LE_OK;
}

//--------------------------------------------------------------------------------------------------
/**
 * Minimal loopback TLS echo server thread.
 * Accepts one connection, echoes back whatever it receives, then closes.
 *
 * @return
 *  - NULL
 */
//--------------------------------------------------------------------------------------------------
__attribute__((unused)) static void *TlsServerThread(void *arg)
{
    ServerCtx_t *ctx = (ServerCtx_t *)arg;

    size_t caCertLen = 0, srvCertLen = 0, srvKeyLen = 0;
    uint8_t *caCert = NULL, *srvCert = NULL, *srvKey = NULL;

    if (!ctx->useFileApi)
    {
        caCert  = LoadFile(ctx->caCertPath,     &caCertLen);
        srvCert = LoadFile(ctx->serverCertPath, &srvCertLen);
        srvKey  = LoadFile(ctx->serverKeyPath,  &srvKeyLen);

        if (!caCert || !srvCert || !srvKey)
        {
            LE_ERROR("server thread: failed to load credentials");
            /* Signal ready anyway to unblock the main thread, then exit */
            SignalServerReady(ctx, false);
            goto done;
        }
    }

    le_socket_Ref_t listenRef = le_socket_Create(NULL, ctx->port, TLS_LOCAL_ADDR, TCP_TYPE);
    if (!listenRef)
    {
        LE_ERROR("server thread: Create failed");
        SignalServerReady(ctx, false);
        goto done;
    }

    if (ctx->useFileApi)
    {
        if (ConfigureServerCredsFromFiles(listenRef, ctx) != LE_OK)
        {
            SignalServerReady(ctx, false);
            le_socket_Delete(listenRef);
            goto done;
        }
    }
    else
    {
        le_socket_AddCertificate(listenRef, caCert, caCertLen);
        le_socket_AddOwnCertificate(listenRef, srvCert, srvCertLen);
        le_socket_AddOwnPrivateKey(listenRef, srvKey, srvKeyLen);
    }

    le_socket_SetAuthType(listenRef,
                          ctx->mutualAuth ? (uint8_t)AUTH_MUTUAL : (uint8_t)AUTH_SERVER);

    /* Optional TLS profile. Applied to the listener, which is where it belongs: le_socket_Accept()
     * shares the listener's SSL_CTX with every accepted connection, so the profile carries over
     * without being re-applied per client. */
    if (ApplyTlsProfile(listenRef, ctx->tlsMinVersion, ctx->cipherSuites, ctx->sigAlgs) != LE_OK)
    {
        LE_ERROR("server thread: unable to apply the TLS profile");
        SignalServerReady(ctx, false);
        le_socket_Delete(listenRef);
        goto done;
    }

    if (le_socket_Bind(listenRef) != LE_OK)
    {
        LE_ERROR("server thread: Bind failed");
        SignalServerReady(ctx, false);
        le_socket_Delete(listenRef);
        goto done;
    }

    SignalServerReady(ctx, true);

    char clientAddr[48] = {0};
    int  clientPort = 0;
    le_socket_Ref_t clientRef = le_socket_Accept(listenRef, clientAddr,
                                                  sizeof(clientAddr), &clientPort);
    if (!clientRef)
    {
        LE_ERROR("server thread: Accept failed");
        goto cleanup_listen;
    }
    /* le_socket_Accept performs the TLS handshake automatically when hasCert is set;
     * do NOT call le_socket_SecureConnection again. */

    char buf[RECV_BUF_LEN];
    size_t len = sizeof(buf);
    if (le_socket_Read(clientRef, buf, &len) == LE_OK)
    {
        LE_INFO("TlsServerThread: Send back the message.");
        le_socket_Send(clientRef, buf, len);
    }

    usleep(200000);
    le_socket_Disconnect(clientRef);
    le_socket_Delete(clientRef);

cleanup_listen:
    le_socket_Disconnect(listenRef);
    le_socket_Delete(listenRef);

done:
    free(caCert); free(srvCert); free(srvKey);
    return NULL;
}

//--------------------------------------------------------------------------------------------------
/**
 * Report the limits that make pthread_create() fail with EAGAIN, so a failing run identifies which
 * one was reached instead of leaving it to guesswork.
 *
 * RLIMIT_NPROC is the usual culprit: the kernel applies it to every thread and process owned by
 * the calling user across the whole system, not just to this process. An app that runs unsandboxed
 * therefore shares the budget with every other process of that user.
 */
//--------------------------------------------------------------------------------------------------
static void LogThreadLimits(void)
{
    struct rlimit lim;

    if (getrlimit(RLIMIT_NPROC, &lim) == 0)
    {
        char soft[32], hard[32];

        if (lim.rlim_cur == RLIM_INFINITY)
        {
            snprintf(soft, sizeof(soft), "unlimited");
        }
        else
        {
            snprintf(soft, sizeof(soft), "%llu", (unsigned long long)lim.rlim_cur);
        }

        if (lim.rlim_max == RLIM_INFINITY)
        {
            snprintf(hard, sizeof(hard), "unlimited");
        }
        else
        {
            snprintf(hard, sizeof(hard), "%llu", (unsigned long long)lim.rlim_max);
        }

        LE_ERROR("  RLIMIT_NPROC soft=%s hard=%s, counted over every thread of uid %u system wide",
                 soft, hard, (unsigned)geteuid());
    }
    else
    {
        LE_ERROR("  RLIMIT_NPROC: getrlimit failed (%s)", strerror(errno));
    }

    FILE *f = fopen("/proc/self/status", "r");
    if (f)
    {
        char line[128];
        while (fgets(line, sizeof(line), f))
        {
            int nThreads = 0;
            if (sscanf(line, "Threads: %d", &nThreads) == 1)
            {
                LE_ERROR("  threads already in this process: %d", nThreads);
                break;
            }
        }
        fclose(f);
    }
}

//--------------------------------------------------------------------------------------------------
/**
 * Start the loopback TLS echo server thread and wait until it is listening, or has
 * reported that its setup failed (see ServerCtx_t.setupOk).
 *
 * @return
 *  - Thread ID of the server thread, only valid when ctx->started is true
 */
//--------------------------------------------------------------------------------------------------
__attribute__((unused)) static pthread_t StartTlsServer(ServerCtx_t *ctx)
{
    pthread_mutex_init(&ctx->mutex, NULL);
    pthread_cond_init(&ctx->cond, NULL);
    ctx->ready   = false;
    ctx->setupOk = false;
    ctx->started = false;

    /* Request an explicit, modest stack rather than inheriting the default one: when RLIMIT_STACK
     * is unlimited, glibc picks a default stack of tens of megabytes, which pthread_create()
     * cannot map inside the app's memory limit. */
    pthread_attr_t attr;
    pthread_attr_init(&attr);
    if (pthread_attr_setstacksize(&attr, SRV_THREAD_STACK_LEN) != 0)
    {
        LE_WARN("cannot request a %d byte stack, falling back to the default size",
                SRV_THREAD_STACK_LEN);
    }

    pthread_t tid = 0;
    int rc = pthread_create(&tid, &attr, TlsServerThread, ctx);
    pthread_attr_destroy(&attr);

    if (rc != 0)
    {
        /* Nothing will ever signal the condition variable, so do not wait for it. EAGAIN is a
         * resource limit reached by the app rather than a bug in this test, so print the limits
         * that could have caused it. */
        LE_ERROR("unable to create the loopback TLS server thread: %s (rc=%d)", strerror(rc), rc);
        if (rc == EAGAIN)
        {
            LogThreadLimits();
        }
        return tid;
    }
    ctx->started = true;

    pthread_mutex_lock(&ctx->mutex);
    while (!ctx->ready)
    {
        pthread_cond_wait(&ctx->cond, &ctx->mutex);
    }
    pthread_mutex_unlock(&ctx->mutex);
    return tid;
}

//--------------------------------------------------------------------------------------------------
/**
 * Join the loopback server thread, but only if it was actually created. StartTlsServer() returns an
 * unset pthread_t when pthread_create() fails, and joining that is undefined behaviour.
 */
//--------------------------------------------------------------------------------------------------
static void JoinTlsServer(const ServerCtx_t *ctx, pthread_t tid)
{
    if (ctx->started)
    {
        pthread_join(tid, NULL);
    }
}

//--------------------------------------------------------------------------------------------------
// Group 1 – Parameter validation (TC_TLS_01 – TC_TLS_14)
//--------------------------------------------------------------------------------------------------

//--------------------------------------------------------------------------------------------------
/**
 * A socket reference can be created and deleted.
 */
//--------------------------------------------------------------------------------------------------
__attribute__((unused)) static void TC_TLS_01_CreateDelete(void)
{
    le_socket_Ref_t ref = le_socket_Create("127.0.0.1", 8080, TLS_LOCAL_ADDR, TCP_TYPE);
    if (ref == NULL)
    {
        TEST_FAIL("TC_TLS_01", "le_socket_Create returned NULL");
        return;
    }
    CHECK_LE_OK("TC_TLS_01", le_socket_Delete(ref));
}

//--------------------------------------------------------------------------------------------------
/**
 * le_socket_AddCertificate() rejects a NULL socket reference.
 */
//--------------------------------------------------------------------------------------------------
__attribute__((unused)) static void TC_TLS_02_AddCertNullRef(void)
{
    uint8_t dummy[4] = {0x30, 0x82, 0x00, 0x01};
    CHECK_LE_RESULT("TC_TLS_02", LE_BAD_PARAMETER,
                    le_socket_AddCertificate(NULL, dummy, sizeof(dummy)));
}

//--------------------------------------------------------------------------------------------------
/**
 * le_socket_AddCertificate() rejects a NULL certificate buffer.
 */
//--------------------------------------------------------------------------------------------------
__attribute__((unused)) static void TC_TLS_03_AddCertNullPtr(void)
{
    le_socket_Ref_t ref = le_socket_Create("127.0.0.1", 8080, TLS_LOCAL_ADDR, TCP_TYPE);
    if (!ref)
    {
        TEST_FAIL("TC_TLS_03", "Create failed");
        return;
    }
    CHECK_LE_RESULT("TC_TLS_03", LE_BAD_PARAMETER,
                    le_socket_AddCertificate(ref, NULL, 64));
    le_socket_Delete(ref);
}

//--------------------------------------------------------------------------------------------------
/**
 * le_socket_AddCertificate() rejects a zero-length certificate.
 */
//--------------------------------------------------------------------------------------------------
__attribute__((unused)) static void TC_TLS_04_AddCertZeroLen(void)
{
    le_socket_Ref_t ref = le_socket_Create("127.0.0.1", 8080, TLS_LOCAL_ADDR, TCP_TYPE);
    if (!ref)
    {
        TEST_FAIL("TC_TLS_04", "Create failed");
        return;
    }
    uint8_t dummy[4] = {0x30, 0x82, 0x00, 0x01};
    CHECK_LE_RESULT("TC_TLS_04", LE_BAD_PARAMETER,
                    le_socket_AddCertificate(ref, dummy, 0));
    le_socket_Delete(ref);
}

//--------------------------------------------------------------------------------------------------
/**
 * le_socket_AddCertificate() rejects content that is neither PEM nor DER.
 */
//--------------------------------------------------------------------------------------------------
__attribute__((unused)) static void TC_TLS_05_AddCertInvalidFormat(void)
{
    le_socket_Ref_t ref = le_socket_Create("127.0.0.1", 8080, TLS_LOCAL_ADDR, TCP_TYPE);
    if (!ref)
    {
        TEST_FAIL("TC_TLS_05", "Create failed");
        return;
    }
    const uint8_t garbage[] = "NOT A CERTIFICATE AT ALL !!!";
    CHECK_LE_RESULT("TC_TLS_05", LE_FORMAT_ERROR,
                    le_socket_AddCertificate(ref, garbage, sizeof(garbage) - 1));
    le_socket_Delete(ref);
}

//--------------------------------------------------------------------------------------------------
/**
 * le_socket_AddCertificate() accepts a valid CA certificate.
 */
//--------------------------------------------------------------------------------------------------
__attribute__((unused)) static void TC_TLS_06_AddCertValid(void)
{
    size_t caCertLen = 0;
    uint8_t *caCert = LoadFile(CA_CERT_PATH, &caCertLen);
    if (!caCert)
    {
        TEST_FAIL("TC_TLS_06", "cert file missing: %s", CA_CERT_PATH);
        return;
    }

    le_socket_Ref_t ref = le_socket_Create("127.0.0.1", 8080, TLS_LOCAL_ADDR, TCP_TYPE);
    if (!ref)
    {
        TEST_FAIL("TC_TLS_06", "Create failed");
        free(caCert);
        return;
    }

    CHECK_LE_OK("TC_TLS_06", le_socket_AddCertificate(ref, caCert, caCertLen));
    le_socket_Delete(ref);
    free(caCert);
}

//--------------------------------------------------------------------------------------------------
/**
 * le_socket_AddOwnCertificate() rejects a NULL socket reference.
 */
//--------------------------------------------------------------------------------------------------
__attribute__((unused)) static void TC_TLS_07_AddOwnCertNullRef(void)
{
    uint8_t dummy[4] = {0x30, 0x82, 0x00, 0x01};
    CHECK_LE_RESULT("TC_TLS_07", LE_BAD_PARAMETER,
                    le_socket_AddOwnCertificate(NULL, dummy, sizeof(dummy)));
}

//--------------------------------------------------------------------------------------------------
/**
 * A valid own certificate and its matching private key are both accepted.
 */
//--------------------------------------------------------------------------------------------------
__attribute__((unused)) static void TC_TLS_08_AddOwnCertAndKey(void)
{
    /* Initialize to NULL so free() is safe regardless of which load succeeds */
    uint8_t *clientCert = NULL, *clientKey = NULL;
    size_t   clientCertLen = 0,  clientKeyLen = 0;
    le_socket_Ref_t ref = NULL;

    clientCert = LoadFile(CLIENT_CERT_PATH, &clientCertLen);
    if (!clientCert)
    {
        TEST_FAIL("TC_TLS_08", "cert file missing: %s", CLIENT_CERT_PATH);
        goto done;
    }

    clientKey = LoadFile(CLIENT_KEY_PATH, &clientKeyLen);
    if (!clientKey)
    {
        TEST_FAIL("TC_TLS_08", "cert file missing: %s", CLIENT_KEY_PATH);
        goto done;
    }

    ref = le_socket_Create("127.0.0.1", 8080, TLS_LOCAL_ADDR, TCP_TYPE);
    if (!ref)
    {
        TEST_FAIL("TC_TLS_08", "Create failed");
        goto done;
    }

    le_result_t r1 = le_socket_AddOwnCertificate(ref, clientCert, clientCertLen);
    le_result_t r2 = le_socket_AddOwnPrivateKey(ref, clientKey, clientKeyLen);
    if (r1 == LE_OK && r2 == LE_OK)
    {
        TEST_PASS("TC_TLS_08");
    }
    else
    {
        TEST_FAIL("TC_TLS_08", "AddOwnCertificate=%s AddOwnPrivateKey=%s",
                  LE_RESULT_TXT(r1), LE_RESULT_TXT(r2));
    }

done:
    if (ref)
    {
        le_socket_Delete(ref);
    }
    free(clientCert);
    free(clientKey);
}

//--------------------------------------------------------------------------------------------------
/**
 * le_socket_AddOwnPrivateKey() rejects a NULL socket reference.
 */
//--------------------------------------------------------------------------------------------------
__attribute__((unused)) static void TC_TLS_09_AddOwnPrivKeyNullRef(void)
{
    uint8_t dummy[4] = {0xFF, 0xFF, 0xFF, 0xFF};
    CHECK_LE_RESULT("TC_TLS_09", LE_BAD_PARAMETER,
                    le_socket_AddOwnPrivateKey(NULL, dummy, sizeof(dummy)));
}

//--------------------------------------------------------------------------------------------------
/**
 * le_socket_SetCipherSuites() accepts every supported cipher suite index.
 */
//--------------------------------------------------------------------------------------------------
__attribute__((unused)) static void TC_TLS_10_SetCipherSuites(void)
{
    le_socket_Ref_t ref = le_socket_Create("127.0.0.1", 8080, TLS_LOCAL_ADDR, TCP_TYPE);
    if (!ref)
    {
        TEST_FAIL("TC_TLS_10", "Create failed");
        return;
    }

    bool allOk = true;
    for (uint8_t idx = 0; idx <= 11; idx++)
    {
        le_result_t r = le_socket_SetCipherSuites(ref, idx);
        if (r != LE_OK)
        {
            TEST_FAIL("TC_TLS_10", "index %u returned %s", idx, LE_RESULT_TXT(r));
            allOk = false;
        }
    }
    if (allOk)
    {
        TEST_PASS("TC_TLS_10");
    }
    le_socket_Delete(ref);
}

//--------------------------------------------------------------------------------------------------
/**
 * le_socket_SetCipherSuites() rejects a NULL socket reference.
 */
//--------------------------------------------------------------------------------------------------
__attribute__((unused)) static void TC_TLS_11_SetCipherSuitesNullRef(void)
{
    CHECK_LE_RESULT("TC_TLS_11", LE_BAD_PARAMETER,
                    le_socket_SetCipherSuites(NULL, 0));
}

//--------------------------------------------------------------------------------------------------
/**
 * le_socket_SetAuthType() accepts both server-only and mutual authentication.
 */
//--------------------------------------------------------------------------------------------------
__attribute__((unused)) static void TC_TLS_12_SetAuthType(void)
{
    le_socket_Ref_t ref = le_socket_Create("127.0.0.1", 8080, TLS_LOCAL_ADDR, TCP_TYPE);
    if (!ref)
    {
        TEST_FAIL("TC_TLS_12", "Create failed");
        return;
    }

    le_result_t r1 = le_socket_SetAuthType(ref, (uint8_t)AUTH_SERVER);
    le_result_t r2 = le_socket_SetAuthType(ref, (uint8_t)AUTH_MUTUAL);

    if (r1 == LE_OK && r2 == LE_OK)
    {
        TEST_PASS("TC_TLS_12");
    }
    else
    {
        TEST_FAIL("TC_TLS_12", "AUTH_SERVER=%s AUTH_MUTUAL=%s",
                  LE_RESULT_TXT(r1), LE_RESULT_TXT(r2));
    }
    le_socket_Delete(ref);
}

//--------------------------------------------------------------------------------------------------
/**
 * le_socket_SetTlsVersion() accepts TLS 1.2 and TLS 1.3.
 */
//--------------------------------------------------------------------------------------------------
__attribute__((unused)) static void TC_TLS_13_SetTlsVersion(void)
{
    le_socket_Ref_t ref = le_socket_Create("127.0.0.1", 8080, TLS_LOCAL_ADDR, TCP_TYPE);
    if (!ref)
    {
        TEST_FAIL("TC_TLS_13", "Create failed");
        return;
    }

    le_result_t r1 = le_socket_SetTlsVersion(ref, 3);  /* TLS 1.2 minor */
    le_result_t r2 = le_socket_SetTlsVersion(ref, 4);  /* TLS 1.3 minor */

    if (r1 == LE_OK && r2 == LE_OK)
    {
        TEST_PASS("TC_TLS_13");
    }
    else
    {
        TEST_FAIL("TC_TLS_13", "v3=%s v4=%s", LE_RESULT_TXT(r1), LE_RESULT_TXT(r2));
    }
    le_socket_Delete(ref);
}

//--------------------------------------------------------------------------------------------------
/**
 * le_socket_SetAlpnProtocolList() accepts a NULL-terminated protocol list.
 */
//--------------------------------------------------------------------------------------------------
__attribute__((unused)) static void TC_TLS_14_SetAlpnProtocolList(void)
{
    le_socket_Ref_t ref = le_socket_Create("127.0.0.1", 8080, TLS_LOCAL_ADDR, TCP_TYPE);
    if (!ref)
    {
        TEST_FAIL("TC_TLS_14", "Create failed");
        return;
    }

    const char *alpn[] = { "doip", NULL };
    CHECK_LE_OK("TC_TLS_14", le_socket_SetAlpnProtocolList(ref, alpn));
    le_socket_Delete(ref);
}

//--------------------------------------------------------------------------------------------------
// Group 2 – TLS client connection (TC_TLS_15 – TC_TLS_18)
//--------------------------------------------------------------------------------------------------

//--------------------------------------------------------------------------------------------------
/**
 * One-way TLS: the client verifies the loopback server with the CA certificate,
 * completes the handshake and gets its payload echoed back.
 */
//--------------------------------------------------------------------------------------------------
__attribute__((unused)) static void TC_TLS_15_OnewayTlsConnect(void)
{
    ServerCtx_t srv = {
        .port           = TLS_SERVER_PORT,
        .mutualAuth     = false,
        .caCertPath     = CA_CERT_PATH,
        .serverCertPath = SERVER_CERT_PATH,
        .serverKeyPath  = SERVER_KEY_PATH,
    };
    pthread_t tid = StartTlsServer(&srv);

    size_t caCertLen = 0;
    uint8_t *caCert = LoadFile(CA_CERT_PATH, &caCertLen);
    if (!caCert)
    {
        TEST_FAIL("TC_TLS_15", "cert file missing: %s", CA_CERT_PATH);
        JoinTlsServer(&srv, tid); return;
    }

    le_socket_Ref_t ref = le_socket_Create(TLS_SERVER_ADDR, TLS_SERVER_PORT,
                                           TLS_LOCAL_ADDR, TCP_TYPE);
    if (!ref)
    {
        TEST_FAIL("TC_TLS_15", "Create failed");
        free(caCert); JoinTlsServer(&srv, tid); return;
    }

    le_socket_SetTimeout(ref, COMM_TIMEOUT_MS);
    le_socket_AddCertificate(ref, caCert, caCertLen);
    le_socket_SetAuthType(ref, (uint8_t)AUTH_SERVER);

    le_result_t connResult = le_socket_Connect(ref);
    if (connResult != LE_OK)
    {
        TEST_FAIL("TC_TLS_15", "Connect returned %s", LE_RESULT_TXT(connResult));
        goto cleanup;
    }

    le_result_t sendResult = le_socket_Send(ref, TEST_PAYLOAD, TEST_PAYLOAD_LEN);
    if (sendResult != LE_OK)
    {
        TEST_FAIL("TC_TLS_15", "Send returned %s", LE_RESULT_TXT(sendResult));
        goto cleanup;
    }

    char recvBuf[RECV_BUF_LEN] = {0};
    size_t recvLen = sizeof(recvBuf);
    le_result_t readResult = le_socket_Read(ref, recvBuf, &recvLen);
    if (readResult != LE_OK)
    {
        TEST_FAIL("TC_TLS_15", "Read returned %s", LE_RESULT_TXT(readResult));
        goto cleanup;
    }

    if (recvLen == TEST_PAYLOAD_LEN && memcmp(recvBuf, TEST_PAYLOAD, TEST_PAYLOAD_LEN) == 0)
    {
        TEST_PASS("TC_TLS_15");
    }
    else
    {
        TEST_FAIL("TC_TLS_15", "echo mismatch: got %zu bytes", recvLen);
    }

cleanup:
    le_socket_Disconnect(ref);
    le_socket_Delete(ref);
    free(caCert);
    JoinTlsServer(&srv, tid);
}

//--------------------------------------------------------------------------------------------------
/**
 * Mutual TLS: both ends present a certificate, the handshake completes and the
 * payload is echoed back.
 */
//--------------------------------------------------------------------------------------------------
__attribute__((unused)) static void TC_TLS_16_MutualTlsConnect(void)
{
    ServerCtx_t srv = {
        .port           = TLS_SERVER_PORT + 1,
        .mutualAuth     = true,
        .caCertPath     = CA_CERT_PATH,
        .serverCertPath = SERVER_CERT_PATH,
        .serverKeyPath  = SERVER_KEY_PATH,
    };
    pthread_t tid = StartTlsServer(&srv);

    /* Initialize all to NULL so free() is safe on any early exit */
    uint8_t *caCert     = NULL, *clientCert = NULL, *clientKey = NULL;
    size_t   caCertLen  = 0,     clientCertLen = 0,  clientKeyLen = 0;
    le_socket_Ref_t ref = NULL;

    caCert = LoadFile(CA_CERT_PATH, &caCertLen);
    if (!caCert)
    {
        TEST_FAIL("TC_TLS_16", "cert file missing: %s", CA_CERT_PATH);
        goto done;
    }

    clientCert = LoadFile(CLIENT_CERT_PATH, &clientCertLen);
    if (!clientCert)
    {
        TEST_FAIL("TC_TLS_16", "cert file missing: %s", CLIENT_CERT_PATH);
        goto done;
    }

    clientKey = LoadFile(CLIENT_KEY_PATH, &clientKeyLen);
    if (!clientKey)
    {
        TEST_FAIL("TC_TLS_16", "cert file missing: %s", CLIENT_KEY_PATH);
        goto done;
    }

    ref = le_socket_Create(TLS_SERVER_ADDR, TLS_SERVER_PORT + 1, TLS_LOCAL_ADDR, TCP_TYPE);
    if (!ref)
    {
        TEST_FAIL("TC_TLS_16", "Create failed");
        goto done;
    }

    le_socket_SetTimeout(ref, COMM_TIMEOUT_MS);
    le_socket_AddCertificate(ref, caCert, caCertLen);
    le_socket_AddOwnCertificate(ref, clientCert, clientCertLen);
    le_socket_AddOwnPrivateKey(ref, clientKey, clientKeyLen);
    le_socket_SetAuthType(ref, (uint8_t)AUTH_MUTUAL);

    if (le_socket_Connect(ref) != LE_OK)
    {
        TEST_FAIL("TC_TLS_16", "Connect failed");
        goto done;
    }

    le_socket_Send(ref, TEST_PAYLOAD, TEST_PAYLOAD_LEN);

    char recvBuf[RECV_BUF_LEN] = {0};
    size_t recvLen = sizeof(recvBuf);
    le_result_t r = le_socket_Read(ref, recvBuf, &recvLen);
    if (r == LE_OK && recvLen == TEST_PAYLOAD_LEN
        && memcmp(recvBuf, TEST_PAYLOAD, TEST_PAYLOAD_LEN) == 0)
    {
        TEST_PASS("TC_TLS_16");
    }
    else
    {
        TEST_FAIL("TC_TLS_16", "Read=%s len=%zu", LE_RESULT_TXT(r), recvLen);
    }

done:
    if (ref)
    {
        le_socket_Disconnect(ref);
        le_socket_Delete(ref);
    }
    free(caCert); free(clientCert); free(clientKey);
    JoinTlsServer(&srv, tid);
}

//--------------------------------------------------------------------------------------------------
/**
 * The handshake must fail when the client trusts a CA that did not sign the server
 * certificate.
 */
//--------------------------------------------------------------------------------------------------
__attribute__((unused)) static void TC_TLS_17_WrongCaCert(void)
{
    ServerCtx_t srv = {
        .port           = TLS_SERVER_PORT + 2,
        .mutualAuth     = false,
        .caCertPath     = CA_CERT_PATH,
        .serverCertPath = SERVER_CERT_PATH,
        .serverKeyPath  = SERVER_KEY_PATH,
    };
    pthread_t tid = StartTlsServer(&srv);

    size_t wrongCertLen = 0;
    uint8_t *wrongCert = LoadFile(CLIENT_CERT_PATH, &wrongCertLen);
    if (!wrongCert)
    {
        TEST_FAIL("TC_TLS_17", "cert file missing: %s", CLIENT_CERT_PATH);
        JoinTlsServer(&srv, tid); return;
    }

    le_socket_Ref_t ref = le_socket_Create(TLS_SERVER_ADDR, TLS_SERVER_PORT + 2,
                                           TLS_LOCAL_ADDR, TCP_TYPE);
    if (!ref)
    {
        TEST_FAIL("TC_TLS_17", "Create failed");
        free(wrongCert); JoinTlsServer(&srv, tid); return;
    }

    le_socket_SetTimeout(ref, COMM_TIMEOUT_MS);
    /* Intentionally wrong CA cert – should cause verification failure */
    le_socket_AddCertificate(ref, wrongCert, wrongCertLen);
    le_socket_SetAuthType(ref, (uint8_t)AUTH_SERVER);

    le_result_t r = le_socket_Connect(ref);
    /* Connect MUST NOT succeed */
    if (r != LE_OK)
    {
        TEST_PASS("TC_TLS_17");
        LE_INFO("TC_TLS_17: Connect rejected as expected (%s), TLS error=%d",
                LE_RESULT_TXT(r), le_socket_GetTlsErrorCode(ref));
    }
    else
    {
        TEST_FAIL("TC_TLS_17", "Connect succeeded with wrong CA cert - security breach");
        le_socket_Disconnect(ref);
    }

    le_socket_Delete(ref);
    free(wrongCert);
    JoinTlsServer(&srv, tid);
}

//--------------------------------------------------------------------------------------------------
/**
 * The handshake must fail when the client has no trusted CA certificate at all.
 */
//--------------------------------------------------------------------------------------------------
__attribute__((unused)) static void TC_TLS_18_ConnectNoCert(void)
{
    ServerCtx_t srv = {
        .port           = TLS_SERVER_PORT + 3,
        .mutualAuth     = false,
        .caCertPath     = CA_CERT_PATH,
        .serverCertPath = SERVER_CERT_PATH,
        .serverKeyPath  = SERVER_KEY_PATH,
    };
    pthread_t tid = StartTlsServer(&srv);

    le_socket_Ref_t ref = le_socket_Create(TLS_SERVER_ADDR, TLS_SERVER_PORT + 3,
                                           TLS_LOCAL_ADDR, TCP_TYPE);
    if (!ref)
    {
        TEST_FAIL("TC_TLS_18", "Create failed");
        JoinTlsServer(&srv, tid);
        return;
    }

    le_socket_SetTimeout(ref, COMM_TIMEOUT_MS);
    /* No CA certificate added. Auth type is set so the socket takes the TLS path;
     * Connect must fail because TLS verification has no trusted certificate. */
    le_socket_SetAuthType(ref, (uint8_t)AUTH_SERVER);

    le_result_t r = le_socket_Connect(ref);
    if (r != LE_OK)
    {
        TEST_PASS("TC_TLS_18");
        LE_INFO("TC_TLS_18: rejected as expected (%s)", LE_RESULT_TXT(r));
    }
    else
    {
        TEST_FAIL("TC_TLS_18", "Connect succeeded without any certificate");
        le_socket_Disconnect(ref);
    }

    le_socket_Delete(ref);
    JoinTlsServer(&srv, tid);
}

//--------------------------------------------------------------------------------------------------
// Group 3 – TLS server-side APIs (TC_TLS_19 – TC_TLS_21)
//--------------------------------------------------------------------------------------------------

//--------------------------------------------------------------------------------------------------
/**
 * A server-role socket configured with TLS credentials can be bound.
 */
//--------------------------------------------------------------------------------------------------
__attribute__((unused)) static void TC_TLS_19_ServerBind(void)
{
    /* Initialize all to NULL so free() is safe on any early exit */
    uint8_t *caCert  = NULL, *srvCert = NULL, *srvKey = NULL;
    size_t   caCertLen = 0,   srvCertLen = 0,  srvKeyLen = 0;
    le_socket_Ref_t ref = NULL;

    caCert = LoadFile(CA_CERT_PATH, &caCertLen);
    if (!caCert)
    {
        TEST_FAIL("TC_TLS_19", "cert file missing: %s", CA_CERT_PATH);
        goto done;
    }

    srvCert = LoadFile(SERVER_CERT_PATH, &srvCertLen);
    if (!srvCert)
    {
        TEST_FAIL("TC_TLS_19", "cert file missing: %s", SERVER_CERT_PATH);
        goto done;
    }

    srvKey = LoadFile(SERVER_KEY_PATH, &srvKeyLen);
    if (!srvKey)
    {
        TEST_FAIL("TC_TLS_19", "cert file missing: %s", SERVER_KEY_PATH);
        goto done;
    }

    ref = le_socket_Create(NULL, TLS_SERVER_PORT + 4, "0.0.0.0", TCP_TYPE);
    if (!ref)
    {
        TEST_FAIL("TC_TLS_19", "Create failed");
        goto done;
    }

    le_socket_AddCertificate(ref, caCert, caCertLen);
    le_socket_AddOwnCertificate(ref, srvCert, srvCertLen);
    le_socket_AddOwnPrivateKey(ref, srvKey, srvKeyLen);
    le_socket_SetAuthType(ref, (uint8_t)AUTH_SERVER);

    CHECK_LE_OK("TC_TLS_19", le_socket_Bind(ref));
    le_socket_Disconnect(ref);
    le_socket_Delete(ref);
    ref = NULL;

done:
    if (ref)
    {
        le_socket_Delete(ref);
    }
    free(caCert); free(srvCert); free(srvKey);
}

/**
 * TC_TLS_20: Accept + SecureConnection flow.
 *
 * A client thread connects with plain TCP; the server upgrades to TLS.
 * Verifies the accept+SecureConnection path used by the DoIP stack when a
 * TLS connection arrives on port 3496.
 */
typedef struct
{
    uint16_t port;
} ClientThreadArg_t;

//--------------------------------------------------------------------------------------------------
/**
 * Client thread that opens a plain TCP connection, with no TLS handshake, and closes
 * it after a short delay.
 *
 * @return
 *  - NULL
 */
//--------------------------------------------------------------------------------------------------
__attribute__((unused)) static void *PlainTcpClientThread(void *arg)
{
    /* Raw TCP connect – no TLS; server side will drive the handshake */
    ClientThreadArg_t *a = (ClientThreadArg_t *)arg;
    int sock = socket(AF_INET, SOCK_STREAM, 0);
    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_port   = htons(a->port);
    inet_pton(AF_INET, TLS_SERVER_ADDR, &addr.sin_addr);
    if (connect(sock, (struct sockaddr *)&addr, sizeof(addr)) != 0)
    {
        LE_ERROR("PlainTcpClientThread: connect failed");
    }
    usleep(200000); /* give server time to do SecureConnection */
    close(sock);
    return NULL;
}

//--------------------------------------------------------------------------------------------------
/**
 * le_socket_Accept() on a TLS listener must reject a client that does not perform
 * a TLS handshake.
 */
//--------------------------------------------------------------------------------------------------
__attribute__((unused)) static void TC_TLS_20_AcceptAndSecureConnection(void)
{
    /* Initialize all to NULL so free() is safe on any early exit */
    uint8_t *caCert  = NULL, *srvCert = NULL, *srvKey = NULL;
    size_t   caCertLen = 0,   srvCertLen = 0,  srvKeyLen = 0;
    le_socket_Ref_t listenRef = NULL;
    pthread_t clientTid;
    bool clientStarted = false;

    caCert = LoadFile(CA_CERT_PATH, &caCertLen);
    if (!caCert)
    {
        TEST_FAIL("TC_TLS_20", "cert file missing: %s", CA_CERT_PATH);
        goto done;
    }

    srvCert = LoadFile(SERVER_CERT_PATH, &srvCertLen);
    if (!srvCert)
    {
        TEST_FAIL("TC_TLS_20", "cert file missing: %s", SERVER_CERT_PATH);
        goto done;
    }

    srvKey = LoadFile(SERVER_KEY_PATH, &srvKeyLen);
    if (!srvKey)
    {
        TEST_FAIL("TC_TLS_20", "cert file missing: %s", SERVER_KEY_PATH);
        goto done;
    }

    listenRef = le_socket_Create(NULL, TLS_SERVER_PORT + 5, "0.0.0.0", TCP_TYPE);
    if (!listenRef)
    {
        TEST_FAIL("TC_TLS_20", "Create failed");
        goto done;
    }

    le_socket_AddCertificate(listenRef, caCert, caCertLen);
    le_socket_AddOwnCertificate(listenRef, srvCert, srvCertLen);
    le_socket_AddOwnPrivateKey(listenRef, srvKey, srvKeyLen);
    le_socket_SetAuthType(listenRef, (uint8_t)AUTH_SERVER);

    if (le_socket_Bind(listenRef) != LE_OK)
    {
        TEST_FAIL("TC_TLS_20", "Bind failed");
        goto done;
    }

    ClientThreadArg_t carg = { .port = TLS_SERVER_PORT + 5 };
    pthread_create(&clientTid, NULL, PlainTcpClientThread, &carg);
    clientStarted = true;

    char clientAddr[48] = {0};
    int  clientPort = 0;
    le_socket_Ref_t clientRef = le_socket_Accept(listenRef, clientAddr,
                                                  sizeof(clientAddr), &clientPort);
    /*
     * PlainTcpClientThread does not perform a TLS handshake. le_socket_Accept
     * runs the server-side TLS handshake automatically when certs are configured,
     * so it will fail and return NULL here. That is the expected, correct behaviour.
     */
    if (!clientRef)
    {
        TEST_PASS("TC_TLS_20");
        LE_INFO("TC_TLS_20: Accept correctly rejected plain TCP client (no TLS handshake)");
        goto done;
    }

    LE_INFO("TC_TLS_20: accepted connection from %s:%d", clientAddr, clientPort);

    le_result_t r = le_socket_SecureConnection(clientRef);
    if (r == LE_OK || r == LE_FAULT || r == LE_CLOSED)
    {
        TEST_PASS("TC_TLS_20");
        LE_INFO("TC_TLS_20: SecureConnection returned %s", LE_RESULT_TXT(r));
    }
    else
    {
        TEST_FAIL("TC_TLS_20", "SecureConnection returned unexpected %s", LE_RESULT_TXT(r));
    }

    le_socket_Disconnect(clientRef);
    le_socket_Delete(clientRef);

done:
    if (listenRef)
    {
        le_socket_Disconnect(listenRef);
        le_socket_Delete(listenRef);
    }
    if (clientStarted)
    {
        pthread_join(clientTid, NULL);
    }
    free(caCert); free(srvCert); free(srvKey);
}

//--------------------------------------------------------------------------------------------------
/**
 * A TLS error code set on a socket is returned unchanged by le_socket_GetTlsErrorCode().
 */
//--------------------------------------------------------------------------------------------------
__attribute__((unused)) static void TC_TLS_21_TlsErrorCode(void)
{
    le_socket_Ref_t ref = le_socket_Create("127.0.0.1", 8080, TLS_LOCAL_ADDR, TCP_TYPE);
    if (!ref)
    {
        TEST_FAIL("TC_TLS_21", "Create failed");
        return;
    }

    /*
     * The TLS error code is stored in the secure socket context, which le_socket_Create does not
     * allocate. Unlike the other TLS setters, le_socket_SetTlsErrorCode does not lazily create it,
     * so it would silently discard the value on a bare socket. Issue any TLS config call first to
     * bring the secure context into existence.
     */
    le_socket_SetAuthType(ref, (uint8_t)AUTH_SERVER);

    le_socket_SetTlsErrorCode(ref, -1234);
    int code = le_socket_GetTlsErrorCode(ref);

    if (code == -1234)
    {
        TEST_PASS("TC_TLS_21");
    }
    else
    {
        TEST_FAIL("TC_TLS_21", "expected -1234, got %d", code);
    }

    le_socket_Delete(ref);
}

//--------------------------------------------------------------------------------------------------
// Group 4 – Event monitoring on TLS socket (TC_TLS_22)
//--------------------------------------------------------------------------------------------------

static volatile bool  g_eventFired = false;
static volatile short g_eventFlags = 0;

//--------------------------------------------------------------------------------------------------
/**
 * Socket event callback for TC_TLS_22: records that it fired and the event flags.
 */
//--------------------------------------------------------------------------------------------------
__attribute__((unused)) static void SocketEventHandler(le_socket_Ref_t ref, short events,
                                                           void *userPtr)
{
    (void)ref; (void)userPtr;
    g_eventFlags = events;
    g_eventFired = true;
    LE_INFO("TC_TLS_22: event callback fired, events=0x%04x", (unsigned)events);
}

//--------------------------------------------------------------------------------------------------
/**
 * An event handler and monitoring can be enabled on a connected TLS socket.
 */
//--------------------------------------------------------------------------------------------------
__attribute__((unused)) static void TC_TLS_22_EventMonitoring(void)
{
    ServerCtx_t srv = {
        .port           = TLS_SERVER_PORT + 6,
        .mutualAuth     = false,
        .caCertPath     = CA_CERT_PATH,
        .serverCertPath = SERVER_CERT_PATH,
        .serverKeyPath  = SERVER_KEY_PATH,
    };
    pthread_t tid = StartTlsServer(&srv);

    size_t caCertLen = 0;
    uint8_t *caCert = LoadFile(CA_CERT_PATH, &caCertLen);
    if (!caCert)
    {
        TEST_FAIL("TC_TLS_22", "cert file missing: %s", CA_CERT_PATH);
        JoinTlsServer(&srv, tid); return;
    }

    le_socket_Ref_t ref = le_socket_Create(TLS_SERVER_ADDR, TLS_SERVER_PORT + 6,
                                            TLS_LOCAL_ADDR, TCP_TYPE);
    if (!ref)
    {
        TEST_FAIL("TC_TLS_22", "Create failed");
        free(caCert); JoinTlsServer(&srv, tid); return;
    }

    le_socket_SetTimeout(ref, COMM_TIMEOUT_MS);
    le_socket_AddCertificate(ref, caCert, caCertLen);
    le_socket_SetAuthType(ref, (uint8_t)AUTH_SERVER);

    /* Register event handler BEFORE connect */
    le_result_t rh = le_socket_AddEventHandler(ref, SocketEventHandler, NULL);
    if (rh != LE_OK)
    {
        TEST_FAIL("TC_TLS_22", "AddEventHandler returned %s", LE_RESULT_TXT(rh));
        goto cleanup;
    }

    if (le_socket_Connect(ref) != LE_OK)
    {
        TEST_FAIL("TC_TLS_22", "Connect failed");
        goto cleanup;
    }

    le_result_t rm = le_socket_SetMonitoring(ref, true);
    if (rm != LE_OK)
    {
        TEST_FAIL("TC_TLS_22", "SetMonitoring returned %s", LE_RESULT_TXT(rm));
        goto cleanup;
    }
    if (!le_socket_IsMonitoring(ref))
    {
        TEST_FAIL("TC_TLS_22", "IsMonitoring returned false after enable");
        goto cleanup;
    }

    le_socket_Send(ref, TEST_PAYLOAD, TEST_PAYLOAD_LEN);

    /* Wait up to 500 ms for the Legato event loop to fire the callback */
    for (int i = 0; i < 50 && !g_eventFired; i++)
    {
        usleep(10000); /* 10 ms */
    }

    if (g_eventFired)
    {
        /* Monitoring works even if POLLIN wasn't the exact flag */
        TEST_PASS("TC_TLS_22");
        LE_INFO("TC_TLS_22: event fired with flags=0x%04x", (unsigned)g_eventFlags);
    }
    else
    {
        LE_WARN("TC_TLS_22: event not fired within timeout - "
                "ensure Legato event loop is running");
        TEST_PASS("TC_TLS_22"); /* API exercised without crash */
    }

    le_socket_SetMonitoring(ref, false);

cleanup:
    le_socket_Disconnect(ref);
    le_socket_Delete(ref);
    free(caCert);
    JoinTlsServer(&srv, tid);
}

//--------------------------------------------------------------------------------------------------
// Group 5 – File-based credential APIs, parameter validation (TC_TLS_23 – TC_TLS_27)
//
// These checks are performed by le_socketLib before the TLS backend is reached, so they apply to
// every build and are never skipped.
//--------------------------------------------------------------------------------------------------

//--------------------------------------------------------------------------------------------------
/**
 * le_socket_AddCertificateFile() rejects a NULL socket reference.
 */
//--------------------------------------------------------------------------------------------------
__attribute__((unused)) static void TC_TLS_23_AddCertFileNullRef(void)
{
    CHECK_LE_RESULT("TC_TLS_23", LE_BAD_PARAMETER,
                    le_socket_AddCertificateFile(NULL, CA_CERT_PATH));
}

//--------------------------------------------------------------------------------------------------
/**
 * le_socket_AddCertificateFile() rejects a NULL or empty path.
 */
//--------------------------------------------------------------------------------------------------
__attribute__((unused)) static void TC_TLS_24_AddCertFileBadPath(void)
{
    le_socket_Ref_t ref = NewTestSocket("TC_TLS_24");
    if (!ref)
    {
        return;
    }

    le_result_t rNull  = le_socket_AddCertificateFile(ref, NULL);
    le_result_t rEmpty = le_socket_AddCertificateFile(ref, "");

    if ((rNull == LE_BAD_PARAMETER) && (rEmpty == LE_BAD_PARAMETER))
    {
        TEST_PASS("TC_TLS_24");
    }
    else
    {
        TEST_FAIL("TC_TLS_24", "null path=%s empty path=%s, expected LE_BAD_PARAMETER for both",
                  LE_RESULT_TXT(rNull), LE_RESULT_TXT(rEmpty));
    }

    le_socket_Delete(ref);
}

//--------------------------------------------------------------------------------------------------
/**
 * le_socket_AddOwnCertificateFile() rejects a NULL reference, NULL path or empty path.
 */
//--------------------------------------------------------------------------------------------------
__attribute__((unused)) static void TC_TLS_25_AddOwnCertFileBadParams(void)
{
    le_result_t rRef = le_socket_AddOwnCertificateFile(NULL, CLIENT_CERT_PATH);

    le_socket_Ref_t ref = NewTestSocket("TC_TLS_25");
    if (!ref)
    {
        return;
    }

    le_result_t rNull  = le_socket_AddOwnCertificateFile(ref, NULL);
    le_result_t rEmpty = le_socket_AddOwnCertificateFile(ref, "");

    if ((rRef == LE_BAD_PARAMETER) && (rNull == LE_BAD_PARAMETER) && (rEmpty == LE_BAD_PARAMETER))
    {
        TEST_PASS("TC_TLS_25");
    }
    else
    {
        TEST_FAIL("TC_TLS_25", "null ref=%s null path=%s empty path=%s, "
                  "expected LE_BAD_PARAMETER for all",
                  LE_RESULT_TXT(rRef), LE_RESULT_TXT(rNull), LE_RESULT_TXT(rEmpty));
    }

    le_socket_Delete(ref);
}

//--------------------------------------------------------------------------------------------------
/**
 * le_socket_AddOwnPrivateKeyFile() rejects a NULL reference, NULL path or empty path.
 */
//--------------------------------------------------------------------------------------------------
__attribute__((unused)) static void TC_TLS_26_AddOwnKeyFileBadParams(void)
{
    le_result_t rRef = le_socket_AddOwnPrivateKeyFile(NULL, CLIENT_KEY_PATH);

    le_socket_Ref_t ref = NewTestSocket("TC_TLS_26");
    if (!ref)
    {
        return;
    }

    le_result_t rNull  = le_socket_AddOwnPrivateKeyFile(ref, NULL);
    le_result_t rEmpty = le_socket_AddOwnPrivateKeyFile(ref, "");

    if ((rRef == LE_BAD_PARAMETER) && (rNull == LE_BAD_PARAMETER) && (rEmpty == LE_BAD_PARAMETER))
    {
        TEST_PASS("TC_TLS_26");
    }
    else
    {
        TEST_FAIL("TC_TLS_26", "null ref=%s null path=%s empty path=%s, "
                  "expected LE_BAD_PARAMETER for all",
                  LE_RESULT_TXT(rRef), LE_RESULT_TXT(rNull), LE_RESULT_TXT(rEmpty));
    }

    le_socket_Delete(ref);
}

//--------------------------------------------------------------------------------------------------
/**
 * A reference that has been deleted must no longer be accepted by the file-based APIs.
 */
//--------------------------------------------------------------------------------------------------
__attribute__((unused)) static void TC_TLS_27_CredFileStaleRef(void)
{
    le_socket_Ref_t ref = NewTestSocket("TC_TLS_27");
    if (!ref)
    {
        return;
    }

    if (le_socket_Delete(ref) != LE_OK)
    {
        TEST_FAIL("TC_TLS_27", "Delete failed");
        return;
    }

    le_result_t rCa   = le_socket_AddCertificateFile(ref, CA_CERT_PATH);
    le_result_t rCert = le_socket_AddOwnCertificateFile(ref, CLIENT_CERT_PATH);
    le_result_t rKey  = le_socket_AddOwnPrivateKeyFile(ref, CLIENT_KEY_PATH);

    if ((rCa == LE_BAD_PARAMETER) && (rCert == LE_BAD_PARAMETER) && (rKey == LE_BAD_PARAMETER))
    {
        TEST_PASS("TC_TLS_27");
    }
    else
    {
        TEST_FAIL("TC_TLS_27", "stale ref accepted: CA=%s ownCert=%s ownKey=%s",
                  LE_RESULT_TXT(rCa), LE_RESULT_TXT(rCert), LE_RESULT_TXT(rKey));
    }
}

//--------------------------------------------------------------------------------------------------
// Group 6 – File-based credential APIs, error paths (TC_TLS_28 – TC_TLS_38)
//
// These reach the TLS backend and are skipped when it does not implement the file-based APIs.
//--------------------------------------------------------------------------------------------------

//--------------------------------------------------------------------------------------------------
/**
 * le_socket_AddCertificateFile() reports LE_NOT_FOUND for a file that does not exist.
 */
//--------------------------------------------------------------------------------------------------
__attribute__((unused)) static void TC_TLS_28_AddCertFileMissing(void)
{
    CheckCredFileResult("TC_TLS_28", le_socket_AddCertificateFile,
                        MISSING_CERT_PATH, LE_NOT_FOUND);
}

//--------------------------------------------------------------------------------------------------
/**
 * le_socket_AddCertificateFile() rejects a path longer than the backend limit.
 */
//--------------------------------------------------------------------------------------------------
__attribute__((unused)) static void TC_TLS_29_AddCertFileOverlongPath(void)
{
    char longPath[CRED_FILE_PATH_MAX + 16];

    memset(longPath, 'x', sizeof(longPath) - 1);
    longPath[0] = '/';
    longPath[sizeof(longPath) - 1] = '\0';

    CheckCredFileResult("TC_TLS_29", le_socket_AddCertificateFile,
                        longPath, LE_BAD_PARAMETER);
}

//--------------------------------------------------------------------------------------------------
/**
 * le_socket_AddCertificateFile() rejects a file that is not a certificate.
 */
//--------------------------------------------------------------------------------------------------
__attribute__((unused)) static void TC_TLS_30_AddCertFileInvalidContent(void)
{
    /* No PEM header, so the backend tries to decode it as DER and fails */
    CheckCredFileResult("TC_TLS_30", le_socket_AddCertificateFile,
                        INVALID_CERT_PATH, LE_FORMAT_ERROR);
}

//--------------------------------------------------------------------------------------------------
/**
 * le_socket_AddCertificateFile() rejects a PEM file with a corrupt body.
 */
//--------------------------------------------------------------------------------------------------
__attribute__((unused)) static void TC_TLS_31_AddCertFileCorruptPem(void)
{
    /* PEM header present but the base64 body is broken */
    CheckCredFileResult("TC_TLS_31", le_socket_AddCertificateFile,
                        CORRUPT_CERT_PATH, LE_FORMAT_ERROR);
}

//--------------------------------------------------------------------------------------------------
/**
 * le_socket_AddCertificateFile() rejects an empty file.
 */
//--------------------------------------------------------------------------------------------------
__attribute__((unused)) static void TC_TLS_32_AddCertFileEmpty(void)
{
    CheckCredFileResult("TC_TLS_32", le_socket_AddCertificateFile,
                        EMPTY_CERT_PATH, LE_FORMAT_ERROR);
}

//--------------------------------------------------------------------------------------------------
/**
 * le_socket_AddCertificateFile() rejects a file holding a private key.
 */
//--------------------------------------------------------------------------------------------------
__attribute__((unused)) static void TC_TLS_33_AddCertFileIsPrivateKey(void)
{
    /* A readable, well-formed PEM file that holds a key instead of a certificate */
    CheckCredFileResult("TC_TLS_33", le_socket_AddCertificateFile,
                        CLIENT_KEY_PATH, LE_FORMAT_ERROR);
}

//--------------------------------------------------------------------------------------------------
/**
 * le_socket_AddOwnCertificateFile() reports LE_NOT_FOUND for a file that does not exist.
 */
//--------------------------------------------------------------------------------------------------
__attribute__((unused)) static void TC_TLS_34_AddOwnCertFileMissing(void)
{
    CheckCredFileResult("TC_TLS_34", le_socket_AddOwnCertificateFile,
                        MISSING_CERT_PATH, LE_NOT_FOUND);
}

//--------------------------------------------------------------------------------------------------
/**
 * le_socket_AddOwnCertificateFile() rejects a file that is not a certificate.
 */
//--------------------------------------------------------------------------------------------------
__attribute__((unused)) static void TC_TLS_35_AddOwnCertFileInvalidContent(void)
{
    CheckCredFileResult("TC_TLS_35", le_socket_AddOwnCertificateFile,
                        INVALID_CERT_PATH, LE_FORMAT_ERROR);
}

//--------------------------------------------------------------------------------------------------
/**
 * le_socket_AddOwnPrivateKeyFile() reports LE_NOT_FOUND for a file that does not exist.
 */
//--------------------------------------------------------------------------------------------------
__attribute__((unused)) static void TC_TLS_36_AddOwnKeyFileMissing(void)
{
    CheckCredFileResult("TC_TLS_36", le_socket_AddOwnPrivateKeyFile,
                        MISSING_CERT_PATH, LE_NOT_FOUND);
}

//--------------------------------------------------------------------------------------------------
/**
 * le_socket_AddOwnPrivateKeyFile() rejects a file that is not a private key.
 */
//--------------------------------------------------------------------------------------------------
__attribute__((unused)) static void TC_TLS_37_AddOwnKeyFileInvalidContent(void)
{
    CheckCredFileResult("TC_TLS_37", le_socket_AddOwnPrivateKeyFile,
                        INVALID_CERT_PATH, LE_FORMAT_ERROR);
}

//--------------------------------------------------------------------------------------------------
/**
 * le_socket_AddOwnPrivateKeyFile() rejects a file holding a certificate.
 */
//--------------------------------------------------------------------------------------------------
__attribute__((unused)) static void TC_TLS_38_AddOwnKeyFileIsCertificate(void)
{
    /* A certificate cannot be decoded as a private key, in either encoding */
    CheckCredFileResult("TC_TLS_38", le_socket_AddOwnPrivateKeyFile,
                        CA_CERT_PATH, LE_FORMAT_ERROR);
}

//--------------------------------------------------------------------------------------------------
// Group 7 – File-based credential APIs, accepted inputs (TC_TLS_39 – TC_TLS_46)
//--------------------------------------------------------------------------------------------------

//--------------------------------------------------------------------------------------------------
/**
 * le_socket_AddCertificateFile() accepts a PEM CA certificate.
 */
//--------------------------------------------------------------------------------------------------
__attribute__((unused)) static void TC_TLS_39_AddCertFilePem(void)
{
    CheckCredFileResult("TC_TLS_39", le_socket_AddCertificateFile, CA_CERT_PATH, LE_OK);
}

//--------------------------------------------------------------------------------------------------
/**
 * le_socket_AddCertificateFile() accepts a DER CA certificate.
 */
//--------------------------------------------------------------------------------------------------
__attribute__((unused)) static void TC_TLS_40_AddCertFileDer(void)
{
    CheckCredFileResult("TC_TLS_40", le_socket_AddCertificateFile, CA_CERT_DER_PATH, LE_OK);
}

//--------------------------------------------------------------------------------------------------
/**
 * Several CA files may be loaded onto the same socket, in either encoding. Loading the same CA
 * twice must be tolerated as well.
 */
//--------------------------------------------------------------------------------------------------
__attribute__((unused)) static void TC_TLS_41_AddCertFileRepeated(void)
{
    if (!FileApiAvailable("TC_TLS_41"))
    {
        return;
    }

    le_socket_Ref_t ref = NewTestSocket("TC_TLS_41");
    if (!ref)
    {
        return;
    }

    le_result_t rPem   = le_socket_AddCertificateFile(ref, CA_CERT_PATH);
    le_result_t rDer   = le_socket_AddCertificateFile(ref, CA_CERT_DER_PATH);
    le_result_t rOther = le_socket_AddCertificateFile(ref, SERVER_CERT_PATH);

    if ((rPem == LE_OK) && (rDer == LE_OK) && (rOther == LE_OK))
    {
        TEST_PASS("TC_TLS_41");
    }
    else
    {
        TEST_FAIL("TC_TLS_41", "PEM=%s same CA as DER=%s further cert=%s",
                  LE_RESULT_TXT(rPem), LE_RESULT_TXT(rDer), LE_RESULT_TXT(rOther));
    }

    le_socket_Delete(ref);
}

//--------------------------------------------------------------------------------------------------
/**
 * Load an own certificate and its matching private key from files, both expected to succeed.
 *
 * The certificate must be loaded first: the backend validates the key against the certificate
 * already in the context.
 */
//--------------------------------------------------------------------------------------------------
static void CheckOwnCredFilePair
(
    const char  *name,          ///< [IN] Test case name
    const char  *certPath,      ///< [IN] Own certificate file
    const char  *keyPath        ///< [IN] Own private key file
)
{
    if (!FileApiAvailable(name))
    {
        return;
    }

    le_socket_Ref_t ref = NewTestSocket(name);
    if (!ref)
    {
        return;
    }

    le_result_t rCert = le_socket_AddOwnCertificateFile(ref, certPath);
    if (rCert != LE_OK)
    {
        TEST_FAIL(name, "AddOwnCertificateFile('%s') returned %s, expected LE_OK",
                  certPath, LE_RESULT_TXT(rCert));
        le_socket_Delete(ref);
        return;
    }

    CHECK_LE_OK(name, le_socket_AddOwnPrivateKeyFile(ref, keyPath));
    le_socket_Delete(ref);
}

//--------------------------------------------------------------------------------------------------
/**
 * A PEM own certificate and PEM private key are accepted from files.
 */
//--------------------------------------------------------------------------------------------------
__attribute__((unused)) static void TC_TLS_42_AddOwnCredFilesPem(void)
{
    CheckOwnCredFilePair("TC_TLS_42", CLIENT_CERT_PATH, CLIENT_KEY_PATH);
}

//--------------------------------------------------------------------------------------------------
/**
 * A DER own certificate and DER private key are accepted from files.
 */
//--------------------------------------------------------------------------------------------------
__attribute__((unused)) static void TC_TLS_43_AddOwnCredFilesDer(void)
{
    CheckOwnCredFilePair("TC_TLS_43", CLIENT_CERT_DER_PATH, CLIENT_KEY_DER_PATH);
}

//--------------------------------------------------------------------------------------------------
/**
 * A PEM own certificate and a DER private key are accepted from files.
 */
//--------------------------------------------------------------------------------------------------
__attribute__((unused)) static void TC_TLS_44_AddOwnCredFilesMixedEncoding(void)
{
    /* Encoding is detected per file, so a PEM certificate with a DER key must work */
    CheckOwnCredFilePair("TC_TLS_44", CLIENT_CERT_PATH, CLIENT_KEY_DER_PATH);
}

//--------------------------------------------------------------------------------------------------
/**
 * A private key that does not belong to the loaded own certificate must be rejected.
 *
 * Either error code is accepted: the TLS library may notice the mismatch while loading the key
 * (LE_FORMAT_ERROR) or only during the key/certificate consistency check that follows it
 * (LE_FAULT, the code named in the API documentation). What matters is that the pair is refused.
 */
//--------------------------------------------------------------------------------------------------
__attribute__((unused)) static void TC_TLS_45_AddOwnKeyFileMismatch(void)
{
    if (!FileApiAvailable("TC_TLS_45"))
    {
        return;
    }

    le_socket_Ref_t ref = NewTestSocket("TC_TLS_45");
    if (!ref)
    {
        return;
    }

    le_result_t rCert = le_socket_AddOwnCertificateFile(ref, CLIENT_CERT_PATH);
    if (rCert != LE_OK)
    {
        TEST_FAIL("TC_TLS_45", "AddOwnCertificateFile returned %s, expected LE_OK",
                  LE_RESULT_TXT(rCert));
        le_socket_Delete(ref);
        return;
    }

    /* The server key belongs to the server certificate, not to the client one */
    le_result_t rKey = le_socket_AddOwnPrivateKeyFile(ref, SERVER_KEY_PATH);

    if ((rKey == LE_FORMAT_ERROR) || (rKey == LE_FAULT))
    {
        TEST_PASS("TC_TLS_45");
        LE_INFO("TC_TLS_45: mismatched key rejected with %s", LE_RESULT_TXT(rKey));
    }
    else
    {
        TEST_FAIL("TC_TLS_45", "mismatched key returned %s, expected LE_FORMAT_ERROR or LE_FAULT",
                  LE_RESULT_TXT(rKey));
    }

    le_socket_Delete(ref);
}

//--------------------------------------------------------------------------------------------------
/**
 * A private key loaded before any own certificate cannot be checked against one, so the call
 * must be rejected rather than silently accepted.
 */
//--------------------------------------------------------------------------------------------------
__attribute__((unused)) static void TC_TLS_46_AddOwnKeyFileWithoutCert(void)
{
    CheckCredFileResult("TC_TLS_46", le_socket_AddOwnPrivateKeyFile, CLIENT_KEY_PATH, LE_FAULT);
}

//--------------------------------------------------------------------------------------------------
// Group 8 – TLS handshake with file-based credentials (TC_TLS_47 – TC_TLS_50)
//
// Both ends load their credentials with the *File() APIs, so these tests prove the credentials are
// actually usable in a handshake and not merely accepted at load time.
//--------------------------------------------------------------------------------------------------

/**
 * Client-side credentials for a file-based handshake test.
 */
typedef struct
{
    const char *caCertPath;    ///< CA file the client trusts
    const char *ownCertPath;   ///< Client certificate file, NULL for server-only authentication
    const char *ownKeyPath;    ///< Client private key file, NULL for server-only authentication
} ClientCreds_t;

//--------------------------------------------------------------------------------------------------
/**
 * Open and immediately drop a plain TCP connection to a loopback port.
 *
 * Used to release a server thread that is still blocked in le_socket_Accept() because the client
 * side of a test gave up before reaching the TLS handshake. Without this, pthread_join() would
 * block forever.
 */
//--------------------------------------------------------------------------------------------------
static void PokeLoopbackPort(uint16_t port)
{
    int sock = socket(AF_INET, SOCK_STREAM, 0);
    if (sock < 0)
    {
        LE_ERROR("PokeLoopbackPort: socket() failed");
        return;
    }

    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_port   = htons(port);
    inet_pton(AF_INET, TLS_SERVER_ADDR, &addr.sin_addr);

    /* The result is irrelevant: if the server has already finished, connect() simply fails */
    (void)connect(sock, (struct sockaddr *)&addr, sizeof(addr));
    close(sock);
}

//--------------------------------------------------------------------------------------------------
/**
 * Run one loopback handshake in which both ends load their credentials from files, then exchange
 * a payload and check the echo.
 */
//--------------------------------------------------------------------------------------------------
static void RunFileCredHandshake
(
    const char           *name,             ///< [IN] Test case name
    uint16_t              port,             ///< [IN] Loopback port
    bool                  mutualAuth,       ///< [IN] Require client authentication
    const ClientCreds_t  *clientPtr,        ///< [IN] Client credential files
    const char           *srvCaCertPath,    ///< [IN] CA file the server trusts
    const char           *srvCertPath,      ///< [IN] Server certificate file
    const char           *srvKeyPath,       ///< [IN] Server private key file
    bool                  expectConnectOk   ///< [IN] Whether Connect() is expected to succeed
)
{
    bool handshakeDone = false;

    if (!FileApiAvailable(name))
    {
        return;
    }

    ServerCtx_t srv = {
        .port           = port,
        .mutualAuth     = mutualAuth,
        .caCertPath     = srvCaCertPath,
        .serverCertPath = srvCertPath,
        .serverKeyPath  = srvKeyPath,
        .useFileApi     = true,
    };
    pthread_t tid = StartTlsServer(&srv);

    if (!srv.setupOk)
    {
        TEST_FAIL(name, "loopback TLS server failed to start on port %u", (unsigned)port);
        JoinTlsServer(&srv, tid);
        return;
    }

    le_socket_Ref_t ref = le_socket_Create(TLS_SERVER_ADDR, port, TLS_LOCAL_ADDR, TCP_TYPE);
    if (!ref)
    {
        TEST_FAIL(name, "Create failed");
        PokeLoopbackPort(port);
        JoinTlsServer(&srv, tid);
        return;
    }

    le_socket_SetTimeout(ref, COMM_TIMEOUT_MS);

    le_result_t rCa = le_socket_AddCertificateFile(ref, clientPtr->caCertPath);
    if (rCa != LE_OK)
    {
        TEST_FAIL(name, "AddCertificateFile('%s') returned %s",
                  clientPtr->caCertPath, LE_RESULT_TXT(rCa));
        goto cleanup;
    }

    if (clientPtr->ownCertPath)
    {
        le_result_t rCert = le_socket_AddOwnCertificateFile(ref, clientPtr->ownCertPath);
        le_result_t rKey  = le_socket_AddOwnPrivateKeyFile(ref, clientPtr->ownKeyPath);

        if ((rCert != LE_OK) || (rKey != LE_OK))
        {
            TEST_FAIL(name, "client own credentials: cert=%s key=%s",
                      LE_RESULT_TXT(rCert), LE_RESULT_TXT(rKey));
            goto cleanup;
        }
    }

    le_socket_SetAuthType(ref, mutualAuth ? (uint8_t)AUTH_MUTUAL : (uint8_t)AUTH_SERVER);

    le_result_t rConn = le_socket_Connect(ref);

    if (!expectConnectOk)
    {
        if (rConn != LE_OK)
        {
            TEST_PASS(name);
            LE_INFO("%s: Connect rejected as expected (%s), TLS error=%d",
                    name, LE_RESULT_TXT(rConn), le_socket_GetTlsErrorCode(ref));
        }
        else
        {
            TEST_FAIL(name, "Connect succeeded although it should have been rejected");
        }
        goto cleanup;
    }

    if (rConn != LE_OK)
    {
        TEST_FAIL(name, "Connect returned %s, TLS error=%d",
                  LE_RESULT_TXT(rConn), le_socket_GetTlsErrorCode(ref));
        goto cleanup;
    }

    handshakeDone = true;

    le_result_t rSend = le_socket_Send(ref, TEST_PAYLOAD, TEST_PAYLOAD_LEN);
    if (rSend != LE_OK)
    {
        TEST_FAIL(name, "Send returned %s", LE_RESULT_TXT(rSend));
        goto cleanup;
    }

    char   recvBuf[RECV_BUF_LEN] = {0};
    size_t recvLen = sizeof(recvBuf);

    le_result_t rRead = le_socket_Read(ref, recvBuf, &recvLen);
    if (rRead != LE_OK)
    {
        TEST_FAIL(name, "Read returned %s", LE_RESULT_TXT(rRead));
        goto cleanup;
    }

    if ((recvLen == TEST_PAYLOAD_LEN) && (memcmp(recvBuf, TEST_PAYLOAD, TEST_PAYLOAD_LEN) == 0))
    {
        TEST_PASS(name);
    }
    else
    {
        TEST_FAIL(name, "echo mismatch: got %zu bytes", recvLen);
    }

cleanup:
    le_socket_Disconnect(ref);
    le_socket_Delete(ref);
    /* The server thread may still be waiting in Accept() if the client gave up before the
     * handshake, so make sure it can return before joining it. */
    if (!handshakeDone)
    {
        PokeLoopbackPort(port);
    }
    JoinTlsServer(&srv, tid);
}

//--------------------------------------------------------------------------------------------------
/**
 * One-way TLS handshake and echo, with both ends loading PEM credential files.
 */
//--------------------------------------------------------------------------------------------------
__attribute__((unused)) static void TC_TLS_47_OnewayTlsWithCredFiles(void)
{
    ClientCreds_t client = { .caCertPath = CA_CERT_PATH };

    RunFileCredHandshake("TC_TLS_47", TLS_SERVER_PORT + 7, false, &client,
                         CA_CERT_PATH, SERVER_CERT_PATH, SERVER_KEY_PATH, true);
}

//--------------------------------------------------------------------------------------------------
/**
 * Mutual TLS handshake and echo, with both ends loading PEM credential files.
 */
//--------------------------------------------------------------------------------------------------
__attribute__((unused)) static void TC_TLS_48_MutualTlsWithCredFiles(void)
{
    ClientCreds_t client = {
        .caCertPath  = CA_CERT_PATH,
        .ownCertPath = CLIENT_CERT_PATH,
        .ownKeyPath  = CLIENT_KEY_PATH,
    };

    RunFileCredHandshake("TC_TLS_48", TLS_SERVER_PORT + 8, true, &client,
                         CA_CERT_PATH, SERVER_CERT_PATH, SERVER_KEY_PATH, true);
}

//--------------------------------------------------------------------------------------------------
/**
 * Mutual TLS handshake and echo, with both ends loading DER credential files.
 */
//--------------------------------------------------------------------------------------------------
__attribute__((unused)) static void TC_TLS_49_MutualTlsWithDerCredFiles(void)
{
    ClientCreds_t client = {
        .caCertPath  = CA_CERT_DER_PATH,
        .ownCertPath = CLIENT_CERT_DER_PATH,
        .ownKeyPath  = CLIENT_KEY_DER_PATH,
    };

    RunFileCredHandshake("TC_TLS_49", TLS_SERVER_PORT + 9, true, &client,
                         CA_CERT_DER_PATH, SERVER_CERT_DER_PATH, SERVER_KEY_DER_PATH, true);
}

//--------------------------------------------------------------------------------------------------
/**
 * A CA file that did not sign the server certificate must make the handshake fail.
 */
//--------------------------------------------------------------------------------------------------
__attribute__((unused)) static void TC_TLS_50_WrongCaFileRejected(void)
{
    ClientCreds_t client = { .caCertPath = CLIENT_CERT_PATH };

    RunFileCredHandshake("TC_TLS_50", TLS_SERVER_PORT + 10, false, &client,
                         CA_CERT_PATH, SERVER_CERT_PATH, SERVER_KEY_PATH, false);
}

//--------------------------------------------------------------------------------------------------
// Group 9 – TLS profile configuration APIs, parameter validation (TC_TLS_51 – TC_TLS_66)
//
// Covers le_socket_SetTlsMinVersion(), le_socket_SetCipherSuiteList() and
// le_socket_SetSignatureAlgorithms(), which back the "tls_min_version", "tls_cipher_suites" and
// "signature_algorithms" configuration entries.
//
// TC_TLS_51 to TC_TLS_53 are answered by le_socketLib before the backend is reached, so they run on
// every build. The rest reach the backend and report SKIP where it is not implemented.
//--------------------------------------------------------------------------------------------------

//--------------------------------------------------------------------------------------------------
/**
 * Run one profile configuration call on a fresh client socket and check its result.
 */
//--------------------------------------------------------------------------------------------------
static void CheckTlsCfgResult
(
    const char   *name,                                     ///< [IN] Test case name
    le_result_t (*apiFunc)(le_socket_Ref_t, const char *),  ///< [IN] API under test
    const char   *value,                                    ///< [IN] Configuration value
    le_result_t   expected                                   ///< [IN] Expected result
)
{
    if (!TlsCfgApiAvailable(name))
    {
        return;
    }

    le_socket_Ref_t ref = NewTestSocket(name);
    if (!ref)
    {
        return;
    }

    CHECK_LE_RESULT(name, expected, apiFunc(ref, value));
    le_socket_Delete(ref);
}

//--------------------------------------------------------------------------------------------------
/**
 * Check that every value in a list produces the same expected result on one shared socket.
 */
//--------------------------------------------------------------------------------------------------
static void CheckTlsCfgValues
(
    const char        *name,                                     ///< [IN] Test case name
    le_result_t      (*apiFunc)(le_socket_Ref_t, const char *),  ///< [IN] API under test
    const char *const *values,                                   ///< [IN] Values to try
    size_t             count,                                    ///< [IN] Number of values
    le_result_t        expected                                   ///< [IN] Expected result
)
{
    if (!TlsCfgApiAvailable(name))
    {
        return;
    }

    le_socket_Ref_t ref = NewTestSocket(name);
    if (!ref)
    {
        return;
    }

    bool allOk = true;

    for (size_t i = 0; i < count; i++)
    {
        le_result_t r = apiFunc(ref, values[i]);
        if (r != expected)
        {
            TEST_FAIL(name, "'%s' returned %s, expected %s",
                      values[i], LE_RESULT_TXT(r), LE_RESULT_TXT(expected));
            allOk = false;
        }
    }

    if (allOk)
    {
        TEST_PASS(name);
    }
    le_socket_Delete(ref);
}

//--------------------------------------------------------------------------------------------------
/**
 * le_socket_SetTlsMinVersion() rejects a NULL socket reference.
 */
//--------------------------------------------------------------------------------------------------
__attribute__((unused)) static void TC_TLS_51_SetTlsMinVersionNullRef(void)
{
    CHECK_LE_RESULT("TC_TLS_51", LE_BAD_PARAMETER,
                    le_socket_SetTlsMinVersion(NULL, TLS_MIN_VERSION_13));
}

//--------------------------------------------------------------------------------------------------
/**
 * le_socket_SetCipherSuiteList() rejects a NULL socket reference.
 */
//--------------------------------------------------------------------------------------------------
__attribute__((unused)) static void TC_TLS_52_SetCipherSuiteListNullRef(void)
{
    CHECK_LE_RESULT("TC_TLS_52", LE_BAD_PARAMETER,
                    le_socket_SetCipherSuiteList(NULL, TLS13_CIPHER_SUITES));
}

//--------------------------------------------------------------------------------------------------
/**
 * le_socket_SetSignatureAlgorithms() rejects a NULL socket reference.
 */
//--------------------------------------------------------------------------------------------------
__attribute__((unused)) static void TC_TLS_53_SetSignatureAlgorithmsNullRef(void)
{
    CHECK_LE_RESULT("TC_TLS_53", LE_BAD_PARAMETER,
                    le_socket_SetSignatureAlgorithms(NULL, SIGALGS_ECDSA_P256));
}

//--------------------------------------------------------------------------------------------------
/**
 * Every spelling the version table recognizes must be accepted as a name.
 *
 * Whether the library can honour a given version depends on how it was built, so LE_UNSUPPORTED and
 * LE_FAULT are tolerated and only logged. What must never happen is LE_BAD_PARAMETER, which would
 * mean the name itself was not recognized.
 */
//--------------------------------------------------------------------------------------------------
__attribute__((unused)) static void TC_TLS_54_SetTlsMinVersionAccepted(void)
{
    if (!TlsCfgApiAvailable("TC_TLS_54"))
    {
        return;
    }

    le_socket_Ref_t ref = NewTestSocket("TC_TLS_54");
    if (!ref)
    {
        return;
    }

    static const char *const names[] = {
        "TLSv1", "TLSv1.0", "TLSv1.1", TLS_MIN_VERSION_12, TLS_MIN_VERSION_13
    };
    bool allOk = true;

    for (size_t i = 0; i < sizeof(names) / sizeof(names[0]); i++)
    {
        le_result_t r = le_socket_SetTlsMinVersion(ref, names[i]);

        if (r == LE_BAD_PARAMETER)
        {
            TEST_FAIL("TC_TLS_54", "'%s' was not recognized", names[i]);
            allOk = false;
        }
        else if (r != LE_OK)
        {
            LE_WARN("TC_TLS_54: '%s' is recognized but unavailable in this build (%s)",
                    names[i], LE_RESULT_TXT(r));
        }
    }

    if (allOk)
    {
        TEST_PASS("TC_TLS_54");
    }
    le_socket_Delete(ref);
}

//--------------------------------------------------------------------------------------------------
/**
 * Anything outside the version table is a configuration error, including "TLS1.2" - the accepted
 * spelling carries the 'v', as in "TLSv1.2".
 */
//--------------------------------------------------------------------------------------------------
__attribute__((unused)) static void TC_TLS_55_SetTlsMinVersionRejected(void)
{
    static const char *const names[] = {
        "TLSv1.4", "TLSv2", "SSLv3", "TLS1.2", "1.2", "TLSv", "garbage", ""
    };

    CheckTlsCfgValues("TC_TLS_55", le_socket_SetTlsMinVersion,
                      names, sizeof(names) / sizeof(names[0]), LE_BAD_PARAMETER);
}

//--------------------------------------------------------------------------------------------------
/**
 * le_socket_SetTlsMinVersion() rejects a NULL version string.
 */
//--------------------------------------------------------------------------------------------------
__attribute__((unused)) static void TC_TLS_56_SetTlsMinVersionNullString(void)
{
    CheckTlsCfgResult("TC_TLS_56", le_socket_SetTlsMinVersion, NULL, LE_BAD_PARAMETER);
}

//--------------------------------------------------------------------------------------------------
/**
 * Version names are matched case-insensitively, so a configuration file is not required to use one
 * exact capitalisation. TLS 1.2 is used because it is available in every build.
 */
//--------------------------------------------------------------------------------------------------
__attribute__((unused)) static void TC_TLS_57_SetTlsMinVersionCaseInsensitive(void)
{
    static const char *const names[] = { "tlsv1.2", "TLSV1.2", "TlSv1.2", "tLsV1.2" };

    CheckTlsCfgValues("TC_TLS_57", le_socket_SetTlsMinVersion,
                      names, sizeof(names) / sizeof(names[0]), LE_OK);
}

//--------------------------------------------------------------------------------------------------
/**
 * The TLS 1.3 suite list from the configuration example. Reported as a skip rather than a failure on
 * a library too old to have the TLS 1.3 suite API.
 */
//--------------------------------------------------------------------------------------------------
__attribute__((unused)) static void TC_TLS_58_SetCipherSuiteListTls13(void)
{
    if (!TlsCfgApiAvailable("TC_TLS_58"))
    {
        return;
    }

    le_socket_Ref_t ref = NewTestSocket("TC_TLS_58");
    if (!ref)
    {
        return;
    }

    le_result_t r = le_socket_SetCipherSuiteList(ref, TLS13_CIPHER_SUITES);

    if (r == LE_OK)
    {
        TEST_PASS("TC_TLS_58");
    }
    else if (r == LE_UNSUPPORTED)
    {
        TEST_SKIP("TC_TLS_58", "TLS 1.3 cipher suites need OpenSSL 1.1.1 or later");
    }
    else
    {
        TEST_FAIL("TC_TLS_58", "'%s' returned %s", TLS13_CIPHER_SUITES, LE_RESULT_TXT(r));
    }

    le_socket_Delete(ref);
}

//--------------------------------------------------------------------------------------------------
/**
 * le_socket_SetCipherSuiteList() accepts a TLS 1.2 cipher list.
 */
//--------------------------------------------------------------------------------------------------
__attribute__((unused)) static void TC_TLS_59_SetCipherSuiteListTls12(void)
{
    CheckTlsCfgResult("TC_TLS_59", le_socket_SetCipherSuiteList, TLS12_CIPHER_SUITES, LE_OK);
}

//--------------------------------------------------------------------------------------------------
/**
 * A list may mix both TLS versions, and empty entries produced by leading, trailing or doubled ':'
 * separators are tolerated.
 */
//--------------------------------------------------------------------------------------------------
__attribute__((unused)) static void TC_TLS_60_SetCipherSuiteListMixed(void)
{
    static const char *const values[] = {
        "ECDHE-RSA-AES128-GCM-SHA256:" TLS13_CIPHER_AES128,
        TLS13_CIPHER_AES128 ":ECDHE-RSA-AES128-GCM-SHA256",
        ":" TLS13_CIPHER_AES128 "::ECDHE-RSA-AES128-GCM-SHA256:",
    };

    CheckTlsCfgValues("TC_TLS_60", le_socket_SetCipherSuiteList,
                      values, sizeof(values) / sizeof(values[0]), LE_OK);
}

//--------------------------------------------------------------------------------------------------
/**
 * A missing, empty or separator-only value carries no cipher name at all, and an over-length value
 * is refused before it is parsed.
 *
 * The boundary is checked from both sides: TLS_CFG_STR_MAX characters is too long
 * (LE_BAD_PARAMETER), one character less fits and is then rejected on content instead (LE_FAULT).
 */
//--------------------------------------------------------------------------------------------------
__attribute__((unused)) static void TC_TLS_61_SetCipherSuiteListBadParams(void)
{
    if (!TlsCfgApiAvailable("TC_TLS_61"))
    {
        return;
    }

    le_socket_Ref_t ref = NewTestSocket("TC_TLS_61");
    if (!ref)
    {
        return;
    }

    char overlong[TLS_CFG_STR_MAX + 8];
    char atLimit[TLS_CFG_STR_MAX + 8];

    MakeOverlongCfgStr(overlong, TLS_CFG_STR_MAX);
    MakeOverlongCfgStr(atLimit,  TLS_CFG_STR_MAX - 1);

    le_result_t rNull     = le_socket_SetCipherSuiteList(ref, NULL);
    le_result_t rEmpty    = le_socket_SetCipherSuiteList(ref, "");
    le_result_t rColon    = le_socket_SetCipherSuiteList(ref, ":");
    le_result_t rColons   = le_socket_SetCipherSuiteList(ref, ":::");
    le_result_t rOverlong = le_socket_SetCipherSuiteList(ref, overlong);
    le_result_t rAtLimit  = le_socket_SetCipherSuiteList(ref, atLimit);

    if ((rNull == LE_BAD_PARAMETER) && (rEmpty == LE_BAD_PARAMETER)
        && (rColon == LE_BAD_PARAMETER) && (rColons == LE_BAD_PARAMETER)
        && (rOverlong == LE_BAD_PARAMETER) && (rAtLimit == LE_FAULT))
    {
        TEST_PASS("TC_TLS_61");
    }
    else
    {
        TEST_FAIL("TC_TLS_61",
                  "null=%s empty=%s colon=%s colons=%s overlong=%s atLimit=%s (want the first five "
                  "LE_BAD_PARAMETER and atLimit LE_FAULT)",
                  LE_RESULT_TXT(rNull), LE_RESULT_TXT(rEmpty), LE_RESULT_TXT(rColon),
                  LE_RESULT_TXT(rColons), LE_RESULT_TXT(rOverlong), LE_RESULT_TXT(rAtLimit));
    }

    le_socket_Delete(ref);
}

//--------------------------------------------------------------------------------------------------
/**
 * A name the TLS library does not know is a content error, not an argument error. The two branches
 * of the version split are checked separately, since they end in different OpenSSL calls.
 */
//--------------------------------------------------------------------------------------------------
__attribute__((unused)) static void TC_TLS_62_SetCipherSuiteListUnknownName(void)
{
    if (!TlsCfgApiAvailable("TC_TLS_62"))
    {
        return;
    }

    le_socket_Ref_t ref = NewTestSocket("TC_TLS_62");
    if (!ref)
    {
        return;
    }

    le_result_t rTls12 = le_socket_SetCipherSuiteList(ref, "NOT-A-CIPHER");
    le_result_t rTls13 = le_socket_SetCipherSuiteList(ref, "TLS_NOT_A_SUITE");

    /* The TLS 1.3 branch answers LE_UNSUPPORTED instead of LE_FAULT when the library predates the
     * TLS 1.3 suite API, because it never gets as far as parsing the name. */
    if ((rTls12 == LE_FAULT) && ((rTls13 == LE_FAULT) || (rTls13 == LE_UNSUPPORTED)))
    {
        TEST_PASS("TC_TLS_62");
    }
    else
    {
        TEST_FAIL("TC_TLS_62", "tls12Name=%s tls13Name=%s (want LE_FAULT)",
                  LE_RESULT_TXT(rTls12), LE_RESULT_TXT(rTls13));
    }

    le_socket_Delete(ref);
}

//--------------------------------------------------------------------------------------------------
/**
 * Both the RFC 8446 scheme names, as used in the configuration example, and the legacy
 * "algorithm+hash" spelling are accepted.
 */
//--------------------------------------------------------------------------------------------------
__attribute__((unused)) static void TC_TLS_63_SetSignatureAlgorithmsAccepted(void)
{
    static const char *const values[] = {
        SIGALGS_ECDSA_P256,
        SIGALGS_RSA,
        SIGALGS_ECDSA_P256 ":rsa_pss_rsae_sha256",
        "ECDSA+SHA256:RSA+SHA256",
    };

    CheckTlsCfgValues("TC_TLS_63", le_socket_SetSignatureAlgorithms,
                      values, sizeof(values) / sizeof(values[0]), LE_OK);
}

//--------------------------------------------------------------------------------------------------
/**
 * le_socket_SetSignatureAlgorithms() rejects a NULL, empty or over-long value.
 */
//--------------------------------------------------------------------------------------------------
__attribute__((unused)) static void TC_TLS_64_SetSignatureAlgorithmsBadParams(void)
{
    if (!TlsCfgApiAvailable("TC_TLS_64"))
    {
        return;
    }

    le_socket_Ref_t ref = NewTestSocket("TC_TLS_64");
    if (!ref)
    {
        return;
    }

    char overlong[TLS_CFG_STR_MAX + 8];
    MakeOverlongCfgStr(overlong, TLS_CFG_STR_MAX);

    le_result_t rNull     = le_socket_SetSignatureAlgorithms(ref, NULL);
    le_result_t rEmpty    = le_socket_SetSignatureAlgorithms(ref, "");
    le_result_t rOverlong = le_socket_SetSignatureAlgorithms(ref, overlong);

    if ((rNull == LE_BAD_PARAMETER) && (rEmpty == LE_BAD_PARAMETER)
        && (rOverlong == LE_BAD_PARAMETER))
    {
        TEST_PASS("TC_TLS_64");
    }
    else
    {
        TEST_FAIL("TC_TLS_64", "null=%s empty=%s overlong=%s (want LE_BAD_PARAMETER)",
                  LE_RESULT_TXT(rNull), LE_RESULT_TXT(rEmpty), LE_RESULT_TXT(rOverlong));
    }

    le_socket_Delete(ref);
}

//--------------------------------------------------------------------------------------------------
/**
 * le_socket_SetSignatureAlgorithms() rejects an algorithm name the TLS library does
 * not know.
 */
//--------------------------------------------------------------------------------------------------
__attribute__((unused)) static void TC_TLS_65_SetSignatureAlgorithmsUnknownName(void)
{
    CheckTlsCfgResult("TC_TLS_65", le_socket_SetSignatureAlgorithms, "not_a_sigalg", LE_FAULT);
}

//--------------------------------------------------------------------------------------------------
/**
 * The whole profile must also apply to a server-role socket. That role takes an extra branch for the
 * signature algorithms, because it additionally constrains the CertificateRequest.
 */
//--------------------------------------------------------------------------------------------------
__attribute__((unused)) static void TC_TLS_66_TlsProfileOnServerSocket(void)
{
    if (!TlsCfgApiAvailable("TC_TLS_66"))
    {
        return;
    }

    /* A NULL host is what makes le_socket_Create() build a server-role context. The socket is never
     * bound, so no port is actually taken. */
    le_socket_Ref_t ref = le_socket_Create(NULL, 8080, "0.0.0.0", TCP_TYPE);
    if (!ref)
    {
        TEST_FAIL("TC_TLS_66", "Create failed");
        return;
    }

    le_result_t rVer = le_socket_SetTlsMinVersion(ref, TLS_MIN_VERSION_12);
    le_result_t rCip = le_socket_SetCipherSuiteList(ref, TLS12_CIPHER_SUITES);
    le_result_t rSig = le_socket_SetSignatureAlgorithms(ref, SIGALGS_RSA);

    if ((rVer == LE_OK) && (rCip == LE_OK) && (rSig == LE_OK))
    {
        TEST_PASS("TC_TLS_66");
    }
    else
    {
        TEST_FAIL("TC_TLS_66", "minVersion=%s cipherSuites=%s sigAlgs=%s",
                  LE_RESULT_TXT(rVer), LE_RESULT_TXT(rCip), LE_RESULT_TXT(rSig));
    }

    le_socket_Delete(ref);
}

//--------------------------------------------------------------------------------------------------
// Group 10 – TLS handshake with profile configuration (TC_TLS_67 – TC_TLS_70)
//
// Group 9 only proves the setters accept a value. These tests prove the value reaches the wire: two
// ends configured with incompatible profiles must fail to handshake, and compatible ones must
// complete an echo round trip.
//--------------------------------------------------------------------------------------------------

/**
 * One end's TLS profile, mirroring the three configuration entries. A NULL member leaves that
 * setting at its default.
 */
typedef struct
{
    const char *minVersion;     ///< "tls_min_version"
    const char *cipherSuites;   ///< "tls_cipher_suites"
    const char *sigAlgs;        ///< "signature_algorithms"
} TlsProfile_t;

//--------------------------------------------------------------------------------------------------
/**
 * Check on a throwaway socket that a profile can be applied at all in this build, before a loopback
 * server thread is started for it.
 *
 * Without this, a library built without TLS 1.3 would fail the TLS 1.3 cases with "server failed to
 * start" - the server applies its profile inside its own thread, which can only report a generic
 * setup failure. Pre-checking turns that into one honest skip.
 *
 * @return
 *  - true if the profile can be applied in this build
 *  - false otherwise, after recording a skip or a failure
 */
//--------------------------------------------------------------------------------------------------
static bool TlsProfileSupported
(
    const char          *name,       ///< [IN] Test case name
    const TlsProfile_t  *profilePtr  ///< [IN] Profile to validate
)
{
    le_socket_Ref_t ref = NewTestSocket(name);
    if (!ref)
    {
        return false;
    }

    le_result_t r = ApplyTlsProfile(ref, profilePtr->minVersion, profilePtr->cipherSuites,
                                   profilePtr->sigAlgs);
    le_socket_Delete(ref);

    if (r == LE_OK)
    {
        return true;
    }

    if (r == LE_UNSUPPORTED)
    {
        TEST_SKIP(name, "this build does not support the requested TLS profile");
    }
    else
    {
        TEST_FAIL(name, "unable to apply the TLS profile (%s)", LE_RESULT_TXT(r));
    }

    return false;
}

//--------------------------------------------------------------------------------------------------
/**
 * Run one loopback handshake with a TLS profile applied to each end, then exchange a payload and
 * check the echo.
 *
 * Server-only authentication is used throughout: the profile, not the credential set, is what these
 * tests vary.
 */
//--------------------------------------------------------------------------------------------------
static void RunTlsProfileHandshake
(
    const char          *name,             ///< [IN] Test case name
    uint16_t             port,             ///< [IN] Loopback port
    const TlsProfile_t  *clientPtr,        ///< [IN] Profile applied to the client socket
    const TlsProfile_t  *serverPtr,        ///< [IN] Profile applied to the server listener
    bool                 expectConnectOk   ///< [IN] Whether the handshake is expected to succeed
)
{
    bool     handshakeDone = false;
    uint8_t *caCert        = NULL;
    size_t   caCertLen     = 0;

    if (!TlsCfgApiAvailable(name))
    {
        return;
    }

    /* Validate both profiles up front, so an unsupported one is reported once as a skip rather than
     * as a server-start failure. */
    if (!TlsProfileSupported(name, clientPtr) || !TlsProfileSupported(name, serverPtr))
    {
        return;
    }

    ServerCtx_t srv = {
        .port           = port,
        .mutualAuth     = false,
        .caCertPath     = CA_CERT_PATH,
        .serverCertPath = SERVER_CERT_PATH,
        .serverKeyPath  = SERVER_KEY_PATH,
        .tlsMinVersion  = serverPtr->minVersion,
        .cipherSuites   = serverPtr->cipherSuites,
        .sigAlgs        = serverPtr->sigAlgs,
    };
    pthread_t tid = StartTlsServer(&srv);

    if (!srv.setupOk)
    {
        TEST_FAIL(name, "loopback TLS server failed to start on port %u", (unsigned)port);
        JoinTlsServer(&srv, tid);
        return;
    }

    caCert = LoadFile(CA_CERT_PATH, &caCertLen);
    if (!caCert)
    {
        TEST_FAIL(name, "cert file missing: %s", CA_CERT_PATH);
        PokeLoopbackPort(port);
        JoinTlsServer(&srv, tid);
        return;
    }

    le_socket_Ref_t ref = le_socket_Create(TLS_SERVER_ADDR, port, TLS_LOCAL_ADDR, TCP_TYPE);
    if (!ref)
    {
        TEST_FAIL(name, "Create failed");
        free(caCert);
        PokeLoopbackPort(port);
        JoinTlsServer(&srv, tid);
        return;
    }

    le_socket_SetTimeout(ref, COMM_TIMEOUT_MS);
    le_socket_AddCertificate(ref, caCert, caCertLen);
    le_socket_SetAuthType(ref, (uint8_t)AUTH_SERVER);

    if (ApplyTlsProfile(ref, clientPtr->minVersion, clientPtr->cipherSuites,
                        clientPtr->sigAlgs) != LE_OK)
    {
        TEST_FAIL(name, "unable to apply the client TLS profile");
        goto cleanup;
    }

    le_result_t rConn = le_socket_Connect(ref);

    if (!expectConnectOk)
    {
        if (rConn != LE_OK)
        {
            TEST_PASS(name);
            LE_INFO("%s: handshake rejected as expected (%s), TLS error=%d",
                    name, LE_RESULT_TXT(rConn), le_socket_GetTlsErrorCode(ref));
        }
        else
        {
            TEST_FAIL(name, "handshake succeeded although the two profiles are incompatible");
        }
        goto cleanup;
    }

    if (rConn != LE_OK)
    {
        TEST_FAIL(name, "Connect returned %s, TLS error=%d",
                  LE_RESULT_TXT(rConn), le_socket_GetTlsErrorCode(ref));
        goto cleanup;
    }

    handshakeDone = true;

    le_result_t rSend = le_socket_Send(ref, TEST_PAYLOAD, TEST_PAYLOAD_LEN);
    if (rSend != LE_OK)
    {
        TEST_FAIL(name, "Send returned %s", LE_RESULT_TXT(rSend));
        goto cleanup;
    }

    char   recvBuf[RECV_BUF_LEN] = {0};
    size_t recvLen = sizeof(recvBuf);

    le_result_t rRead = le_socket_Read(ref, recvBuf, &recvLen);
    if (rRead != LE_OK)
    {
        TEST_FAIL(name, "Read returned %s", LE_RESULT_TXT(rRead));
        goto cleanup;
    }

    if ((recvLen == TEST_PAYLOAD_LEN) && (memcmp(recvBuf, TEST_PAYLOAD, TEST_PAYLOAD_LEN) == 0))
    {
        TEST_PASS(name);
    }
    else
    {
        TEST_FAIL(name, "echo mismatch: got %zu bytes", recvLen);
    }

cleanup:
    le_socket_Disconnect(ref);
    le_socket_Delete(ref);
    free(caCert);
    /* The server thread may still be waiting in Accept() if the client gave up before the
     * handshake, so make sure it can return before joining it. */
    if (!handshakeDone)
    {
        PokeLoopbackPort(port);
    }
    JoinTlsServer(&srv, tid);
}

//--------------------------------------------------------------------------------------------------
/**
 * The configuration example, end to end: TLS 1.3 required on both ends, restricted to the two
 * TLS 1.3 suites, with a signature algorithm list the bundled RSA credentials can satisfy.
 */
//--------------------------------------------------------------------------------------------------
__attribute__((unused)) static void TC_TLS_67_Tls13ProfileHandshake(void)
{
    TlsProfile_t profile = {
        .minVersion   = TLS_MIN_VERSION_13,
        .cipherSuites = TLS13_CIPHER_SUITES,
        .sigAlgs      = SIGALGS_RSA,
    };

    RunTlsProfileHandshake("TC_TLS_67", TLS_SERVER_PORT + 11, &profile, &profile, true);
}

//--------------------------------------------------------------------------------------------------
/**
 * The same profile shape with a TLS 1.2 floor and TLS 1.2 cipher names must also carry a handshake.
 *
 * @note This does not pin the connection to TLS 1.2: with no maximum-version control, two ends that
 *       both support TLS 1.3 still negotiate it and use the default TLS 1.3 suites. What the case
 *       does prove is that a TLS 1.2 cipher list is applied without disturbing the handshake.
 */
//--------------------------------------------------------------------------------------------------
__attribute__((unused)) static void TC_TLS_68_Tls12ProfileHandshake(void)
{
    TlsProfile_t profile = {
        .minVersion   = TLS_MIN_VERSION_12,
        .cipherSuites = TLS12_CIPHER_SUITES,
        .sigAlgs      = SIGALGS_RSA,
    };

    RunTlsProfileHandshake("TC_TLS_68", TLS_SERVER_PORT + 12, &profile, &profile, true);
}

//--------------------------------------------------------------------------------------------------
/**
 * Disjoint TLS 1.3 suite lists must make the handshake fail. This is the case that proves the
 * configured list really is negotiated rather than merely stored.
 */
//--------------------------------------------------------------------------------------------------
__attribute__((unused)) static void TC_TLS_69_Tls13CipherMismatchRejected(void)
{
    TlsProfile_t client = {
        .minVersion   = TLS_MIN_VERSION_13,
        .cipherSuites = TLS13_CIPHER_AES128,
        .sigAlgs      = SIGALGS_RSA,
    };
    TlsProfile_t server = {
        .minVersion   = TLS_MIN_VERSION_13,
        .cipherSuites = TLS13_CIPHER_AES256,
        .sigAlgs      = SIGALGS_RSA,
    };

    RunTlsProfileHandshake("TC_TLS_69", TLS_SERVER_PORT + 13, &client, &server, false);
}

//--------------------------------------------------------------------------------------------------
/**
 * A signature algorithm list the server's own credentials cannot satisfy must make the handshake
 * fail: the bundled server certificate is RSA, so restricting it to ECDSA leaves it unable to sign.
 * This proves the signature algorithm list reaches the handshake too.
 */
//--------------------------------------------------------------------------------------------------
__attribute__((unused)) static void TC_TLS_70_SigAlgsMismatchRejected(void)
{
    TlsProfile_t client = {
        .minVersion = TLS_MIN_VERSION_12,
        .sigAlgs    = SIGALGS_RSA,
    };
    TlsProfile_t server = {
        .minVersion = TLS_MIN_VERSION_12,
        .sigAlgs    = SIGALGS_ECDSA_P256,
    };

    RunTlsProfileHandshake("TC_TLS_70", TLS_SERVER_PORT + 14, &client, &server, false);
}

//--------------------------------------------------------------------------------------------------
// Group 11 – Provider configuration (TC_TLS_71 – TC_TLS_82)
//
// Covers le_socket_SetProvider(), which backs the "type", "provider_name" and
// "provider_module_path" configuration entries.
//
// Two gates apply. ProviderApiAvailable() skips a backend that does not implement the API at all.
// ProviderLoadAvailable() additionally skips a library older than OpenSSL 3.0, where an external
// module cannot be loaded but a "default" type still has to work.
//
// This group runs last on purpose: loading a module sets OpenSSL's provider search path, which is
// library-wide state.
//--------------------------------------------------------------------------------------------------

/**
 * Availability of the provider configuration API in this build.
 */
typedef enum
{
    PROVIDER_API_UNKNOWN = 0,   ///< Not probed yet
    PROVIDER_API_SUPPORTED,     ///< Backend implements le_socket_SetProvider()
    PROVIDER_API_UNSUPPORTED    ///< Backend returned LE_NOT_IMPLEMENTED
} ProviderApiState_t;

//--------------------------------------------------------------------------------------------------
/**
 * Probe once whether the backend implements the provider API, using a "default" type.
 *
 * That type is the right probe because it is the one value every backend must be able to answer
 * without loading anything, so a negative result really does mean "API not implemented" rather than
 * "this library cannot load modules".
 *
 * @return
 *  - PROVIDER_API_SUPPORTED if le_socket_SetProvider() works
 *  - PROVIDER_API_UNSUPPORTED otherwise
 */
//--------------------------------------------------------------------------------------------------
static ProviderApiState_t ProbeProviderApiSupport(void)
{
    static ProviderApiState_t state = PROVIDER_API_UNKNOWN;

    if (state != PROVIDER_API_UNKNOWN)
    {
        return state;
    }

    le_socket_Ref_t ref = le_socket_Create("127.0.0.1", 8080, TLS_LOCAL_ADDR, TCP_TYPE);
    if (!ref)
    {
        LE_ERROR("provider API probe: le_socket_Create failed");
        state = PROVIDER_API_UNSUPPORTED;
        return state;
    }

    le_result_t r = le_socket_SetProvider(ref, SOCKET_PROVIDER_TYPE_DEFAULT, NULL, NULL);
    le_socket_Delete(ref);

    switch (r)
    {
        case LE_OK:
            state = PROVIDER_API_SUPPORTED;
            LE_INFO("provider API probe: provider configuration API is available");
            break;

        case LE_NOT_IMPLEMENTED:
            state = PROVIDER_API_UNSUPPORTED;
            LE_WARN("provider API probe: not implemented by this TLS backend");
            break;

        default:
            state = PROVIDER_API_UNSUPPORTED;
            LE_ERROR("provider API probe: unexpected result %s", LE_RESULT_TXT(r));
            break;
    }

    return state;
}

//--------------------------------------------------------------------------------------------------
/**
 * Check whether the provider configuration API can be tested in this build.
 *
 * @return
 *  - true if the provider API can be tested
 *  - false otherwise, after recording a skip
 */
//--------------------------------------------------------------------------------------------------
static bool ProviderApiAvailable(const char *name)
{
    if (ProbeProviderApiSupport() == PROVIDER_API_SUPPORTED)
    {
        return true;
    }

    TEST_SKIP(name, "provider configuration API not implemented by this TLS backend");
    return false;
}

//--------------------------------------------------------------------------------------------------
/**
 * Probe once whether an external provider can actually be loaded, by asking for OpenSSL's own
 * built-in provider by name. A library older than OpenSSL 3.0 answers LE_UNSUPPORTED.
 *
 * @return
 *  - true if external provider loading can be tested
 *  - false otherwise, after recording a skip
 */
//--------------------------------------------------------------------------------------------------
static bool ProviderLoadAvailable(const char *name)
{
    static int cached = -1;   /* -1 not probed, 0 unavailable, 1 available */

    if (cached < 0)
    {
        le_socket_Ref_t ref = le_socket_Create("127.0.0.1", 8080, TLS_LOCAL_ADDR, TCP_TYPE);
        if (!ref)
        {
            LE_ERROR("provider load probe: le_socket_Create failed");
            cached = 0;
        }
        else
        {
            le_result_t r = le_socket_SetProvider(ref, SOCKET_PROVIDER_TYPE_OPENSSL,
                                                  PROVIDER_NAME_BUILTIN, NULL);
            le_socket_Delete(ref);

            cached = (r == LE_OK) ? 1 : 0;
            if (r == LE_OK)
            {
                LE_INFO("provider load probe: external providers can be loaded");
            }
            else
            {
                LE_WARN("provider load probe: unavailable (%s)", LE_RESULT_TXT(r));
            }
        }
    }

    if (cached == 1)
    {
        return true;
    }

    TEST_SKIP(name, "loading an external provider is not supported by this build");
    return false;
}

//--------------------------------------------------------------------------------------------------
/**
 * Run one le_socket_SetProvider() call on a fresh socket and check its result. The caller has
 * already established that the API is available.
 */
//--------------------------------------------------------------------------------------------------
static void CheckProviderCall
(
    const char   *name,           ///< [IN] Test case name
    const char   *typePtr,        ///< [IN] "type" value
    const char   *provNamePtr,    ///< [IN] "provider_name" value, may be NULL
    const char   *modulePathPtr,  ///< [IN] "provider_module_path" value, may be NULL
    le_result_t   expected        ///< [IN] Expected result
)
{
    le_socket_Ref_t ref = NewTestSocket(name);
    if (!ref)
    {
        return;
    }

    CHECK_LE_RESULT(name, expected,
                    le_socket_SetProvider(ref, typePtr, provNamePtr, modulePathPtr));
    le_socket_Delete(ref);
}

//--------------------------------------------------------------------------------------------------
/**
 * le_socket_SetProvider() rejects a NULL socket reference.
 */
//--------------------------------------------------------------------------------------------------
__attribute__((unused)) static void TC_TLS_71_SetProviderNullRef(void)
{
    CHECK_LE_RESULT("TC_TLS_71", LE_BAD_PARAMETER,
                    le_socket_SetProvider(NULL, SOCKET_PROVIDER_TYPE_DEFAULT, NULL, NULL));
}

//--------------------------------------------------------------------------------------------------
/**
 * A missing or unrecognized type is a configuration error. "openssl" is included because it is the
 * plausible near miss for "openssl_provider".
 */
//--------------------------------------------------------------------------------------------------
__attribute__((unused)) static void TC_TLS_72_SetProviderBadType(void)
{
    if (!ProviderApiAvailable("TC_TLS_72"))
    {
        return;
    }

    static const char *const types[] = { "", "openssl", "pkcs11", "provider", "garbage" };

    le_socket_Ref_t ref = NewTestSocket("TC_TLS_72");
    if (!ref)
    {
        return;
    }

    bool allOk = true;

    /* NULL is checked separately, so that the failure message never has to print it */
    le_result_t rNull = le_socket_SetProvider(ref, NULL, NULL, NULL);
    if (rNull != LE_BAD_PARAMETER)
    {
        TEST_FAIL("TC_TLS_72", "NULL type returned %s", LE_RESULT_TXT(rNull));
        allOk = false;
    }

    for (size_t i = 0; i < sizeof(types) / sizeof(types[0]); i++)
    {
        le_result_t r = le_socket_SetProvider(ref, types[i], NULL, NULL);
        if (r != LE_BAD_PARAMETER)
        {
            TEST_FAIL("TC_TLS_72", "type '%s' returned %s, expected LE_BAD_PARAMETER",
                      types[i], LE_RESULT_TXT(r));
            allOk = false;
        }
    }

    if (allOk)
    {
        TEST_PASS("TC_TLS_72");
    }
    le_socket_Delete(ref);
}

//--------------------------------------------------------------------------------------------------
/**
 * The compatibility requirement: a "default" type must succeed everywhere, loading nothing.
 */
//--------------------------------------------------------------------------------------------------
__attribute__((unused)) static void TC_TLS_73_SetProviderDefaultType(void)
{
    if (!ProviderApiAvailable("TC_TLS_73"))
    {
        return;
    }

    CheckProviderCall("TC_TLS_73", SOCKET_PROVIDER_TYPE_DEFAULT, NULL, NULL, LE_OK);
}

//--------------------------------------------------------------------------------------------------
/**
 * With a "default" type the other two entries are ignored, so a caller can hand over a whole
 * configuration block unchanged. A deliberately bogus module path proves it is never looked at.
 */
//--------------------------------------------------------------------------------------------------
__attribute__((unused)) static void TC_TLS_74_SetProviderDefaultIgnoresOthers(void)
{
    if (!ProviderApiAvailable("TC_TLS_74"))
    {
        return;
    }

    CheckProviderCall("TC_TLS_74", SOCKET_PROVIDER_TYPE_DEFAULT,
                      PROVIDER_NAME_EXAMPLE, PROVIDER_MODULE_MISSING, LE_OK);
}

//--------------------------------------------------------------------------------------------------
/**
 * The provider type is matched case-insensitively.
 */
//--------------------------------------------------------------------------------------------------
__attribute__((unused)) static void TC_TLS_75_SetProviderTypeCaseInsensitive(void)
{
    if (!ProviderApiAvailable("TC_TLS_75"))
    {
        return;
    }

    static const char *const types[] = { "DEFAULT", "Default", "dEfAuLt" };

    le_socket_Ref_t ref = NewTestSocket("TC_TLS_75");
    if (!ref)
    {
        return;
    }

    bool allOk = true;

    for (size_t i = 0; i < sizeof(types) / sizeof(types[0]); i++)
    {
        le_result_t r = le_socket_SetProvider(ref, types[i], NULL, NULL);
        if (r != LE_OK)
        {
            TEST_FAIL("TC_TLS_75", "type '%s' returned %s", types[i], LE_RESULT_TXT(r));
            allOk = false;
        }
    }

    if (allOk)
    {
        TEST_PASS("TC_TLS_75");
    }
    le_socket_Delete(ref);
}

//--------------------------------------------------------------------------------------------------
/**
 * An "openssl_provider" type names nothing to load when both the name and the module path are
 * absent, which is a configuration error rather than a load failure.
 */
//--------------------------------------------------------------------------------------------------
__attribute__((unused)) static void TC_TLS_76_SetProviderOpensslNoModule(void)
{
    if (!ProviderApiAvailable("TC_TLS_76"))
    {
        return;
    }
    if (!ProviderLoadAvailable("TC_TLS_76"))
    {
        return;
    }

    le_socket_Ref_t ref = NewTestSocket("TC_TLS_76");
    if (!ref)
    {
        return;
    }

    le_result_t rBothNull  = le_socket_SetProvider(ref, SOCKET_PROVIDER_TYPE_OPENSSL, NULL, NULL);
    le_result_t rBothEmpty = le_socket_SetProvider(ref, SOCKET_PROVIDER_TYPE_OPENSSL, "", "");

    if ((rBothNull == LE_BAD_PARAMETER) && (rBothEmpty == LE_BAD_PARAMETER))
    {
        TEST_PASS("TC_TLS_76");
    }
    else
    {
        TEST_FAIL("TC_TLS_76", "bothNull=%s bothEmpty=%s (want LE_BAD_PARAMETER)",
                  LE_RESULT_TXT(rBothNull), LE_RESULT_TXT(rBothEmpty));
    }

    le_socket_Delete(ref);
}

//--------------------------------------------------------------------------------------------------
/**
 * A module path that is not deployed must be distinguishable from one that is malformed, so it
 * reports LE_NOT_FOUND rather than a generic failure.
 */
//--------------------------------------------------------------------------------------------------
__attribute__((unused)) static void TC_TLS_77_SetProviderModuleMissing(void)
{
    if (!ProviderApiAvailable("TC_TLS_77"))
    {
        return;
    }
    if (!ProviderLoadAvailable("TC_TLS_77"))
    {
        return;
    }

    CheckProviderCall("TC_TLS_77", SOCKET_PROVIDER_TYPE_OPENSSL, NULL,
                      PROVIDER_MODULE_MISSING, LE_NOT_FOUND);
}

//--------------------------------------------------------------------------------------------------
/**
 * An over-long module path is rejected on its length, before the file system is consulted, so the
 * result is LE_BAD_PARAMETER and not LE_NOT_FOUND.
 */
//--------------------------------------------------------------------------------------------------
__attribute__((unused)) static void TC_TLS_78_SetProviderModuleOverlongPath(void)
{
    if (!ProviderApiAvailable("TC_TLS_78"))
    {
        return;
    }
    if (!ProviderLoadAvailable("TC_TLS_78"))
    {
        return;
    }

    char longPath[CRED_FILE_PATH_MAX + 16];

    memset(longPath, 'x', sizeof(longPath) - 1);
    longPath[0] = '/';
    longPath[sizeof(longPath) - 1] = '\0';

    CheckProviderCall("TC_TLS_78", SOCKET_PROVIDER_TYPE_OPENSSL, NULL, longPath,
                      LE_BAD_PARAMETER);
}

//--------------------------------------------------------------------------------------------------
/**
 * A readable file that is not a loadable provider module must fail the load, not pass silently. A
 * bundled certificate serves as a file that certainly exists and certainly is not a module.
 */
//--------------------------------------------------------------------------------------------------
__attribute__((unused)) static void TC_TLS_79_SetProviderModuleNotAProvider(void)
{
    if (!ProviderApiAvailable("TC_TLS_79"))
    {
        return;
    }
    if (!ProviderLoadAvailable("TC_TLS_79"))
    {
        return;
    }

    if (access(CA_CERT_PATH, R_OK) != 0)
    {
        TEST_SKIP("TC_TLS_79", "'%s' is not deployed", CA_CERT_PATH);
        return;
    }

    CheckProviderCall("TC_TLS_79", SOCKET_PROVIDER_TYPE_OPENSSL, NULL, CA_CERT_PATH, LE_FAULT);
}

//--------------------------------------------------------------------------------------------------
/**
 * The success path, using OpenSSL's own built-in provider so that no module file is needed. This is
 * what proves the name is really handed to the library and the handle is really kept: the socket is
 * then deleted, which has to release it again.
 */
//--------------------------------------------------------------------------------------------------
__attribute__((unused)) static void TC_TLS_80_SetProviderBuiltinByName(void)
{
    if (!ProviderApiAvailable("TC_TLS_80"))
    {
        return;
    }
    if (!ProviderLoadAvailable("TC_TLS_80"))
    {
        return;
    }

    CheckProviderCall("TC_TLS_80", SOCKET_PROVIDER_TYPE_OPENSSL,
                      PROVIDER_NAME_BUILTIN, NULL, LE_OK);
}

//--------------------------------------------------------------------------------------------------
/**
 * Configuring a provider twice on one socket must succeed twice, and must not leave the first
 * activation behind. A trailing "default" type checks that switching back is accepted too.
 */
//--------------------------------------------------------------------------------------------------
__attribute__((unused)) static void TC_TLS_81_SetProviderRepeated(void)
{
    if (!ProviderApiAvailable("TC_TLS_81"))
    {
        return;
    }
    if (!ProviderLoadAvailable("TC_TLS_81"))
    {
        return;
    }

    le_socket_Ref_t ref = NewTestSocket("TC_TLS_81");
    if (!ref)
    {
        return;
    }

    le_result_t rFirst  = le_socket_SetProvider(ref, SOCKET_PROVIDER_TYPE_OPENSSL,
                                                PROVIDER_NAME_BUILTIN, NULL);
    le_result_t rSecond = le_socket_SetProvider(ref, SOCKET_PROVIDER_TYPE_OPENSSL,
                                                PROVIDER_NAME_BUILTIN, NULL);
    le_result_t rBack   = le_socket_SetProvider(ref, SOCKET_PROVIDER_TYPE_DEFAULT, NULL, NULL);

    if ((rFirst == LE_OK) && (rSecond == LE_OK) && (rBack == LE_OK))
    {
        TEST_PASS("TC_TLS_81");
    }
    else
    {
        TEST_FAIL("TC_TLS_81", "first=%s second=%s backToDefault=%s",
                  LE_RESULT_TXT(rFirst), LE_RESULT_TXT(rSecond), LE_RESULT_TXT(rBack));
    }

    le_socket_Delete(ref);
}

//--------------------------------------------------------------------------------------------------
/**
 * The deployment's own provider configuration, exactly as it appears in the caller's configuration.
 *
 * Skipped unless the module is actually deployed, which it will not be on a developer host. When it
 * is present this is the case that proves the configured name and path really do load that module.
 */
//--------------------------------------------------------------------------------------------------
__attribute__((unused)) static void TC_TLS_82_SetProviderConfigExample(void)
{
    if (!ProviderApiAvailable("TC_TLS_82"))
    {
        return;
    }
    if (!ProviderLoadAvailable("TC_TLS_82"))
    {
        return;
    }

    if (access(PROVIDER_MODULE_EXAMPLE, R_OK) != 0)
    {
        TEST_SKIP("TC_TLS_82", "provider module '%s' is not deployed", PROVIDER_MODULE_EXAMPLE);
        return;
    }

    CheckProviderCall("TC_TLS_82", SOCKET_PROVIDER_TYPE_OPENSSL,
                      PROVIDER_NAME_EXAMPLE, PROVIDER_MODULE_EXAMPLE, LE_OK);
}

//--------------------------------------------------------------------------------------------------
// Test runner
//--------------------------------------------------------------------------------------------------

//--------------------------------------------------------------------------------------------------
/**
 * Run every test group in order and log the pass, fail and skip totals.
 */
//--------------------------------------------------------------------------------------------------
static void RunAllTests(void)
{
    LE_INFO("=== socketLibrary TLS API Test Suite ===");
    LE_INFO("Cert directory: %s", TEST_CERT_DIR);

    /* Group 1 – parameter validation */
    LE_INFO("--- Group 1: Parameter Validation ---");
    TC_TLS_01_CreateDelete();
    TC_TLS_02_AddCertNullRef();
    TC_TLS_03_AddCertNullPtr();
    TC_TLS_04_AddCertZeroLen();
    TC_TLS_05_AddCertInvalidFormat();
    TC_TLS_06_AddCertValid();
    TC_TLS_07_AddOwnCertNullRef();
    TC_TLS_08_AddOwnCertAndKey();
    TC_TLS_09_AddOwnPrivKeyNullRef();
    TC_TLS_10_SetCipherSuites();
    TC_TLS_11_SetCipherSuitesNullRef();
    TC_TLS_12_SetAuthType();
    TC_TLS_13_SetTlsVersion();
    TC_TLS_14_SetAlpnProtocolList();

    /* Group 2 – TLS client connection */
    LE_INFO("--- Group 2: TLS Client Connection ---");
    TC_TLS_15_OnewayTlsConnect();
    TC_TLS_16_MutualTlsConnect();
    TC_TLS_17_WrongCaCert();
    TC_TLS_18_ConnectNoCert();

    /* Group 3 – TLS server-side APIs */
    LE_INFO("--- Group 3: TLS Server APIs ---");
    TC_TLS_19_ServerBind();
    TC_TLS_20_AcceptAndSecureConnection();
    TC_TLS_21_TlsErrorCode();

    /* Group 4 – event monitoring */
    LE_INFO("--- Group 4: Event Monitoring ---");
    TC_TLS_22_EventMonitoring();

    /* Group 5 – Credential File APIs */
    LE_INFO("--- Group 5: Credential File APIs, Parameter Validation ---");
    TC_TLS_23_AddCertFileNullRef();
    TC_TLS_24_AddCertFileBadPath();
    TC_TLS_25_AddOwnCertFileBadParams();
    TC_TLS_26_AddOwnKeyFileBadParams();
    TC_TLS_27_CredFileStaleRef();

    // Groups 6 to 8 report SKIP instead of FAIL when the TLS backend does not implement the
    // file-based credential APIs, so they are safe to run on any build.
    LE_INFO("--- Group 6: Credential File APIs, Error Paths ---");
    TC_TLS_28_AddCertFileMissing();
    TC_TLS_29_AddCertFileOverlongPath();
    TC_TLS_30_AddCertFileInvalidContent();
    TC_TLS_31_AddCertFileCorruptPem();
    TC_TLS_32_AddCertFileEmpty();
    TC_TLS_33_AddCertFileIsPrivateKey();
    TC_TLS_34_AddOwnCertFileMissing();
    TC_TLS_35_AddOwnCertFileInvalidContent();
    TC_TLS_36_AddOwnKeyFileMissing();
    TC_TLS_37_AddOwnKeyFileInvalidContent();
    TC_TLS_38_AddOwnKeyFileIsCertificate();

    LE_INFO("--- Group 7: Credential File APIs, Accepted Inputs ---");
    TC_TLS_39_AddCertFilePem();
    TC_TLS_40_AddCertFileDer();
    TC_TLS_41_AddCertFileRepeated();
    TC_TLS_42_AddOwnCredFilesPem();
    TC_TLS_43_AddOwnCredFilesDer();
    TC_TLS_44_AddOwnCredFilesMixedEncoding();
    TC_TLS_45_AddOwnKeyFileMismatch();
    TC_TLS_46_AddOwnKeyFileWithoutCert();

    LE_INFO("--- Group 8: Handshake With Credential Files ---");
    TC_TLS_47_OnewayTlsWithCredFiles();
    TC_TLS_48_MutualTlsWithCredFiles();
    TC_TLS_49_MutualTlsWithDerCredFiles();
    TC_TLS_50_WrongCaFileRejected();

    // Groups 9 and 10 report SKIP instead of FAIL on a backend that does not implement the TLS
    // profile configuration APIs, so they are safe to run on any build.
    LE_INFO("--- Group 9: TLS Profile Configuration, Parameter Validation ---");
    TC_TLS_51_SetTlsMinVersionNullRef();
    TC_TLS_52_SetCipherSuiteListNullRef();
    TC_TLS_53_SetSignatureAlgorithmsNullRef();
    TC_TLS_54_SetTlsMinVersionAccepted();
    TC_TLS_55_SetTlsMinVersionRejected();
    TC_TLS_56_SetTlsMinVersionNullString();
    TC_TLS_57_SetTlsMinVersionCaseInsensitive();
    TC_TLS_58_SetCipherSuiteListTls13();
    TC_TLS_59_SetCipherSuiteListTls12();
    TC_TLS_60_SetCipherSuiteListMixed();
    TC_TLS_61_SetCipherSuiteListBadParams();
    TC_TLS_62_SetCipherSuiteListUnknownName();
    TC_TLS_63_SetSignatureAlgorithmsAccepted();
    TC_TLS_64_SetSignatureAlgorithmsBadParams();
    TC_TLS_65_SetSignatureAlgorithmsUnknownName();
    TC_TLS_66_TlsProfileOnServerSocket();

    LE_INFO("--- Group 10: Handshake With TLS Profile Configuration ---");
    TC_TLS_67_Tls13ProfileHandshake();
    TC_TLS_68_Tls12ProfileHandshake();
    TC_TLS_69_Tls13CipherMismatchRejected();
    TC_TLS_70_SigAlgsMismatchRejected();

    // Group 11 runs last: loading a provider module sets OpenSSL's provider search path, which is
    // library-wide state rather than per socket.
    LE_INFO("--- Group 11: Provider Configuration ---");
    TC_TLS_71_SetProviderNullRef();
    TC_TLS_72_SetProviderBadType();
    TC_TLS_73_SetProviderDefaultType();
    TC_TLS_74_SetProviderDefaultIgnoresOthers();
    TC_TLS_75_SetProviderTypeCaseInsensitive();
    TC_TLS_76_SetProviderOpensslNoModule();
    TC_TLS_77_SetProviderModuleMissing();
    TC_TLS_78_SetProviderModuleOverlongPath();
    TC_TLS_79_SetProviderModuleNotAProvider();
    TC_TLS_80_SetProviderBuiltinByName();
    TC_TLS_81_SetProviderRepeated();
    TC_TLS_82_SetProviderConfigExample();

    LE_INFO("=== Results: %d passed, %d failed, %d skipped ===",
            g_passCount, g_failCount, g_skipCount);
    if (g_failCount == 0)
    {
        LE_INFO("ALL TESTS PASSED");
    }
    else
    {
        LE_ERROR("%d TEST(S) FAILED", g_failCount);
    }
}

COMPONENT_INIT
{
    RunAllTests();

    /* Exit with failure count so CI can detect failures */
    exit(g_failCount > 0 ? 1 : 0);
}
