#define _POSIX_C_SOURCE 200809L
#include "config.h"
#include "loader.h"
#include "dio.skel.h"

#include <bpf/bpf.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

// Antes de sched_process_exit, do_exit já marcou a task como PF_EXITING.
// State sozinho pode continuar a ser 'R' durante esse intervalo.
#define TASK_PF_EXITING 0x4UL

static int read_task_stat(int dir, const char *path) {
    int fd = openat(dir, path, O_RDONLY | O_CLOEXEC);
    if (fd < 0)
        return errno == ENOENT || errno == ESRCH ? 0 : -errno;

    char buf[4096];
    ssize_t n = read(fd, buf, sizeof(buf) - 1);
    int err = errno;
    close(fd);
    if (n < 0)
        return err == ENOENT || err == ESRCH ? 0 : -err;
    buf[n] = '\0';
    // comm pode conter espaços, parênteses e quebras de linha.
    char *end = strrchr(buf, ')');
    char state;
    unsigned long flags;
    if (!end || sscanf(end + 1, " %c %*d %*d %*d %*d %*d %lu", &state, &flags) != 2)
        return -EPROTO;
    return !(flags & TASK_PF_EXITING) && state != 'Z' && state != 'X';
}

static int target_live(int root, uint32_t id, bool tid) {
    if (tid)
        return read_task_stat(root, "stat");

    // Em /proc/TID, um TID secundário também existe; --pid exige o TGID.
    int status_fd = openat(root, "status", O_RDONLY | O_CLOEXEC);
    if (status_fd < 0)
        return errno == ENOENT || errno == ESRCH ? 0 : -errno;
    FILE *status = fdopen(status_fd, "r");
    if (!status) {
        int err = errno;
        close(status_fd);
        return -err;
    }
    char line[256];
    unsigned tgid = 0;
    while (fgets(line, sizeof(line), status)) {
        if (sscanf(line, "Tgid: %u", &tgid) == 1)
            break;
    }
    int err = ferror(status) ? errno : 0;
    fclose(status);
    if (err)
        return err == ENOENT || err == ESRCH ? 0 : -err;
    if (tgid != id)
        return 0;

    int live = read_task_stat(root, "stat");
    if (live != 0)
        return live;

    // O líder pode estar a sair enquanto outra thread ainda corre.
    int fd = openat(root, "task", O_DIRECTORY | O_RDONLY | O_CLOEXEC);
    if (fd < 0)
        return errno == ENOENT || errno == ESRCH ? 0 : -errno;
    DIR *tasks = fdopendir(fd);
    if (!tasks) {
        err = errno;
        close(fd);
        return -err;
    }
    for (;;) {
        errno = 0;
        struct dirent *entry = readdir(tasks);
        if (!entry) {
            live = (errno == ENOENT || errno == ESRCH) ? 0 : -errno;
            break;
        }
        if (entry->d_name[0] == '.')
            continue;
        char path[sizeof(entry->d_name) + sizeof("/stat")];
        snprintf(path, sizeof(path), "%s/stat", entry->d_name);
        live = read_task_stat(fd, path);
        if (live != 0)
            break;
    }
    closedir(tasks);
    return live;
}

// Com os hooks já ligados, registar apenas alvos existentes e armar o seguimento.
// O fd de /proc/ID continua a referir a identidade original se o número for reutilizado.
int dio_loader_track(struct dio_bpf *skel, const struct config *cfg) {
    const bool tids = cfg->nr_tids > 0;
    const uint32_t *ids = tids ? cfg->tids : cfg->pids;
    unsigned count = tids ? cfg->nr_tids : cfg->nr_pids;
    int map = bpf_map__fd(tids ? skel->maps.trace_tids : skel->maps.trace_pids);
    struct { uint32_t id; int fd; } roots[MAX_TARGETS];
    unsigned nroots = 0;
    int result = 0;

    for (unsigned i = 0; i < count; i++) {
        char path[40];
        snprintf(path, sizeof(path), "/proc/%u", ids[i]);
        int fd = open(path, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
        if (fd < 0) {
            if (errno == ENOENT || errno == ESRCH)
                continue;
            result = -errno;
            goto out;
        }
        int live = target_live(fd, ids[i], tids);
        if (live <= 0) {
            close(fd);
            if (live < 0) {
                result = live;
                goto out;
            }
            continue;
        }
        unsigned char yes = 1;
        if (bpf_map_update_elem(map, &ids[i], &yes, BPF_NOEXIST) < 0) {
            int err = errno;
            close(fd);
            if (err == EEXIST)
                continue;
            result = -err;
            goto out;
        }
        roots[nroots].id = ids[i];
        roots[nroots++].fd = fd;
    }
    if (!nroots) {
        fprintf(stderr, "Nenhum PID/TID indicado esta ativo\n");
        result = -ESRCH;
        goto out;
    }

    skel->bss->live_targets = nroots;
    __atomic_store_n(&skel->bss->tracking, 1, __ATOMIC_SEQ_CST);
    // Um alvo verificado como vivo depois deste ponto terá o exit observado.
    // Se o alvo já saiu, o número pode ter sido reutilizado enquanto armávamos
    // os hooks. Recusar este arranque ambíguo antes de anunciar DIO ready.
    for (unsigned i = 0; i < nroots; i++) {
        int live = target_live(roots[i].fd, roots[i].id, tids);
        if (live < 0) {
            result = live;
            goto out;
        }
        if (!live) {
            fprintf(stderr, "Alvo %u terminou durante a preparacao do tracking\n", roots[i].id);
            result = -EAGAIN;
            goto out;
        }
    }
    result = -(int)__atomic_load_n(&skel->bss->lifecycle_error, __ATOMIC_ACQUIRE);
out:
    for (unsigned i = 0; i < nroots; i++)
        close(roots[i].fd);
    return result;
}
