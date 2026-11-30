// threading_alt.h - storage type for Mbed TLS's alternate threading backend.
//
// We build mbedtls with MBEDTLS_THREADING_C + MBEDTLS_THREADING_ALT. The
// concrete implementation lives in fs_net_http.cpp (std::mutex), so this header
// only needs a C-compatible opaque pointer. Keeping it here (instead of
// patching the vendored SDK) means scripts/fetch_3rdparty.py can regenerate
// 3rdparty/ without losing the configuration.
#pragma once

#ifdef __cplusplus
extern "C" {
#endif

typedef struct mbedtls_threading_mutex_t {
  void* mutex;
} mbedtls_threading_mutex_t;

#ifdef __cplusplus
}
#endif
