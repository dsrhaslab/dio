#ifndef DIO_WORKERS_H
#define DIO_WORKERS_H

#include <stddef.h>
#include <stdbool.h>

struct dio_filepaths;
struct dio_profile;
struct dio_writer;
struct dio_stats;
struct dio_workers;

int dio_workers_open(struct dio_workers **workers, const struct dio_filepaths *paths,
                     struct dio_writer *writer, struct dio_stats *stats,
                     unsigned nr_workers, unsigned queue_capacity);
int dio_workers_open_profile(struct dio_workers **workers, const struct dio_filepaths *paths,
                             struct dio_writer *writer, struct dio_stats *stats,
                             unsigned nr_workers, unsigned queue_capacity, unsigned profile_rate,
                             struct dio_profile *producer_profile);
// copia os bytes; com zero workers usa o mesmo processamento de forma síncrona
int dio_workers_submit(struct dio_workers *workers, const void *data, size_t size);
int dio_workers_submit_profile(struct dio_workers *workers, const void *data, size_t size, bool sampled);
int dio_workers_error(struct dio_workers *workers);
// o produtor chama finish depois de deixar de submeter; junta os stats uma única vez
int dio_workers_finish(struct dio_workers *workers);
void dio_workers_close(struct dio_workers *workers);

#endif
