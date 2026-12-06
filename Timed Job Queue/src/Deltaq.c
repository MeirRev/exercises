#include "Deltaq.h"

#include <stdlib.h>

/* ---------- time helpers ---------- */

struct timespec ts_add_ms(struct timespec t, long ms)
{
    t.tv_sec  += ms / 1000;
    t.tv_nsec += (ms % 1000) * 1000000L;
    if (t.tv_nsec >= 1000000000L) {
        t.tv_sec  += 1;
        t.tv_nsec -= 1000000000L;
    }
    return t;
}

int ts_before(struct timespec a, struct timespec b)
{
    if (a.tv_sec != b.tv_sec)
        return a.tv_sec < b.tv_sec;
    return a.tv_nsec < b.tv_nsec;
}

/* Milliseconds from 'from' to 'to', rounded up; 0 if 'to' is not after 'from'. */
static long ms_since_ceil(struct timespec from, struct timespec to)
{
    long long ns = (long long)(to.tv_sec - from.tv_sec) * 1000000000LL
                 + (to.tv_nsec - from.tv_nsec);
    if (ns <= 0)
        return 0;
    return (long)((ns + 999999LL) / 1000000LL);
}

/* Milliseconds from 'from' to 'to', rounded down; 0 if 'to' is not after 'from'. */
static long ms_since_floor(struct timespec from, struct timespec to)
{
    long long ns = (long long)(to.tv_sec - from.tv_sec) * 1000000000LL
                 + (to.tv_nsec - from.tv_nsec);
    if (ns <= 0)
        return 0;
    return (long)(ns / 1000000LL);
}

/* ---------- init / destroy ---------- */

void jq_init(struct job_queue *q)
{
    pthread_mutex_init(&q->mutex, NULL);
    pthread_cond_init(&q->ready_cond, NULL);

    pthread_condattr_t attr;
    pthread_condattr_init(&attr);
    pthread_condattr_setclock(&attr, CLOCK_MONOTONIC);
    pthread_cond_init(&q->timer_cond, &attr);
    pthread_condattr_destroy(&attr);

    q->delta_head = NULL;
    q->ready_head = NULL;
    q->ready_tail = NULL;
    q->shutting_down = 0;
    clock_gettime(CLOCK_MONOTONIC, &q->last_tick);
}

static void free_list(struct job *head)
{
    struct job *p = head;
    while (p != NULL) {
        struct job *next = p->next;
        free(p);
        p = next;
    }
}

/* Call only after all threads using the queue have been joined. */
void jq_destroy(struct job_queue *q)
{
    free_list(q->delta_head);
    free_list(q->ready_head);

    q->delta_head = NULL;
    q->ready_head = q->ready_tail = NULL;

    pthread_cond_destroy(&q->ready_cond);
    pthread_cond_destroy(&q->timer_cond);
    pthread_mutex_destroy(&q->mutex);
}

/* ---------- delayed submission (delta queue insert) ---------- */

int jq_schedule(struct job_queue *q, int id, long delay_ms)
{
    if (delay_ms < 0)
        return -1;

    struct job *job = malloc(sizeof *job);
    if (job == NULL)
        return -1;
    job->id = id;
    job->next = NULL;

    pthread_mutex_lock(&q->mutex);

    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    job->due = ts_add_ms(now, delay_ms);

    /* Deltas are relative to the last tick, so count the time since it. */
    long remaining = delay_ms + ms_since_ceil(q->last_tick, now);

    struct job *prev = NULL;
    struct job *cur  = q->delta_head;
    while (cur != NULL && remaining >= cur->delta_ms) {   /* >= keeps ties FIFO */
        remaining -= cur->delta_ms;
        prev = cur;
        cur  = cur->next;
    }

    job->delta_ms = remaining;
    job->next     = cur;
    if (cur != NULL)
        cur->delta_ms -= job->delta_ms;

    if (prev == NULL) {
        q->delta_head = job;
        pthread_cond_signal(&q->timer_cond);    /* new head: the timer must recompute its deadline */
    } else {
        prev->next = job;
    }

    pthread_mutex_unlock(&q->mutex);
    return 0;
}

/* ---------- advancing time ---------- */

static void ready_push(struct job_queue *q, struct job *job)
{
    job->next = NULL;
    if (q->ready_tail == NULL)
        q->ready_head = job;
    else
        q->ready_tail->next = job;
    q->ready_tail = job;
}

/* Same as jq_advance, but the caller must already hold q->mutex. */
static int advance_locked(struct job_queue *q, long elapsed_ms)
{
    int released = 0;

    q->last_tick = ts_add_ms(q->last_tick, elapsed_ms);   /* before the loop consumes elapsed_ms */

    while (q->delta_head != NULL && elapsed_ms >= q->delta_head->delta_ms) {
        struct job *job = q->delta_head;
        elapsed_ms -= job->delta_ms;
        q->delta_head = job->next;
        job->delta_ms = 0;                                  /* a ready job has nothing left to wait */
        ready_push(q, job);
        pthread_cond_signal(&q->ready_cond);
        released++;
    }

    if (q->delta_head != NULL)
        q->delta_head->delta_ms -= elapsed_ms;              /* leftover time */

    return released;
}

/* Returns the number of jobs released, or -1 on bad input. */
int jq_advance(struct job_queue *q, long elapsed_ms)
{
    if (elapsed_ms < 0)
        return -1;

    pthread_mutex_lock(&q->mutex);
    int released = advance_locked(q, elapsed_ms);
    pthread_mutex_unlock(&q->mutex);
    return released;
}

/* ---------- threads ---------- */

/* Sleeps until the head of the delta queue is due (or until woken because
 * the head changed or shutdown started), then advances time by what
 * really passed. */
void *timer_thread(void *arg)
{
    struct job_queue *q = arg;

    pthread_mutex_lock(&q->mutex);

    while (!q->shutting_down) {
        if (q->delta_head == NULL) {
            pthread_cond_wait(&q->timer_cond, &q->mutex);
        } else {
            struct timespec deadline = ts_add_ms(q->last_tick, q->delta_head->delta_ms);
            pthread_cond_timedwait(&q->timer_cond, &q->mutex, &deadline);
        }

        struct timespec now;
        clock_gettime(CLOCK_MONOTONIC, &now);
        long elapsed = ms_since_floor(q->last_tick, now);
        if (elapsed > 0)
            advance_locked(q, elapsed);
    }

    pthread_mutex_unlock(&q->mutex);
    return NULL;
}

void *worker_thread(void *arg)
{
    struct job_queue *q = arg;

    for (;;) {
        pthread_mutex_lock(&q->mutex);

        while (q->ready_head == NULL && !q->shutting_down)
            pthread_cond_wait(&q->ready_cond, &q->mutex);

        if (q->ready_head == NULL) {            /* woken for shutdown, nothing left */
            pthread_mutex_unlock(&q->mutex);
            break;
        }

        struct job *job = q->ready_head;
        q->ready_head = job->next;
        if (q->ready_head == NULL)
            q->ready_tail = NULL;

        pthread_mutex_unlock(&q->mutex);

        process_job(job);                       /* outside the lock */
        free(job);
    }
    return NULL;
}

void jq_shutdown(struct job_queue *q)
{
    pthread_mutex_lock(&q->mutex);
    q->shutting_down = 1;
    pthread_cond_broadcast(&q->ready_cond);     /* every worker must see the flag */
    pthread_cond_signal(&q->timer_cond);        /* and the timer, which may be asleep */
    pthread_mutex_unlock(&q->mutex);
}