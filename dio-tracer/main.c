#define _POSIX_C_SOURCE 200809L
#include "config.h"
#include "consumer.h"
#include "filepaths.h"
#include "loader.h"
#include "stats.h"
#include "writer.h"
#include "dio.skel.h"

#include <bpf/libbpf.h>
#include <errno.h>
#include <signal.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

static volatile sig_atomic_t stopping;

void stop(int signal_number) {
    (void)signal_number;
    stopping = 1;
}

int libbpf_log(enum libbpf_print_level level, const char *format, va_list args) {
    if (level == LIBBPF_DEBUG) {
        return 0;
    }
    return vfprintf(stderr, format, args);
}

uint64_t monotonic_ns(void) {
    struct timespec now;
    if (clock_gettime(CLOCK_MONOTONIC, &now) != 0) {
        return 0;
    }
    return (uint64_t)now.tv_sec * 1000000000ULL + now.tv_nsec;
}

int main(int argc, char **argv) {
    struct config cfg;
    int result = config_read(&cfg, argc, argv);
    if (result != 0) {
        return result < 0 ? 2 : 0;
    }

    struct sigaction action = {0};
    action.sa_handler = stop;
    sigemptyset(&action.sa_mask);
    if (sigaction(SIGINT, &action, NULL) != 0 || sigaction(SIGTERM, &action, NULL) != 0) {
        perror("sigaction");
        return 1;
    }
    signal(SIGPIPE, SIG_IGN);

    libbpf_set_print(libbpf_log);

    struct dio_bpf *skel = NULL;
    struct dio_consumer consumer = {0};
    struct dio_filepaths paths = {0};
    struct dio_stats stats = {.enabled = cfg.show_stats};
    struct dio_writer writer = {0};
    bool writer_open = false;
    bool attached = false;
    bool capturing = false;
    bool drained = true;
    uint64_t consumer_cpu_start = 0;
    int cpus = 0;
    int rc = 1;

    skel = dio_loader_open(&cfg);
    if (skel == NULL) {
        goto cleanup;
    }

    cpus = libbpf_num_possible_cpus();
    if (cpus <= 0) {
        fprintf(stderr, "Falha ao ler o numero de CPUs\n");
        goto cleanup;
    }

    if (dio_filepaths_open(&paths, bpf_map__fd(skel->maps.path_slots), cpus) != 0) {
        perror("preparar paths");
        goto cleanup;
    }

    if (dio_loader_attach(skel) != 0) {
        goto cleanup;
    }
    attached = true;
    result = dio_loader_track(skel, &cfg);
    if (result < 0) {
        fprintf(stderr, "Preparar alvos: %s\n", strerror(-result));
        goto cleanup;
    }

    const char *output = cfg.output[0] == '\0' ? NULL : cfg.output;
    if (dio_writer_open(&writer, output, cfg.session_name) != 0) {
        perror("abrir output");
        goto cleanup;
    }
    writer_open = true;

    if (dio_consumer_open_profile(&consumer, bpf_map__fd(skel->maps.events), &paths, &writer, &stats,
                          cfg.workers, cfg.queue_size, cfg.profile ? cfg.profile_rate : 0) != 0) {
        perror("ring buffer");
        goto cleanup;
    }

    uint64_t start = monotonic_ns();
    if (start == 0) {
        perror("relogio");
        goto cleanup;
    }
    if (cfg.profile) {
        consumer_cpu_start = dio_profile_cpu();
    }
    if (__atomic_load_n(&skel->bss->lifecycle_error, __ATOMIC_ACQUIRE) ||
        !__atomic_load_n(&skel->bss->live_targets, __ATOMIC_ACQUIRE)) {
        fprintf(stderr, "Tracking indisponivel antes do inicio da captura\n");
        goto cleanup;
    }
    dio_loader_accept(skel, true);
    capturing = true;
    fprintf(stderr, "DIO ready: %u PIDs, %u TIDs\n", cfg.nr_pids, cfg.nr_tids);

    rc = 0;
    uint32_t target_sample_state = 821;
    while (!stopping) {
        bool sampled = cfg.profile && dio_profile_select(&target_sample_state, cfg.profile_rate);
        uint64_t before_check = sampled ? dio_profile_now() : 0;
        bool alive = __atomic_load_n(&skel->bss->live_targets, __ATOMIC_ACQUIRE) != 0;
        unsigned track_error = __atomic_load_n(&skel->bss->lifecycle_error, __ATOMIC_ACQUIRE);
        if (sampled) {
            dio_profile_add(&consumer.profile, DIO_P_TARGET_CHECK, dio_profile_now() - before_check);
        }
        if (track_error || !alive) {
            break;
        }
        result = dio_consumer_poll(&consumer, 100);
        if (result < 0 && result != -EINTR) {
            fprintf(stderr, "ring poll: %s\n", strerror(-result));
            drained = false;
            rc = 1;
            break;
        }

        if (cfg.duration > 0) {
            uint64_t now = monotonic_ns();
            if (now == 0) {
                perror("relogio");
                rc = 1;
                break;
            }
            if (now - start >= (uint64_t)cfg.duration * 1000000000ULL) {
                break;
            }
        }
    }

cleanup:
    // desliga e le o que ja estava no ring
    if (attached) {
        dio_loader_detach(skel);
        unsigned track_error = __atomic_load_n(&skel->bss->lifecycle_error, __ATOMIC_ACQUIRE);
        if (track_error) {
            fprintf(stderr, "Tracking de alvos incompleto: %s\n", strerror((int)track_error));
            rc = 1;
        }
    }

    if (consumer.ring != NULL) {
        if (dio_consumer_drain(&consumer) < 0) {
            drained = false;
            rc = 1;
        }
    }

    // os workers acabam antes de fechar o JSON e somar os contadores
    if (dio_consumer_finish(&consumer) < 0) {
        drained = false;
        rc = 1;
    }

    uint64_t close_start = cfg.profile && capturing ? dio_profile_now() : 0;
    if (writer_open && dio_writer_close(&writer) != 0) {
        perror("fechar output");
        rc = 1;
    }

    if (cfg.profile && capturing) {
        dio_profile_add(&consumer.profile, DIO_P_OUTPUT_CLOSE, dio_profile_now() - close_start);
        dio_consumer_print_profile(&consumer, dio_profile_cpu() - consumer_cpu_start);
    }

    if (cfg.show_stats && capturing && dio_stats_print(skel, &stats, cpus, drained, writer.output_failed) != 0) {
        rc = 1;
    }

    dio_consumer_close(&consumer);
    dio_filepaths_close(&paths);
    dio_loader_destroy(skel);
    return rc;
}
