#ifndef DIO_CONSUMER_H
#define DIO_CONSUMER_H

#include "profile.h"

struct ring_buffer;
struct dio_filepaths;
struct dio_writer;
struct dio_stats;
struct dio_workers;

struct dio_consumer {
    struct ring_buffer *ring;
    struct dio_workers *workers;
    struct dio_profile profile;
    unsigned profile_rate;
    uint32_t sample_state;
    uint64_t events;
    uint64_t bytes;
    uint64_t sampled_callbacks;
    uint64_t poll_records;
    uint64_t drain_records;
};

int dio_consumer_open(struct dio_consumer *consumer, int events_fd, struct dio_filepaths *paths,
                      struct dio_writer *writer, struct dio_stats *stats,
                      unsigned nr_workers, unsigned queue_capacity);
int dio_consumer_open_profile(struct dio_consumer *consumer, int events_fd, struct dio_filepaths *paths,
                      struct dio_writer *writer, struct dio_stats *stats,
                      unsigned nr_workers, unsigned queue_capacity, unsigned profile_rate);
int dio_consumer_poll(struct dio_consumer *consumer, int timeout_ms);
int dio_consumer_drain(struct dio_consumer *consumer);
int dio_consumer_finish(struct dio_consumer *consumer);
void dio_consumer_print_profile(const struct dio_consumer *consumer, uint64_t cpu_ns);
void dio_consumer_close(struct dio_consumer *consumer);

#endif
