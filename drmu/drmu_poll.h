#ifndef _DRMU_DRMU_POLL_H
#define _DRMU_DRMU_POLL_H

#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

struct drmu_env_s;
struct drmu_atomic_s;

struct drmu_queue_s;
typedef struct drmu_queue_s drmu_queue_t;

drmu_queue_t * drmu_queue_new(struct drmu_env_s * const du);
drmu_queue_t * drmu_queue_ref(drmu_queue_t * const dq);
void drmu_queue_unref(drmu_queue_t ** const ppdq);

// Unref and wait for all other unrefs to occur
void drmu_queue_finish(drmu_queue_t ** const ppdq);

typedef enum drmu_queue_merge_e {
    DRMU_QUEUE_MERGE_MERGE,   // Merge with last existing (default)
    DRMU_QUEUE_MERGE_DROP,    // Drop new request
    DRMU_QUEUE_MERGE_REPLACE, // Replace previous request
    DRMU_QUEUE_MERGE_QUEUE,   // Queue both
} drmu_queue_merge_t;

// Q the atomic on its associated env in the given q
//
// in-progress = The commit has been done but no ack yet
// pending     = Commit Qed to be done when the in-progress commit has
//               completed
//
// If no in-progress commit then this will be committed immediately
// otherwise it becomes the pending commit
// If there is a pending commit this atomic will be merged with it
// Commits are done with the PAGE_FLIP flag set so we expect the ack
// on the next page flip.
//
// If this returns 0 then any commit callbacks on the atomic will be called
// exactly once. Normally that is on commit, but if the atomic will never be
// committed (it was empty, was dropped by _MERGE_DROP, or is later replaced
// by _MERGE_REPLACE) then they are called at the point it is discarded, in
// the thread making the queue call. If this returns an error they are not
// called.
int drmu_queue_queue_tagged(drmu_queue_t * const aq,
                            const unsigned int tag, const drmu_queue_merge_t qmerge,
                            struct drmu_atomic_s ** ppda);
static inline int
drmu_queue_queue(drmu_queue_t * const aq, struct drmu_atomic_s ** const ppda)
{
    return drmu_queue_queue_tagged(aq, 0, DRMU_QUEUE_MERGE_MERGE, ppda);
}

// Default Q
drmu_queue_t * drmu_env_queue_default(struct drmu_env_s * const du);

// drmu_atomic_queue_qno(ppda, 0)
int drmu_atomic_queue(struct drmu_atomic_s ** ppda);

// Wait for there to be no pending commit (there may be a commit in
// progress)
// Returns 0 if OK, -ETIMEDOUT if still pending after 1 second
int drmu_queue_wait(drmu_queue_t * const aq);

// Wait on default q
int drmu_env_queue_wait(struct drmu_env_s * const du);

// Keep a ref on the previous atomics until overwren by new atomics
// Needed for most displays, not needed for writeback
// Default queue keep_last state is true
void drmu_queue_keep_last_set(drmu_queue_t * const aq, const bool keep_last);

// Set a lock on this queue after a successful commit, next commit will not
// proceed until _queue_unlock is called.
// If _keep_last_set is false it also postpones the atomic unref until the
// unlock.
// This is primarily for use with writeback fences
void drmu_queue_lock_on_commit_set(drmu_queue_t * const aq, const bool lock);
int drmu_queue_unlock(drmu_queue_t * const aq);

#ifdef __cplusplus
}
#endif
#endif

