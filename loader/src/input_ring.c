/* SPDX-License-Identifier: MIT
 *
 * hid's rings of samples (input.h's in_ring_read): the console's keyboard
 * and mouse keep their last 17 samples in shared memory, a header (its
 * tail: the newest entry; its count) and the entries, each a sampling
 * number and then the sample, whose own first field is its number again.
 * input_nx.c reads them every frame, all the samples since the last, so a
 * quick key press and every bit of the mouse's motion count.
 *
 * libounce's hidGetKeyboardStates and hidGetMouseStates read them the
 * same way (_hidGetStates: newest at the tail, then back; an entry whose
 * number changed while it was copied is being written), but start over,
 * with no limit, whenever two neighbours' numbers are not consecutive; and
 * nothing has shown yet that Switch 2's keyboard and mouse rings always
 * are. On the display's thread that would be a hang with no way out (no
 * menu, no quit). Here a gap ends the read, the newer side kept, and an
 * entry being written is tried again a few times: at worst a frame gets
 * only its newest sample, as with one sample a frame.
 *
 * No other code of the loader's: tests/input-ring-test.c builds it alone.
 */
#include "input.h"

#include <string.h>

#define TRIES 4   /* the newest entry being written: tried this often */

size_t in_ring_read(const uint64_t *tail_p, const uint64_t *count_p, const void *storage, size_t nentries,
                    size_t stride, size_t state_off, size_t state_size, size_t sn_off, void *out, size_t max)
{
    if (!nentries || !max)
        return 0;
    for (int attempt = 0; attempt < TRIES; attempt++) {
        int64_t count = (int64_t)__atomic_load_n(count_p, __ATOMIC_ACQUIRE);
        uint64_t tail = __atomic_load_n(tail_p, __ATOMIC_ACQUIRE) % nentries;
        if (count <= 0)
            return 0;
        if ((uint64_t)count > max)
            count = (int64_t)max;
        if ((uint64_t)count > nentries)
            count = (int64_t)nentries;
        size_t got = 0;
        int torn = 0;
        uint64_t newer = 0;
        for (size_t k = 0; k < (size_t)count; k++) {
            size_t idx = (size_t)((tail + nentries - k) % nentries);
            const uint8_t *e = (const uint8_t *)storage + idx * stride;
            uint8_t *o = (uint8_t *)out + got * state_size;
            uint64_t sn0 = __atomic_load_n((const uint64_t *)e, __ATOMIC_ACQUIRE);
            memcpy(o, e + state_off, state_size);
            uint64_t sn1 = __atomic_load_n((const uint64_t *)e, __ATOMIC_ACQUIRE);
            if (sn0 != sn1) {
                torn = 1;   /* being written: the newer ones read so far stand */
                break;
            }
            uint64_t sn;
            memcpy(&sn, o + sn_off, sizeof(sn));
            if (got && newer - sn != 1)
                break;      /* a gap (or an entry written since): what is behind it is older */
            newer = sn;
            got++;
        }
        if (got || !torn)
            return got;
    }
    return 0;
}
