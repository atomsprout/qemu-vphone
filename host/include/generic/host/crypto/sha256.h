/*
 * No host specific SHA-256 acceleration.
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#ifndef GENERIC_HOST_CRYPTO_SHA256_H
#define GENERIC_HOST_CRYPTO_SHA256_H

#define HAVE_SHA256_ACCEL  false
#define ATTR_SHA256_ACCEL

void sha256h_accel(void *d, const void *n, const void *m)
    QEMU_ERROR("unsupported accel");
void sha256h2_accel(void *d, const void *n, const void *m)
    QEMU_ERROR("unsupported accel");
void sha256su0_accel(void *d, const void *m)
    QEMU_ERROR("unsupported accel");
void sha256su1_accel(void *d, const void *n, const void *m)
    QEMU_ERROR("unsupported accel");

#endif /* GENERIC_HOST_CRYPTO_SHA256_H */
