#ifndef DELTAQ_H
#define DELTAQ_H

#include <pthread.h>
#include <time.h>

struct job {
    struct job      *next;
    long             delta_ms;
    int              id;
    struct timespec  due;
};

struct job_queue {
    pthread_mutex_t  mutex;
    pthread_cond_t   ready_cond;
    pthread_cond_t   timer_cond;
    struct job      *delta_head;
    struct job      *ready_head;
    struct job      *ready_tail;
    int              shutting_down;
    struct timespec  last_tick;
};

/* Supplied by the application (as in job-queue3.c). */
extern void process_job(struct job *job);

void  jq_init(struct job_queue *q);
void  jq_destroy(struct job_queue *q);
int   jq_schedule(struct job_queue *q, int id, long delay_ms);
int   jq_advance(struct job_queue *q, long elapsed_ms);
void  jq_shutdown(struct job_queue *q);
void *timer_thread(void *arg);
void *worker_thread(void *arg);

struct timespec ts_add_ms(struct timespec t, long ms);
int             ts_before(struct timespec a, struct timespec b);

#endif
