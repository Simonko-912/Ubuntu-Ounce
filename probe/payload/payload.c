/* SPDX-License-Identifier: MIT
 *
 * A small Linux aarch64 shared library that the probe (and the PC test)
 * maps with the loader's image code and calls into. It is built without a
 * libc, so it makes no call the probe would have to provide.
 */
#include <stdint.h>

static long counter;
static const char message[] = "payload data reached through adrp";
/* A pointer in .data: needs an R_AARCH64_RELATIVE relocation. */
const char *message_ptr = message;
long big_table[4096] = {1}; /* 32 KiB of .data */
static long bss_table[8192];  /* 64 KiB of .bss */

long pl_counter(void)
{
    return ++counter;
}

const char *pl_message(void)
{
    return message_ptr;
}

long pl_tables(void)
{
    /* .data must hold its initial values and .bss read as zero; then both
     * must be writable. */
    long sum = big_table[0] * 1000;
    for (int i = 0; i < 8192; i++)
        sum += bss_table[i];
    bss_table[8191] = 7;
    big_table[4095] = 5;
    return sum + bss_table[8191] + big_table[4095];
}
