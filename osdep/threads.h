#ifndef MP_OSDEP_THREADS_H_
#define MP_OSDEP_THREADS_H_

#include "config.h"

#if HAVE_WIN32_THREADS
#include "threads-win32.h"
#else
#include "threads-posix.h"
#endif

#include "osdep/compiler.h"  // for thread_local

// Start a thread which nobody has to join. Returns 0 on success.
int mp_thread_create_detached(MP_THREAD_VOID (*fn)(void *), void *arg);

// Every player core holds a reference. Dropping the last one waits for the end
// of all detached threads, as libmpv can be unloaded after that. So they have to
// end on their own once their core is destroyed.
void mp_detached_threads_ref(void);
void mp_detached_threads_unref(void);

#endif
