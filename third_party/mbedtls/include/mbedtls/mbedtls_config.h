/*
 * Tiramisu local change: the vendored Mbed TLS 3.6.8 default configuration
 * file is replaced by a pointer to the project configuration in
 * third_party/mbedtls/trt_compat/trt_mbedtls_config.h (recorded in
 * third_party/mbedtls/VENDORING.md). The original upstream file is
 * available in the mbedtls-3.6.8 release tarball.
 */
#ifndef TIRAMISU_MBEDTLS_CONFIG_SHIM_H
#define TIRAMISU_MBEDTLS_CONFIG_SHIM_H
#include "../../trt_compat/trt_mbedtls_config.h"
#endif
