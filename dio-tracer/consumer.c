#include "consumer.h"
#include "workers.h"

#include <bpf/libbpf.h>
#include <errno.h>
#include <inttypes.h>
#include <stdio.h>

static int receive_record(void *context, void *data, size_t size) {
    struct dio_consumer *consumer = context;
    // o ring só empresta estes bytes durante o callback
    if (!consumer->profile_rate) {
        return dio_workers_submit(consumer->workers, data, size);
    }
    consumer->events++;
    consumer->bytes += size;
    bool sampled = dio_profile_select(&consumer->sample_state, consumer->profile_rate);
    uint64_t start = sampled ? dio_profile_now() : 0;
    int result = dio_workers_submit_profile(consumer->workers, data, size, sampled);
    if (sampled) {
        dio_profile_add(&consumer->profile, DIO_P_CALLBACK, dio_profile_now() - start);
        consumer->sampled_callbacks++;
    }
    return result;
}

int dio_consumer_open(struct dio_consumer *consumer, int events_fd, struct dio_filepaths *paths,
                      struct dio_writer *writer, struct dio_stats *stats,
                      unsigned nr_workers, unsigned queue_capacity) {
    return dio_consumer_open_profile(consumer, events_fd, paths, writer, stats, nr_workers,
                                     queue_capacity, 0);
}

int dio_consumer_open_profile(struct dio_consumer *consumer, int events_fd, struct dio_filepaths *paths,
                      struct dio_writer *writer, struct dio_stats *stats,
                      unsigned nr_workers, unsigned queue_capacity, unsigned profile_rate) {
    *consumer = (struct dio_consumer){.profile_rate = profile_rate, .sample_state = 731};
    int result = dio_workers_open_profile(&consumer->workers, paths, writer, stats, nr_workers,
                                          queue_capacity, profile_rate, &consumer->profile);
    if (result != 0) {
        return result;
    }

    consumer->ring = ring_buffer__new(events_fd, receive_record, consumer, NULL);
    if (consumer->ring == NULL) {
        int error = errno == 0 ? EIO : errno;
        dio_consumer_close(consumer);
        errno = error;
        return -error;
    }
    return 0;
}

int dio_consumer_poll(struct dio_consumer *consumer, int timeout_ms) {
    int result = dio_workers_error(consumer->workers);
    if (result != 0) {
        return result;
    }
    uint64_t start = consumer->profile_rate ? dio_profile_now() : 0;
    uint64_t before = consumer->events;
    result = ring_buffer__poll(consumer->ring, timeout_ms);
    if (consumer->profile_rate) {
        dio_profile_add(&consumer->profile, DIO_P_POLL, dio_profile_now() - start);
        consumer->poll_records += consumer->events - before;
    }
    int worker_error = dio_workers_error(consumer->workers);
    return worker_error != 0 ? worker_error : result;
}

int dio_consumer_drain(struct dio_consumer *consumer) {
    int result = dio_workers_error(consumer->workers);
    if (result != 0) {
        return result;
    }
    uint64_t start = consumer->profile_rate ? dio_profile_now() : 0;
    uint64_t before = consumer->events;
    result = ring_buffer__consume(consumer->ring);
    if (consumer->profile_rate) {
        dio_profile_add(&consumer->profile, DIO_P_DRAIN, dio_profile_now() - start);
        consumer->drain_records += consumer->events - before;
    }
    int worker_error = dio_workers_error(consumer->workers);
    return worker_error != 0 ? worker_error : result;
}

int dio_consumer_finish(struct dio_consumer *consumer) {
    return dio_workers_finish(consumer->workers);
}

void dio_consumer_print_profile(const struct dio_consumer *consumer, uint64_t cpu_ns) {
    dio_profile_print(&consumer->profile, "consumer", 0, consumer->events, cpu_ns);
    fprintf(stderr, "DIO profile: sample_rate=%u bytes=%" PRIu64 " polls=%" PRIu64
            " poll_records=%" PRIu64 " drain_calls=%" PRIu64 " drain_records=%" PRIu64
            " sampled_callbacks=%" PRIu64 "\n", consumer->profile_rate, consumer->bytes,
            consumer->profile.phase[DIO_P_POLL].observations, consumer->poll_records,
            consumer->profile.phase[DIO_P_DRAIN].observations, consumer->drain_records,
            consumer->sampled_callbacks);
}

void dio_consumer_close(struct dio_consumer *consumer) {
    dio_workers_close(consumer->workers);
    consumer->workers = NULL;
    ring_buffer__free(consumer->ring);
    consumer->ring = NULL;
}
