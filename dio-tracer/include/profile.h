#ifndef DIO_PROFILE_H
#define DIO_PROFILE_H

#include <stdbool.h>
#include <stdint.h>

enum dio_phase {
    DIO_P_COPY,
    DIO_P_QUEUE_LOCK,
    DIO_P_FULL_WAIT,
    DIO_P_EMPTY_WAIT,
    DIO_P_RESIDENCE,
    DIO_P_PATH_RESIDENCE,
    DIO_P_DEQUEUE,
    DIO_P_DECODE,
    DIO_P_PATH,
    DIO_P_FREE,
    DIO_P_CALLBACK,
    DIO_P_MANAGE,
    DIO_P_JSON_BUILD,
    DIO_P_JSON_SERIALIZE,
    DIO_P_OUTPUT_LOCK,
    DIO_P_OUTPUT_WRITE,
    DIO_P_JSON_FREE,
    DIO_P_TARGET_CHECK,
    DIO_P_POLL,
    DIO_P_DRAIN,
    DIO_P_OUTPUT_CLOSE,
    DIO_PHASE_COUNT
};

struct dio_timing {
    uint64_t observations;
    uint64_t total_ns;
    uint64_t max_ns;
};

// Cada thread atualiza os seus próprios tempos.
struct dio_profile {
    uint64_t full_episodes;
    uint64_t empty_episodes;
    struct dio_timing phase[DIO_PHASE_COUNT];
};

uint64_t dio_profile_now(void);
uint64_t dio_profile_cpu(void);
bool dio_profile_select(uint32_t *state, unsigned rate);
void dio_profile_add(struct dio_profile *p, enum dio_phase phase, uint64_t elapsed);
void dio_profile_print(const struct dio_profile *p, const char *role,
                       unsigned index, uint64_t events, uint64_t cpu_ns);

#endif
