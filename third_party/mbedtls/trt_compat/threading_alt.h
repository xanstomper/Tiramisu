/*
 * Tiramisu alternate Mbed TLS mutex type (MBEDTLS_THREADING_ALT).
 * Local addition to the vendored Mbed TLS tree; implemented in
 * src/trt/tls_provider.cpp on top of SRWLOCK (Win32/UWP) or pthreads.
 */
#ifndef TIRAMISU_TRT_MBEDTLS_THREADING_ALT_H
#define TIRAMISU_TRT_MBEDTLS_THREADING_ALT_H

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>

typedef struct mbedtls_threading_mutex_t {
    SRWLOCK lock;
    int initialized;
} mbedtls_threading_mutex_t;
#else
#include <pthread.h>

typedef struct mbedtls_threading_mutex_t {
    pthread_mutex_t lock;
    int initialized;
} mbedtls_threading_mutex_t;
#endif

#endif /* TIRAMISU_TRT_MBEDTLS_THREADING_ALT_H */
