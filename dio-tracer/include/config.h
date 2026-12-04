#ifndef DIO_CONFIG_H
#define DIO_CONFIG_H

#include <stdbool.h>
#include <stdint.h>

#define MAX_TARGETS 256
#define MAX_WORKERS 64
#define MAX_QUEUE_SIZE 65536
#define MAX_PROFILE_RATE 65536

struct config {
    uint32_t pids[MAX_TARGETS];
    uint32_t tids[MAX_TARGETS];
    unsigned nr_pids;
    unsigned nr_tids;
    bool open;
    bool creat;
    bool openat;
    bool read;
    bool write;
    bool close;
    bool pread64;
    bool pwrite64;
    bool readv;
    bool writev;
    bool fsync;
    bool fdatasync;
    bool lseek;
    bool show_stats;
    bool profile;
    unsigned profile_rate;
    bool discard_errors;
    bool discard_directories;
    unsigned duration;
    unsigned workers;
    unsigned queue_size;
    char output[4096];
    char session_name[128];
};

// 0: pronto; 1: ajuda apresentada; -1: configuração inválida.
int config_read(struct config *cfg, int argc, char **argv);

#endif
