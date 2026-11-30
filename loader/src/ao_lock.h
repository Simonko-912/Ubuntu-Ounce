/* SPDX-License-Identifier: MIT
 *
 * A mutex for the loader's own data, on either platform.
 */
#pragma once

#ifdef AO_HOST
#include <pthread.h>
typedef pthread_mutex_t ao_lock_t;
static inline void ao_lock_init(ao_lock_t *l) { pthread_mutex_init(l, NULL); }
static inline void ao_lock(ao_lock_t *l) { pthread_mutex_lock(l); }
static inline void ao_unlock(ao_lock_t *l) { pthread_mutex_unlock(l); }
/* 1 if the lock was free and is held now, 0 (not held) if another has it. */
static inline int ao_trylock(ao_lock_t *l) { return pthread_mutex_trylock(l) == 0; }
#else
#include <switch.h>
typedef Mutex ao_lock_t;
static inline void ao_lock_init(ao_lock_t *l) { mutexInit(l); }
static inline void ao_lock(ao_lock_t *l) { mutexLock(l); }
static inline void ao_unlock(ao_lock_t *l) { mutexUnlock(l); }
static inline int ao_trylock(ao_lock_t *l) { return mutexTryLock(l); }
#endif
