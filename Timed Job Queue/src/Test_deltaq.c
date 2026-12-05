/* Test driver for the delta-queue job system: runs TC-1.1 .. TC-3.3. */
#include "Deltaq.h"

#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define MAX_JOBS 2000

/* ---------- instrumentation used by process_job ---------- */

static atomic_int run_count[MAX_JOBS];
static atomic_int run_order[MAX_JOBS];   /* position in which each job ran */
static atomic_int order_counter;
static atomic_int early_runs;
static atomic_int work_ms;               /* simulated work per job (TC-3.3) */
static struct timespec run_time[MAX_JOBS];

void process_job(struct job *job)
{
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);

    if (ts_before(now, job->due))
        atomic_fetch_add(&early_runs, 1);

    run_time[job->id] = now;
    atomic_store(&run_order[job->id], atomic_fetch_add(&order_counter, 1));
    atomic_fetch_add(&run_count[job->id], 1);

    int ms = atomic_load(&work_ms);
    if (ms > 0) {
        struct timespec w = { ms / 1000, (ms % 1000) * 1000000L };
        nanosleep(&w, NULL);
    }
}

static void reset_counters(void)
{
    for (int i = 0; i < MAX_JOBS; i++) {
        atomic_store(&run_count[i], 0);
        atomic_store(&run_order[i], -1);
    }
    atomic_store(&order_counter, 0);
    atomic_store(&early_runs, 0);
    atomic_store(&work_ms, 0);
}

/* ---------- helpers ---------- */

static int failures = 0;

/* Prints one test block: what the guide expects, what we measured, and the verdict. */
static void report(const char *id, const char *title, const char *scenario,
                   const char *expected, const char *actual, int ok)
{
    printf("==================================================================\n");
    printf("%s  %s\n", id, title);
    printf("------------------------------------------------------------------\n");
    printf("Scenario : %s\n", scenario);
    printf("Expected : %s\n", expected);
    printf("Actual   : %s\n", actual);
    printf("Result   : %s\n\n", ok ? "PASS" : "FAIL");
    if (!ok)
        failures++;
}

static int deltas_equal(struct job_queue *q, const long *expect, int n, char *out, size_t outsz)
{
    int i = 0, ok = 1;
    size_t len = 0;
    out[0] = '\0';
    for (struct job *p = q->delta_head; p != NULL; p = p->next, i++) {
        len += (size_t)snprintf(out + len, outsz - len, "%s%ld", i ? "," : "", p->delta_ms);
        if (i >= n || p->delta_ms != expect[i])
            ok = 0;
    }
    return ok && i == n;
}

static long ms_between(struct timespec a, struct timespec b)
{
    return (b.tv_sec - a.tv_sec) * 1000L + (b.tv_nsec - a.tv_nsec) / 1000000L;
}

static double cpu_seconds(void)
{
    struct timespec t;
    clock_gettime(CLOCK_PROCESS_CPUTIME_ID, &t);
    return t.tv_sec + t.tv_nsec / 1e9;
}

/* For single-threaded structure tests: put last_tick slightly in the future so
 * jq_schedule adds no "time since last tick" offset and deltas are exact. */
static void freeze_clock(struct job_queue *q)
{
    clock_gettime(CLOCK_MONOTONIC, &q->last_tick);
    q->last_tick = ts_add_ms(q->last_tick, 1000);
}

/* Start timer + workers on q. */
struct system {
    struct job_queue q;
    pthread_t timer;
    pthread_t workers[16];
    int nworkers;
};

static void system_start(struct system *s, int nworkers)
{
    jq_init(&s->q);
    s->nworkers = nworkers;
    pthread_create(&s->timer, NULL, timer_thread, &s->q);
    for (int i = 0; i < nworkers; i++)
        pthread_create(&s->workers[i], NULL, worker_thread, &s->q);
}

static void system_stop(struct system *s)
{
    jq_shutdown(&s->q);
    pthread_join(s->timer, NULL);
    for (int i = 0; i < s->nworkers; i++)
        pthread_join(s->workers[i], NULL);
    jq_destroy(&s->q);
}

static void sleep_ms(long ms)
{
    struct timespec t = { ms / 1000, (ms % 1000) * 1000000L };
    nanosleep(&t, NULL);
}

/* ---------- TC-1.x: delta ordering ---------- */

static void tc_1_1(void)
{
    char buf[256], msg[512];
    struct job_queue q;
    long delays[] = { 100, 250, 500 }, expect[] = { 100, 150, 250 };

    /* Structure check: freeze time by inserting right after init. */
    jq_init(&q);
    freeze_clock(&q);
    for (int i = 0; i < 3; i++)
        jq_schedule(&q, i, delays[i]);
    int ok_deltas = deltas_equal(&q, expect, 3, buf, sizeof buf);
    jq_destroy(&q);

    /* Execution check with real threads. */
    reset_counters();
    struct system s;
    system_start(&s, 4);
    for (int i = 0; i < 3; i++)
        jq_schedule(&s.q, i, delays[i]);
    sleep_ms(600);
    system_stop(&s);
    int ok_order = run_order[0] == 0 && run_order[1] == 1 && run_order[2] == 2;

    snprintf(msg, sizeof msg, "deltas = [%s]; execution order = 100ms, 250ms, 500ms%s; ran early = %d",
             buf, ok_order ? "" : " (WRONG)", atomic_load(&early_runs));
    report("TC-1.1", "Delta Ordering",
           "Enqueue jobs with ascending delays: 100ms, 250ms, 500ms.",
           "deltas = [100,150,250]; execution order = 100ms, 250ms, 500ms; ran early = 0",
           msg, ok_deltas && ok_order && early_runs == 0);
}

static void tc_1_2(void)
{
    char buf[256], msg[512];
    struct job_queue q;
    long delays[] = { 400, 100, 250, 100 }, expect[] = { 100, 0, 150, 150 };

    jq_init(&q);
    freeze_clock(&q);
    for (int i = 0; i < 4; i++)
        jq_schedule(&q, i, delays[i]);
    int ok_deltas = deltas_equal(&q, expect, 4, buf, sizeof buf);

    /* Release the two tied 100ms jobs and check FIFO order in ready. */
    int released = jq_advance(&q, 100);
    int ok_tie = released == 2 && q.ready_head && q.ready_head->id == 1
              && q.ready_head->next && q.ready_head->next->id == 3;
    jq_destroy(&q);

    reset_counters();
    struct system s;
    system_start(&s, 4);
    for (int i = 0; i < 4; i++)
        jq_schedule(&s.q, i, delays[i]);
    sleep_ms(500);
    system_stop(&s);
    int all_once = 1;
    for (int i = 0; i < 4; i++)
        all_once &= run_count[i] == 1;
    int ok_order = run_order[2] > run_order[1] && run_order[2] > run_order[3]
                && run_order[0] > run_order[2];

    snprintf(msg, sizeof msg, "deltas = [%s]; both 100ms jobs released first, in submit order: %s; "
             "then 250ms, then 400ms: %s; ran early = %d",
             buf, ok_tie ? "yes" : "no", ok_order ? "yes" : "no", atomic_load(&early_runs));
    report("TC-1.2", "Delta Ordering",
           "Submit out-of-order and tied delays: 400ms, 100ms, 250ms, 100ms.",
           "deltas = [100,0,150,150]; both 100ms jobs released first, in submit order: yes; "
           "then 250ms, then 400ms: yes; ran early = 0",
           msg, ok_deltas && ok_tie && all_once && ok_order && early_runs == 0);
}

static void tc_1_3(void)
{
    char msg[512];
    reset_counters();
    struct system s;
    system_start(&s, 4);

    struct timespec t0;
    clock_gettime(CLOCK_MONOTONIC, &t0);
    jq_schedule(&s.q, 0, 0);                    /* empty queue */
    sleep_ms(50);
    jq_schedule(&s.q, 1, 300);                  /* make the queue active */
    jq_schedule(&s.q, 2, 200);
    struct timespec t1;
    clock_gettime(CLOCK_MONOTONIC, &t1);
    jq_schedule(&s.q, 3, 0);                    /* active queue */
    sleep_ms(400);
    system_stop(&s);

    long lat_empty  = ms_between(t0, run_time[0]);
    long lat_active = ms_between(t1, run_time[3]);
    int ok = run_count[0] == 1 && run_count[3] == 1 && run_count[1] == 1 && run_count[2] == 1
          && lat_empty <= 5 && lat_active <= 5
          && run_order[3] < run_order[2] && run_order[2] < run_order[1] && early_runs == 0;

    snprintf(msg, sizeof msg, "0ms job ran after %ld ms (empty queue) and %ld ms (active queue); "
             "other jobs ran in order 200ms, 300ms: %s; ran early = %d",
             lat_empty, lat_active, (run_order[2] < run_order[1]) ? "yes" : "no",
             atomic_load(&early_runs));
    report("TC-1.3", "Delta Ordering",
           "Submit a 0ms delay job on an empty queue and on an active queue.",
           "0ms job runs promptly (<= 5 ms) in both cases; other jobs ran in order 200ms, 300ms: yes; ran early = 0",
           msg, ok);
}

/* ---------- TC-2.x: time and expiration (deterministic, no threads) ---------- */

static void tc_2_1(void)
{
    char buf[256], msg[512];
    struct job_queue q;
    long delays[] = { 100, 150, 200, 600 }, expect[] = { 350 };

    jq_init(&q);
    freeze_clock(&q);
    for (int i = 0; i < 4; i++)
        jq_schedule(&q, i, delays[i]);
    int released = jq_advance(&q, 250);
    int ok_left = deltas_equal(&q, expect, 1, buf, sizeof buf) && q.delta_head->id == 3;
    int ok_ready = q.ready_head && q.ready_head->id == 0 && q.ready_head->next->id == 1
                && q.ready_head->next->next->id == 2;
    jq_destroy(&q);

    snprintf(msg, sizeof msg, "released %d jobs (100ms, 150ms, 200ms in order: %s); remaining deltas = [%s]",
             released, ok_ready ? "yes" : "no", buf);
    report("TC-2.1", "Time & Expiration",
           "Schedule 100ms, 150ms, 200ms, 600ms; advance time by 250ms in one step.",
           "released 3 jobs (100ms, 150ms, 200ms in order: yes); remaining deltas = [350]",
           msg, released == 3 && ok_left && ok_ready);
}

static void tc_2_2(void)
{
    char msg[512];
    struct job_queue q;
    long delays[] = { 120, 300, 500 };
    long fired_at[3] = { -1, -1, -1 };

    jq_init(&q);
    freeze_clock(&q);
    for (int i = 0; i < 3; i++)
        jq_schedule(&q, i, delays[i]);

    int n = 0;
    for (long t = 50; t <= 600; t += 50) {
        jq_advance(&q, 50);
        while (q.ready_head != NULL) {
            struct job *j = q.ready_head;
            q.ready_head = j->next;
            if (q.ready_head == NULL)
                q.ready_tail = NULL;
            fired_at[j->id] = t;
            free(j);
            n++;
        }
    }
    jq_destroy(&q);

    int ok = n == 3;
    for (int i = 0; i < 3; i++)
        ok &= fired_at[i] >= delays[i] && fired_at[i] < delays[i] + 50;

    snprintf(msg, sizeof msg, "120ms job fired at %ld, 300ms at %ld, 500ms at %ld",
             fired_at[0], fired_at[1], fired_at[2]);
    report("TC-2.2", "Time & Expiration",
           "Schedule 120ms, 300ms, 500ms; advance in 50ms ticks.",
           "120ms job fired at 150, 300ms at 300, 500ms at 500 (first tick at or after each delay, never before)",
           msg, ok);
}

static void tc_2_3(void)
{
    char msg[512];
    struct job_queue q;
    jq_init(&q);
    freeze_clock(&q);
    int r1 = jq_advance(&q, 100);
    int r2 = jq_advance(&q, 0);
    int r3 = jq_advance(&q, -5);
    int ok = r1 == 0 && r2 == 0 && r3 == -1 && q.delta_head == NULL && q.ready_head == NULL;
    jq_destroy(&q);

    snprintf(msg, sizeof msg, "advance(100) released %d, advance(0) released %d, advance(-5) returned %d; "
             "queues empty: %s",
             r1, r2, r3, ok ? "yes" : "no");
    report("TC-2.3", "Time & Expiration",
           "Advance time when the delta queue is empty.",
           "advance(100) released 0, advance(0) released 0, advance(-5) returned -1; queues empty: yes",
           msg, ok);
}

/* ---------- TC-3.x: worker synchronization ---------- */

static void tc_3_1(void)
{
    char msg[512];
    const int N = 1000;
    reset_counters();
    struct system s;
    system_start(&s, 8);
    for (int i = 0; i < N; i++)
        jq_schedule(&s.q, i, (i * 37) % 400);
    sleep_ms(600);
    system_stop(&s);

    int once = 0;
    for (int i = 0; i < N; i++)
        once += run_count[i] == 1;

    snprintf(msg, sizeof msg, "jobs that ran exactly once = %d/%d; ran early = %d",
             once, N, atomic_load(&early_runs));
    report("TC-3.1", "Worker Sync",
           "8 workers, 1000 jobs with mixed delays; per-job atomic run counter and due time.",
           "jobs that ran exactly once = 1000/1000; ran early = 0 (freed once: checked by ASan)",
           msg, once == N && early_runs == 0);
}

static void tc_3_2(void)
{
    char msg[512];
    reset_counters();
    struct system s;
    system_start(&s, 8);
    for (int i = 0; i < 10; i++)
        jq_schedule(&s.q, i, 5000);             /* nothing matures during the test */

    sleep_ms(50);
    double c0 = cpu_seconds();
    sleep_ms(500);
    double cpu = cpu_seconds() - c0;

    int ran = 0;
    for (int i = 0; i < 10; i++)
        ran += run_count[i];
    system_stop(&s);

    snprintf(msg, sizeof msg, "CPU used while waiting = %.1f ms; jobs run = %d", cpu * 1000, ran);
    report("TC-3.2", "Worker Sync",
           "Start 8 workers; no job matures for 500ms.",
           "CPU used while waiting < 50 ms (busy-spinning would use ~1000 ms per core); jobs run = 0",
           msg, cpu < 0.05 && ran == 0);
}

static void tc_3_3(void)
{
    char msg[512];
    reset_counters();
    atomic_store(&work_ms, 30);                 /* jobs take 30 ms: some are mid-execution */
    struct system s;
    system_start(&s, 4);

    for (int i = 0; i < 20; i++)
        jq_schedule(&s.q, i, 0);                /* ready now: more than 4 workers can take */
    for (int i = 20; i < 40; i++)
        jq_schedule(&s.q, i, 5000);             /* still pending at shutdown */
    sleep_ms(40);

    struct timespec t0, t1;
    clock_gettime(CLOCK_MONOTONIC, &t0);
    system_stop(&s);                            /* shutdown + joins + destroy */
    clock_gettime(CLOCK_MONOTONIC, &t1);

    int ready_ran = 0, pending_ran = 0, dup = 0;
    for (int i = 0; i < 20; i++) {
        ready_ran += run_count[i] == 1;
        dup += run_count[i] > 1;
    }
    for (int i = 20; i < 40; i++)
        pending_ran += run_count[i];

    long took = ms_between(t0, t1);
    snprintf(msg, sizeof msg, "shutdown returned in %ld ms; ready jobs run = %d/20; pending jobs run = %d",
             took, ready_ran, pending_ran);
    report("TC-3.3", "Shutdown",
           "Shut down while jobs are mid-execution (30ms each), 20 ready, 20 pending in the delta queue.",
           "shutdown returns (no deadlock, all threads joined); ready jobs run = 20/20; pending jobs run = 0 "
           "(freed; no leak: checked by ASan)",
           msg, ready_ran == 20 && pending_ran == 0 && dup == 0 && took < 2000);
}

struct test { const char *id; void (*fn)(void); };

static const struct test tests[] = {
    { "TC-1.1", tc_1_1 }, { "TC-1.2", tc_1_2 }, { "TC-1.3", tc_1_3 },
    { "TC-2.1", tc_2_1 }, { "TC-2.2", tc_2_2 }, { "TC-2.3", tc_2_3 },
    { "TC-3.1", tc_3_1 }, { "TC-3.2", tc_3_2 }, { "TC-3.3", tc_3_3 },
};

/* Usage: ./test_deltaq            run all tests
 *        ./test_deltaq TC-2.1     run one test */
int main(int argc, char **argv)
{
    setvbuf(stdout, NULL, _IONBF, 0);

    int ran = 0;
    for (size_t i = 0; i < sizeof tests / sizeof tests[0]; i++) {
        if (argc > 1 && strcmp(argv[1], tests[i].id) != 0)
            continue;
        tests[i].fn();
        ran++;
    }
    if (ran == 0) {
        printf("unknown test: %s\n", argv[1]);
        return 2;
    }

    printf("==================================================================\n");
    printf("SUMMARY: %d/%d passed  ->  %s\n", ran - failures, ran,
           failures ? "SOME TESTS FAILED" : "ALL TESTS PASSED");
    return failures ? 1 : 0;
}