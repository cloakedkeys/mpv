/*
 * This file is part of mpv.
 *
 * mpv is free software; you can redistribute it and/or
 * modify it under the terms of the GNU Lesser General Public
 * License as published by the Free Software Foundation; either
 * version 2.1 of the License, or (at your option) any later version.
 *
 * mpv is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU Lesser General Public License for more details.
 *
 * You should have received a copy of the GNU Lesser General Public
 * License along with mpv.  If not, see <http://www.gnu.org/licenses/>.
 */

#include <stdatomic.h>
#include <stdbool.h>
#include <stdlib.h>

#include "misc/mp_assert.h"
#include "threads.h"

// Private, as other code has to use mp_thread_create_detached().
#if HAVE_WIN32_THREADS
#define raw_detach CloseHandle
#else
#define raw_detach pthread_detach
#endif

struct detached_thread {
    struct detached_thread *next;
    mp_thread thread;
    MP_THREAD_VOID (*fn)(void *);
    void *arg;
    bool detached;    // not in the list anymore, only accessed by the thread
    atomic_bool done; // about to end, joining it doesn't block
};

static mp_static_mutex lock = MP_STATIC_MUTEX_INITIALIZER;
// --- protected by lock
static struct detached_thread *threads;
static int num_users;

static MP_THREAD_VOID detached_thread(void *p)
{
    struct detached_thread *t = p;
    t->fn(t->arg);
    if (t->detached) {
        free(t);
    } else {
        atomic_store(&t->done, true);
    }
    MP_THREAD_RETURN();
}

// Remove threads from the list, and return them. Must be called locked.
static struct detached_thread *take_threads(bool all)
{
    struct detached_thread *taken = NULL;
    struct detached_thread **cur = &threads;
    while (*cur) {
        struct detached_thread *t = *cur;
        bool self = mp_thread_id_equal(mp_thread_get_id(t->thread),
                                       mp_thread_current_id());
        if (!self && (all || atomic_load(&t->done))) {
            *cur = t->next;
            t->next = taken;
            taken = t;
        } else if (self && all) {
            // This thread destroys the last core, and can't join itself.
            *cur = t->next;
            raw_detach(t->thread);
            t->detached = true;
        } else {
            cur = &t->next;
        }
    }
    return taken;
}

static void join_threads(struct detached_thread *t)
{
    while (t) {
        struct detached_thread *next = t->next;
        mp_thread_join(t->thread);
        free(t);
        t = next;
    }
}

int mp_thread_create_detached(MP_THREAD_VOID (*fn)(void *), void *arg)
{
    struct detached_thread *t = malloc(sizeof(*t));
    if (!t)
        return -1;
    *t = (struct detached_thread){.fn = fn, .arg = arg};

    mp_mutex_lock(&lock);
    struct detached_thread *ended = take_threads(false);
    int r = mp_thread_create(&t->thread, detached_thread, t);
    if (!r) {
        t->next = threads;
        threads = t;
    }
    mp_mutex_unlock(&lock);

    join_threads(ended);
    if (r)
        free(t);
    return r;
}

void mp_detached_threads_ref(void)
{
    mp_mutex_lock(&lock);
    num_users++;
    mp_mutex_unlock(&lock);
}

void mp_detached_threads_unref(void)
{
    mp_mutex_lock(&lock);
    mp_assert(num_users > 0);
    num_users--;
    // With other users left, their threads can still run for a long time.
    struct detached_thread *ended = take_threads(!num_users);
    mp_mutex_unlock(&lock);

    join_threads(ended);
}
