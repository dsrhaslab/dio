#define _POSIX_C_SOURCE 200809L
#include "profile.h"

#include <inttypes.h>
#include <stdio.h>
#include <time.h>

static uint64_t clock_ns(clockid_t clock) {
    struct timespec ts;
    if (clock_gettime(clock, &ts) != 0) {
        return 0;
    }
    return (uint64_t)ts.tv_sec * 1000000000ULL + ts.tv_nsec;
}

uint64_t dio_profile_now(void) {
    return clock_ns(CLOCK_MONOTONIC);
}

uint64_t dio_profile_cpu(void) {
    return clock_ns(CLOCK_THREAD_CPUTIME_ID);
}

bool dio_profile_select(uint32_t *state, unsigned rate) {
    if (rate <= 1) {
        return rate == 1;
    }
    // xorshift32 evita amostrar sempre a mesma posição numa sequência de syscalls.
    uint32_t x = *state ? *state : 1;
    x ^= x << 13;
    x ^= x >> 17;
    x ^= x << 5;
    *state = x;
    return x <= UINT32_MAX / rate;
}

void dio_profile_add(struct dio_profile *p, enum dio_phase phase, uint64_t elapsed) {
    struct dio_timing *t = &p->phase[phase];
    t->observations++;
    t->total_ns += elapsed;
    if (elapsed > t->max_ns) {
        t->max_ns = elapsed;
    }
}

void dio_profile_print(const struct dio_profile *p, const char *role,
                       unsigned index, uint64_t events, uint64_t cpu_ns) {
    static const char *const names[DIO_PHASE_COUNT] = {
        [DIO_P_COPY] = "copy",
        [DIO_P_QUEUE_LOCK] = "queue_lock",
        [DIO_P_FULL_WAIT] = "full_wait",
        [DIO_P_EMPTY_WAIT] = "empty_wait",
        [DIO_P_RESIDENCE] = "residence",
        [DIO_P_PATH_RESIDENCE] = "path_residence",
        [DIO_P_DEQUEUE] = "dequeue",
        [DIO_P_DECODE] = "decode",
        [DIO_P_PATH] = "path",
        [DIO_P_FREE] = "free",
        [DIO_P_CALLBACK] = "callback",
        [DIO_P_MANAGE] = "manage",
        [DIO_P_JSON_BUILD] = "json_build",
        [DIO_P_JSON_SERIALIZE] = "json_serialize",
        [DIO_P_OUTPUT_LOCK] = "output_lock",
        [DIO_P_OUTPUT_WRITE] = "output_write",
        [DIO_P_JSON_FREE] = "json_free",
        [DIO_P_TARGET_CHECK] = "target_check",
        [DIO_P_POLL] = "poll",
        [DIO_P_DRAIN] = "drain",
        [DIO_P_OUTPUT_CLOSE] = "output_close",
    };
    fprintf(stderr, "DIO profile: role=%s index=%u events=%" PRIu64 " cpu_ns=%" PRIu64 "\n",
            role, index, events, cpu_ns);
    for (unsigned i = 0; i < DIO_PHASE_COUNT; i++) {
        const struct dio_timing *t = &p->phase[i];
        bool wait = i == DIO_P_FULL_WAIT || i == DIO_P_EMPTY_WAIT;
        uint64_t episodes = i == DIO_P_FULL_WAIT ? p->full_episodes : p->empty_episodes;
        if (t->observations || (wait && episodes)) {
            fprintf(stderr, "DIO profile: role=%s index=%u phase=%s observations=%" PRIu64
                    " total_ns=%" PRIu64 " max_ns=%" PRIu64, role, index,
                    names[i], t->observations, t->total_ns, t->max_ns);
            if (t->observations) {
                fprintf(stderr, " mean_ns=%" PRIu64, t->total_ns / t->observations);
            }
            if (wait) {
                fprintf(stderr, " episodes=%" PRIu64, episodes);
            }
            fputc('\n', stderr);
        }
    }
}
