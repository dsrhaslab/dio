#define _POSIX_C_SOURCE 200809L
#include "workers.h"
#include "decoder.h"
#include "filepaths.h"
#include "profile.h"
#include "stats.h"
#include "writer.h"

#include <errno.h>
#include <inttypes.h>
#include <pthread.h>
#include <signal.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

struct dio_sample {
    size_t size;
    unsigned char data[];
};

struct dio_worker {
    struct dio_workers *owner;
    pthread_t thread;
    bool started;
    struct dio_profile profile;
    uint32_t sampling_state;
    uint32_t empty_sampling_state;
    uint64_t processed;
    uint64_t cpu_ns;
    struct dio_filepaths paths;
    struct dio_stats stats;
};

struct dio_workers {
    struct dio_writer *writer;
    struct dio_stats *stats;
    struct dio_worker *workers;
    unsigned nr_workers;
    unsigned nr_contexts;
    struct dio_sample **queue;
    struct dio_profile *producer_profile;
    unsigned profile_rate;
    uint32_t full_sampling_state;
    // Só existem na fila instrumentada. Zero identifica um registo fora da amostra.
    uint64_t *enqueued_ns;
    unsigned capacity;
    unsigned head;
    unsigned count;
    unsigned high_water;
    pthread_mutex_t mutex;
    pthread_cond_t not_empty;
    pthread_cond_t not_full;
    bool closed;
    bool finished;
    int error;
    uint64_t received;
    uint64_t enqueued;
    uint64_t processed;
    uint64_t rejected;
};

// Só as operações escolhidas para amostragem leem o relógio no percurso normal.
static uint64_t measured_start(const struct dio_profile *profile) {
    return profile != NULL ? dio_profile_now() : 0;
}

static void measured_end(struct dio_profile *profile, enum dio_phase phase, uint64_t start) {
    if (start != 0) {
        dio_profile_add(profile, phase, dio_profile_now() - start);
    }
}

static void queue_lock(struct dio_workers *workers, struct dio_profile *profile) {
    uint64_t start = measured_start(profile);
    pthread_mutex_lock(&workers->mutex);
    measured_end(profile, DIO_P_QUEUE_LOCK, start);
}

static int process_record(struct dio_worker *worker, const void *data, size_t size,
                          struct dio_profile *profile, uint64_t residence) {
    union dio_record record;
    uint32_t id;
    uint64_t start = measured_start(profile);
    int result = dio_decode(data, size, &record, &id);
    measured_end(profile, DIO_P_DECODE, start);
    dio_stats_receive(&worker->stats, id);

    if (result == 0) {
        if (id == DIO_PATH) {
            struct dio_resolved_path path;
            if (residence != 0) {
                dio_profile_add(profile, DIO_P_PATH_RESIDENCE, residence);
            }
            start = measured_start(profile);
            result = dio_filepaths_resolve(&worker->paths, &record.path, &path);
            measured_end(profile, DIO_P_PATH, start);
            if (result == 0) {
                result = dio_writer_write_profile(worker->owner->writer, &record, &path, profile);
            }
        }
        else {
            result = dio_writer_write_profile(worker->owner->writer, &record, NULL, profile);
        }
    }

    dio_stats_finish(&worker->stats, id, result);
    // um slot reutilizado só invalida este EventPath
    return result == DIO_PATH_STALE ? 0 : result;
}

// chamado com o mutex da fila adquirido
static void fail_workers(struct dio_workers *workers, int result) {
    if (workers->error == 0) {
        workers->error = result;
    }
    workers->closed = true;
    pthread_cond_broadcast(&workers->not_empty);
    pthread_cond_broadcast(&workers->not_full);
}

static void *work(void *context) {
    struct dio_worker *worker = context;
    struct dio_workers *workers = worker->owner;
    unsigned rate = workers->profile_rate;
    uint64_t cpu_start = rate ? dio_profile_cpu() : 0;

    for (;;) {
        // A escolha para medir este lock é feita antes de conhecermos o registo.
        struct dio_profile *lock_profile = NULL;
        if (rate && dio_profile_select(&worker->sampling_state, rate)) {
            lock_profile = &worker->profile;
        }
        queue_lock(workers, lock_profile);
        if (workers->count == 0 && !workers->closed) {
            uint64_t start = 0;
            if (rate) {
                worker->profile.empty_episodes++;
                if (dio_profile_select(&worker->empty_sampling_state, rate)) {
                    start = dio_profile_now();
                }
            }
            do {
                pthread_cond_wait(&workers->not_empty, &workers->mutex);
            } while (workers->count == 0 && !workers->closed);
            measured_end(&worker->profile, DIO_P_EMPTY_WAIT, start);
        }
        if (workers->count == 0) {
            pthread_mutex_unlock(&workers->mutex);
            if (rate) {
                worker->cpu_ns = dio_profile_cpu() - cpu_start;
            }
            return NULL;
        }

        unsigned head = workers->head;
        uint64_t stamp = rate ? workers->enqueued_ns[head] : 0;
        struct dio_profile *profile = stamp != 0 ? &worker->profile : NULL;
        uint64_t start = measured_start(profile);
        uint64_t residence = stamp != 0 ? start - stamp : 0;
        struct dio_sample *sample = workers->queue[head];
        workers->queue[head] = NULL;
        workers->head = (head + 1) % workers->capacity;
        workers->count--;
        pthread_cond_signal(&workers->not_full);
        pthread_mutex_unlock(&workers->mutex);
        measured_end(profile, DIO_P_DEQUEUE, start);
        if (profile != NULL) {
            dio_profile_add(profile, DIO_P_RESIDENCE, residence);
        }

        // o processamento e o output nunca seguram o mutex da fila
        int result = process_record(worker, sample->data, sample->size, profile, residence);
        start = measured_start(profile);
        free(sample);
        measured_end(profile, DIO_P_FREE, start);
        if (rate) {
            worker->processed++;
        }

        queue_lock(workers, profile);
        start = measured_start(profile);
        workers->processed++;
        if (result < 0) {
            fail_workers(workers, result);
        }
        pthread_mutex_unlock(&workers->mutex);
        measured_end(profile, DIO_P_MANAGE, start);
    }
}

int dio_workers_open(struct dio_workers **out, const struct dio_filepaths *paths,
                     struct dio_writer *writer, struct dio_stats *stats,
                     unsigned nr_workers, unsigned queue_capacity) {
    return dio_workers_open_profile(out, paths, writer, stats, nr_workers, queue_capacity, 0, NULL);
}

int dio_workers_open_profile(struct dio_workers **out, const struct dio_filepaths *paths,
                             struct dio_writer *writer, struct dio_stats *stats,
                             unsigned nr_workers, unsigned queue_capacity, unsigned profile_rate,
                             struct dio_profile *producer_profile) {
    *out = NULL;
    if (paths == NULL || writer == NULL || stats == NULL ||
        (nr_workers > 0 && queue_capacity == 0) || (profile_rate > 0 && producer_profile == NULL)) {
        errno = EINVAL;
        return -EINVAL;
    }

    struct dio_workers *workers = calloc(1, sizeof(*workers));
    if (workers == NULL) {
        return -ENOMEM;
    }
    int error = pthread_mutex_init(&workers->mutex, NULL);
    if (error != 0) {
        free(workers);
        errno = error;
        return -error;
    }
    error = pthread_cond_init(&workers->not_empty, NULL);
    if (error != 0) {
        pthread_mutex_destroy(&workers->mutex);
        free(workers);
        errno = error;
        return -error;
    }
    error = pthread_cond_init(&workers->not_full, NULL);
    if (error != 0) {
        pthread_cond_destroy(&workers->not_empty);
        pthread_mutex_destroy(&workers->mutex);
        free(workers);
        errno = error;
        return -error;
    }

    workers->profile_rate = profile_rate;
    workers->full_sampling_state = 0x7f4a7c15u;
    workers->producer_profile = profile_rate ? producer_profile : NULL;
    workers->writer = writer;
    workers->nr_workers = nr_workers;
    workers->nr_contexts = nr_workers == 0 ? 1 : nr_workers;
    workers->capacity = nr_workers == 0 ? 0 : queue_capacity;
    workers->workers = calloc(workers->nr_contexts, sizeof(*workers->workers));
    if (workers->workers == NULL) {
        error = ENOMEM;
        goto cleanup;
    }
    if (nr_workers > 0) {
        workers->queue = calloc(queue_capacity, sizeof(*workers->queue));
        if (profile_rate) {
            workers->enqueued_ns = calloc(queue_capacity, sizeof(*workers->enqueued_ns));
        }
        if (workers->queue == NULL || (profile_rate && workers->enqueued_ns == NULL)) {
            error = ENOMEM;
            goto cleanup;
        }
    }

    for (unsigned i = 0; i < workers->nr_contexts; i++) {
        struct dio_worker *worker = &workers->workers[i];
        worker->owner = workers;
        worker->sampling_state = 0x9e3779b9u * (i + 1);
        worker->empty_sampling_state = 0x85ebca6bu * (i + 1);
        worker->stats.enabled = stats->enabled;
        if (dio_filepaths_open(&worker->paths, paths->paths_fd, paths->possible_cpus) != 0) {
            error = errno == 0 ? ENOMEM : errno;
            goto cleanup;
        }
    }
    // as threads herdam esta máscara; SIGINT/SIGTERM ficam para a thread principal
    sigset_t stop_signals;
    sigset_t previous_signals;
    sigemptyset(&stop_signals);
    sigaddset(&stop_signals, SIGINT);
    sigaddset(&stop_signals, SIGTERM);
    error = pthread_sigmask(SIG_BLOCK, &stop_signals, &previous_signals);
    if (error != 0) {
        goto cleanup;
    }
    for (unsigned i = 0; i < nr_workers; i++) {
        struct dio_worker *worker = &workers->workers[i];
        error = pthread_create(&worker->thread, NULL, work, worker);
        if (error != 0) {
            break;
        }
        worker->started = true;
    }
    int mask_error = pthread_sigmask(SIG_SETMASK, &previous_signals, NULL);
    if (error == 0) {
        error = mask_error;
    }
    if (error != 0) {
        goto cleanup;
    }

    workers->stats = stats;
    *out = workers;
    return 0;

cleanup:
    dio_workers_close(workers);
    errno = error;
    return -error;
}

int dio_workers_submit(struct dio_workers *workers, const void *data, size_t size) {
    return dio_workers_submit_profile(workers, data, size, false);
}

int dio_workers_submit_profile(struct dio_workers *workers, const void *data, size_t size, bool sampled) {
    struct dio_profile *profile = sampled ? workers->producer_profile : NULL;
    queue_lock(workers, profile);
    uint64_t start = measured_start(profile);
    workers->received++;
    if (workers->closed) {
        workers->rejected++;
        int result = workers->error != 0 ? workers->error : -ESHUTDOWN;
        pthread_mutex_unlock(&workers->mutex);
        return result;
    }
    pthread_mutex_unlock(&workers->mutex);

    measured_end(profile, DIO_P_MANAGE, start);

    if (workers->nr_workers == 0) {
        int result = process_record(&workers->workers[0], data, size, profile, 0);
        queue_lock(workers, profile);
        start = measured_start(profile);
        workers->processed++;
        if (result < 0) {
            fail_workers(workers, result);
        }
        pthread_mutex_unlock(&workers->mutex);
        measured_end(profile, DIO_P_MANAGE, start);
        return result;
    }

    start = measured_start(profile);
    struct dio_sample *sample = NULL;
    int error = 0;
    if (size > SIZE_MAX - sizeof(*sample)) {
        error = EOVERFLOW;
    }
    else if (data == NULL && size > 0) {
        error = EINVAL;
    }
    else {
        sample = malloc(sizeof(*sample) + size);
        if (sample == NULL) {
            error = ENOMEM;
        }
    }
    if (sample == NULL) {
        pthread_mutex_lock(&workers->mutex);
        workers->rejected++;
        fail_workers(workers, -error);
        int result = workers->error;
        pthread_mutex_unlock(&workers->mutex);
        return result;
    }
    sample->size = size;
    if (size > 0) {
        memcpy(sample->data, data, size);
    }

    measured_end(profile, DIO_P_COPY, start);
    queue_lock(workers, profile);
    if (workers->count == workers->capacity && !workers->closed) {
        // Contamos cada episódio. A duração é amostrada entre os bloqueios,
        // independentemente de o registo atual estar na amostra dos eventos.
        uint64_t wait_start = 0;
        if (workers->profile_rate) {
            workers->producer_profile->full_episodes++;
            if (dio_profile_select(&workers->full_sampling_state, workers->profile_rate)) {
                wait_start = dio_profile_now();
            }
        }
        do {
            pthread_cond_wait(&workers->not_full, &workers->mutex);
        } while (workers->count == workers->capacity && !workers->closed);
        measured_end(workers->producer_profile, DIO_P_FULL_WAIT, wait_start);
    }
    if (workers->closed) {
        workers->rejected++;
        int result = workers->error != 0 ? workers->error : -ESHUTDOWN;
        pthread_mutex_unlock(&workers->mutex);
        free(sample);
        return result;
    }

    start = measured_start(profile);
    unsigned tail = (workers->head + workers->count) % workers->capacity;
    if (workers->enqueued_ns != NULL) {
        workers->enqueued_ns[tail] = start;
    }
    workers->queue[tail] = sample;
    workers->count++;
    workers->enqueued++;
    if (workers->count > workers->high_water) {
        workers->high_water = workers->count;
    }
    pthread_cond_signal(&workers->not_empty);
    pthread_mutex_unlock(&workers->mutex);
    measured_end(profile, DIO_P_MANAGE, start);
    return 0;
}

int dio_workers_error(struct dio_workers *workers) {
    if (workers == NULL) {
        return 0;
    }
    pthread_mutex_lock(&workers->mutex);
    int result = workers->error;
    pthread_mutex_unlock(&workers->mutex);
    return result;
}

static void merge_stats(struct dio_stats *total, const struct dio_stats *part) {
    total->unknown_received += part->unknown_received;
    for (unsigned i = 0; i < DIO_EVENT_MAX; i++) {
        total->events[i].received += part->events[i].received;
        total->events[i].written += part->events[i].written;
        total->events[i].stale += part->events[i].stale;
        total->events[i].rejected += part->events[i].rejected;
        total->events[i].failed += part->events[i].failed;
    }
}

int dio_workers_finish(struct dio_workers *workers) {
    if (workers == NULL) {
        return 0;
    }
    if (workers->finished) {
        return dio_workers_error(workers);
    }

    pthread_mutex_lock(&workers->mutex);
    workers->closed = true;
    pthread_cond_broadcast(&workers->not_empty);
    pthread_cond_broadcast(&workers->not_full);
    pthread_mutex_unlock(&workers->mutex);

    bool joined = true;
    for (unsigned i = 0; workers->workers != NULL && i < workers->nr_workers; i++) {
        struct dio_worker *worker = &workers->workers[i];
        if (!worker->started) {
            continue;
        }
        int error = pthread_join(worker->thread, NULL);
        if (error != 0) {
            pthread_mutex_lock(&workers->mutex);
            fail_workers(workers, -error);
            pthread_mutex_unlock(&workers->mutex);
            joined = false;
        }
        else {
            worker->started = false;
        }
    }
    if (!joined) {
        return dio_workers_error(workers);
    }

    if (workers->stats != NULL) {
        for (unsigned i = 0; i < workers->nr_contexts; i++) {
            struct dio_worker *worker = &workers->workers[i];
            merge_stats(workers->stats, &worker->stats);
            if (workers->profile_rate && i < workers->nr_workers) {
                dio_profile_print(&worker->profile, "worker", i, worker->processed, worker->cpu_ns);
            }
        }
        if (workers->stats->enabled) {
            bool balanced = workers->received == workers->processed + workers->rejected && workers->count == 0;
            if (workers->nr_workers > 0) {
                balanced = balanced && workers->enqueued == workers->processed;
            }
            fprintf(stderr, "DIO queue: mode=%s workers=%u capacity=%u received=%" PRIu64
                    " enqueued=%" PRIu64 " processed=%" PRIu64 " rejected=%" PRIu64
                    " high_water=%u accounting=%s\n",
                    workers->nr_workers == 0 ? "sync" : "workers", workers->nr_workers,
                    workers->capacity, workers->received, workers->enqueued, workers->processed,
                    workers->rejected, workers->high_water, balanced ? "ok" : "mismatch");
        }
    }
    workers->finished = true;
    return dio_workers_error(workers);
}

void dio_workers_close(struct dio_workers *workers) {
    if (workers == NULL) {
        return;
    }
    dio_workers_finish(workers);
    if (!workers->finished) {
        // nunca libertar memória que uma thread ainda pode estar a usar
        return;
    }
    for (unsigned i = 0; workers->workers != NULL && i < workers->nr_contexts; i++) {
        dio_filepaths_close(&workers->workers[i].paths);
    }
    free(workers->workers);
    free(workers->enqueued_ns);
    free(workers->queue);
    pthread_cond_destroy(&workers->not_full);
    pthread_cond_destroy(&workers->not_empty);
    pthread_mutex_destroy(&workers->mutex);
    free(workers);
}
