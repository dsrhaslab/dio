#define _GNU_SOURCE
#include "writer.h"
#include "decoder.h"
#include "filepaths.h"
#include "profile.h"

#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>
#include <yyjson.h>

uint64_t time_ns(struct timespec value) {
    // um segundo tem 1000000000 nanossegundos
    return (uint64_t)value.tv_sec * 1000000000ULL + value.tv_nsec;
}

bool format_time(uint64_t ns, char *text, size_t size) {
    time_t seconds = ns / 1000000000ULL;
    struct tm date;
    char whole_seconds[32];

    if (gmtime_r(&seconds, &date) == NULL ||
        strftime(whole_seconds, sizeof(whole_seconds), "%Y-%m-%dT%H:%M:%S", &date) == 0) {
        return false;
    }

    int length = snprintf(text, size, "%s.%09" PRIu64 "Z", whole_seconds, (uint64_t)(ns % 1000000000ULL));
    return length >= 0 && (size_t)length < size;
}

void file_tag(char *text, size_t size, uint32_t dev, uint32_t ino, uint64_t first_ns) {
    snprintf(text, size, "%" PRIu32 "|%" PRIu32 "|%" PRIu64, dev, ino, first_ns);
}

const char *file_type(unsigned mode) {
    switch (mode & S_IFMT) {
        case S_IFSOCK: return "Socket";
        case S_IFLNK: return "Symbolic link";
        case S_IFREG: return "Regular file";
        case S_IFBLK: return "Block device";
        case S_IFDIR: return "Directory";
        case S_IFCHR: return "Char device";
        case S_IFIFO: return "Pipe";
        default: return "Unknown";
    }
}

const char *seek_whence(uint32_t whence, char *text, size_t size) {
    switch (whence) {
        case SEEK_SET: return "SEEK_SET";
        case SEEK_CUR: return "SEEK_CUR";
        case SEEK_END: return "SEEK_END";
        case SEEK_DATA: return "SEEK_DATA";
        case SEEK_HOLE: return "SEEK_HOLE";
        default:
            snprintf(text, size, "%" PRIu32, whence);
            return text;
    }
}

bool open_flags(unsigned value, char *text, size_t size) {
    const struct {
        unsigned value;
        const char *name;
    } flags[] = {
        {O_TMPFILE, "O_TMPFILE"},
        {O_SYNC, "O_SYNC"},
        {O_CREAT, "O_CREAT"},
        {O_EXCL, "O_EXCL"},
        {O_NOCTTY, "O_NOCTTY"},
        {O_TRUNC, "O_TRUNC"},
        {O_APPEND, "O_APPEND"},
        {O_NONBLOCK, "O_NONBLOCK"},
        {O_DSYNC, "O_DSYNC"},
        {O_DIRECT, "O_DIRECT"},
        {O_NOFOLLOW, "O_NOFOLLOW"},
        {O_NOATIME, "O_NOATIME"},
        {O_CLOEXEC, "O_CLOEXEC"},
        {O_PATH, "O_PATH"},
        {O_DIRECTORY, "O_DIRECTORY"},
        {O_ASYNC, "O_ASYNC"}
    };

    const char *access_mode = "";
    switch (value & O_ACCMODE) {
        case O_RDONLY: access_mode = "O_RDONLY"; break;
        case O_WRONLY: access_mode = "O_WRONLY"; break;
        case O_RDWR: access_mode = "O_RDWR"; break;
    }

    int length = snprintf(text, size, "%s", access_mode);
    if (length < 0 || (size_t)length >= size) {
        return false;
    }

    size_t used = length;
    value &= ~O_ACCMODE;

    // O_SYNC e O_TMPFILE incluem outras flags, por isso ficam primeiro na lista.
    for (size_t i = 0; i < sizeof(flags) / sizeof(flags[0]); i++) {
        if ((value & flags[i].value) != flags[i].value) {
            continue;
        }

        length = snprintf(text + used, size - used, "%s%s", used > 0 ? "|" : "", flags[i].name);
        if (length < 0 || (size_t)length >= size - used) {
            return false;
        }

        used += length;
        value &= ~flags[i].value;
    }

    return true;
}

int dio_writer_open(struct dio_writer *writer, const char *filename, const char *session_name) {
    memset(writer, 0, sizeof(*writer));

    if (session_name == NULL || strlen(session_name) >= sizeof(writer->session_name)) {
        errno = EINVAL;
        return -1;
    }

    struct timespec before, realtime, after;
    if (clock_gettime(CLOCK_MONOTONIC, &before) != 0 ||
        clock_gettime(CLOCK_REALTIME, &realtime) != 0 ||
        clock_gettime(CLOCK_MONOTONIC, &after) != 0 ||
        gethostname(writer->hostname, sizeof(writer->hostname)) != 0) {
        return -1;
    }

    // esta diferença passa o tempo do BPF para o tempo de calendário do JSON
    uint64_t monotonic = time_ns(before) + (time_ns(after) - time_ns(before)) / 2;
    writer->epoch_offset_ns = time_ns(realtime) - monotonic;

    if (session_name[0] != '\0') {
        strcpy(writer->session_name, session_name);
    }
    else {
        snprintf(writer->session_name, sizeof(writer->session_name), "dio-%" PRIu64 "-%ld", time_ns(realtime), (long)getpid());
    }

    int error = pthread_mutex_init(&writer->output_mutex, NULL);
    if (error != 0) {
        errno = error;
        return -1;
    }

    writer->first = true;
    writer->output = filename == NULL ? stdout : fopen(filename, "w");
    if (writer->output == NULL || fputc('[', writer->output) == EOF || fflush(writer->output) != 0) {
        error = errno != 0 ? errno : EIO;
        if (writer->output != NULL && writer->output != stdout) {
            fclose(writer->output);
        }

        writer->output = NULL;
        pthread_mutex_destroy(&writer->output_mutex);
        errno = error;
        return -1;
    }

    return 0;
}

static int write_json(struct dio_writer *writer, const char *json, size_t size, struct dio_profile *p) {
    uint64_t before_lock = p ? dio_profile_now() : 0;
    int error = pthread_mutex_lock(&writer->output_mutex);
    uint64_t acquired = p ? dio_profile_now() : 0;
    if (error != 0) {
        if (p) {
            dio_profile_add(p, DIO_P_OUTPUT_LOCK, acquired - before_lock);
        }
        return -error;
    }

    int result = 0;
    // a vírgula fica antes do próximo objeto, para não sobrar uma no fim
    if (writer->output_failed) {
        result = -EIO;
    }
    else if ((!writer->first && fputs(",\n", writer->output) == EOF) ||
               fwrite(json, 1, size, writer->output) != size) {
        writer->output_failed = true;
        result = -EIO;
    }
    else {
        writer->first = false;
    }

    uint64_t written = p ? dio_profile_now() : 0;
    pthread_mutex_unlock(&writer->output_mutex);
    if (p) {
        dio_profile_add(p, DIO_P_OUTPUT_LOCK, acquired - before_lock);
        dio_profile_add(p, DIO_P_OUTPUT_WRITE, written - acquired);
    }
    return result;
}

static int finish_document(struct dio_writer *writer, yyjson_mut_doc *doc, int result,
                           struct dio_profile *p, uint64_t build_start) {
    if (p) {
        dio_profile_add(p, DIO_P_JSON_BUILD, dio_profile_now() - build_start);
    }

    char *json = NULL;
    if (result == 0) {
        size_t size;
        // yyjson troca bytes UTF-8 inválidos pelo carácter de substituição
        yyjson_write_flag flags = YYJSON_WRITE_ESCAPE_UNICODE | YYJSON_WRITE_ALLOW_INVALID_UNICODE;
        uint64_t start = p ? dio_profile_now() : 0;
        json = yyjson_mut_write(doc, flags, &size);
        if (p) {
            dio_profile_add(p, DIO_P_JSON_SERIALIZE, dio_profile_now() - start);
        }
        result = json ? write_json(writer, json, size, p) : -ENOMEM;
    }

    if (doc) {
        uint64_t start = p ? dio_profile_now() : 0;
        free(json);
        yyjson_mut_doc_free(doc);
        if (p) {
            dio_profile_add(p, DIO_P_JSON_FREE, dio_profile_now() - start);
        }
    }
    return result;
}

int add_context(struct dio_writer *writer, yyjson_mut_doc *doc, yyjson_mut_val *object,
                       const char *name, const char *category, const char *type, const struct dio_base *base,
                       const struct dio_file_ref *file, unsigned flags) {
    uint64_t called = base->call_ns + writer->epoch_offset_ns;
    uint64_t returned = base->return_ns + writer->epoch_offset_ns;

    // espaco para as datas, tid@hostname e os tres numeros da file_tag
    char time_called[40], time_returned[40], thread[280], tag[64];

    // os erros de syscall do Linux ficam entre -4095 e -1
    if (base->return_ns < base->call_ns || base->retval < -4095 ||
        !format_time(called, time_called, sizeof(time_called)) ||
        !format_time(returned, time_returned, sizeof(time_returned))) {
        return -EINVAL;
    }

    snprintf(thread, sizeof(thread), "%u@%s", base->tid, writer->hostname);

    if (!yyjson_mut_obj_add_strcpy(doc, object, "system_call_name", name) ||
        !yyjson_mut_obj_add_strcpy(doc, object, "time_called", time_called) ||
        !yyjson_mut_obj_add_strcpy(doc, object, "time_returned", time_returned)) {
        return -ENOMEM;
    }

    if (!yyjson_mut_obj_add_uint(doc, object, "call_timestamp", called) ||
        !yyjson_mut_obj_add_uint(doc, object, "return_timestamp", returned) ||
        !yyjson_mut_obj_add_uint(doc, object, "execution_time", base->return_ns - base->call_ns)) {
        return -ENOMEM;
    }

    if (!yyjson_mut_obj_add_strcpy(doc, object, "thread", thread) ||
        !yyjson_mut_obj_add_sint(doc, object, "return_value", base->retval < 0 ? -1 : base->retval)) {
        return -ENOMEM;
    }

    if (!yyjson_mut_obj_add_str(doc, object, "category", category) ||
        !yyjson_mut_obj_add_str(doc, object, "event_type", "storage") ||
        !yyjson_mut_obj_add_strcpy(doc, object, "type", type)) {
        return -ENOMEM;
    }

    if (!yyjson_mut_obj_add_strcpy(doc, object, "hostname", writer->hostname) ||
        !yyjson_mut_obj_add_strncpy(doc, object, "comm", base->comm, strnlen(base->comm, DIO_COMM_LEN)) ||
        !yyjson_mut_obj_add_strcpy(doc, object, "session_name", writer->session_name) ||
        !yyjson_mut_obj_add_uint(doc, object, "cpu", base->cpu)) {
        return -ENOMEM;
    }

    if (base->pid != 0 && !yyjson_mut_obj_add_uint(doc, object, "pid", base->pid)) {
        return -ENOMEM;
    }
    if (base->tid != 0 && !yyjson_mut_obj_add_uint(doc, object, "tid", base->tid)) {
        return -ENOMEM;
    }
    if (base->ppid != 0 && !yyjson_mut_obj_add_uint(doc, object, "ppid", base->ppid)) {
        return -ENOMEM;
    }

    if (base->retval < 0) {
        if (!yyjson_mut_obj_add_strcpy(doc, object, "error_message", strerror((int)-base->retval))) {
            return -ENOMEM;
        }
        return 0;
    }

    if (flags & DIO_F_IDENTITY) {
        file_tag(tag, sizeof(tag), file->dev, file->ino, file->first_ns);
        if (!yyjson_mut_obj_add_strcpy(doc, object, "file_tag", tag)) {
            return -ENOMEM;
        }
    }

    return 0;
}

static int write_path(struct dio_writer *writer, const struct dio_path_event *event,
                      const struct dio_resolved_path *path, struct dio_profile *p) {
    uint64_t start = p ? dio_profile_now() : 0;
    char tag[64];
    file_tag(tag, sizeof(tag), event->dev, event->ino, event->first_ns);

    yyjson_mut_doc *doc = yyjson_mut_doc_new(NULL);
    if (doc == NULL) {
        return finish_document(writer, doc, -ENOMEM, p, start);
    }

    yyjson_mut_val *object = yyjson_mut_obj(doc);
    if (object == NULL) {
        return finish_document(writer, doc, -ENOMEM, p, start);
    }

    yyjson_mut_doc_set_root(doc, object);

    bool ok = yyjson_mut_obj_add_str(doc, object, "doc_type", "EventPath") &&
        yyjson_mut_obj_add_strcpy(doc, object, "session_name", writer->session_name) &&
        yyjson_mut_obj_add_strcpy(doc, object, "file_path", path->text) &&
        yyjson_mut_obj_add_str(doc, object, "file_type", file_type(path->file_type)) &&
        yyjson_mut_obj_add_strcpy(doc, object, "file_tag", tag);

    return finish_document(writer, doc, ok ? 0 : -ENOMEM, p, start);
}

int dio_writer_write_profile(struct dio_writer *writer, const union dio_record *record,
                             const struct dio_resolved_path *path, struct dio_profile *p) {
    const struct dio_header *header = &record->header;
    if (header->event_id == DIO_PATH) {
        return write_path(writer, &record->path, path, p);
    }

    uint64_t start = p ? dio_profile_now() : 0;

    yyjson_mut_doc *doc = yyjson_mut_doc_new(NULL);
    if (doc == NULL) {
        return finish_document(writer, doc, -ENOMEM, p, start);
    }

    yyjson_mut_val *object = yyjson_mut_obj(doc);
    yyjson_mut_val *args = yyjson_mut_obj(doc);
    if (object == NULL || args == NULL) {
        return finish_document(writer, doc, -ENOMEM, p, start);
    }

    yyjson_mut_doc_set_root(doc, object);

    bool ok = false;
    int result = -EINVAL;

    if (header->event_id == DIO_OPEN || header->event_id == DIO_CREAT || header->event_id == DIO_OPENAT) {
        const struct dio_open_event *event = &record->open;
        char flags[256], mode[16];

        const char *name;
        switch (header->event_id) {
            case DIO_OPEN: name = "open"; break;
            case DIO_CREAT: name = "creat"; break;
            default: name = "openat"; break;
        }

        result = add_context(writer, doc, object, name, "FileManagement", "metadata", &event->base, &event->file, header->flags);
        ok = result == 0;

        if (header->event_id != DIO_CREAT) {
            ok = ok && open_flags(event->flags, flags, sizeof(flags)) &&
                yyjson_mut_obj_add_strcpy(doc, args, "flags", flags);
        }

        if (event->base.retval >= 0) {
            ok = ok && yyjson_mut_obj_add_sint(doc, args, "file_descriptor", event->file.fd);
        }

        if (header->event_id == DIO_CREAT || (event->flags & O_CREAT) || (event->flags & O_TMPFILE) == O_TMPFILE) {
            snprintf(mode, sizeof(mode), "%#3o", (unsigned)event->mode);
            ok = ok && yyjson_mut_obj_add_strcpy(doc, args, "mode", mode);
        }
    }
    else if (header->event_id == DIO_READ || header->event_id == DIO_WRITE ||
               header->event_id == DIO_PREAD64 || header->event_id == DIO_PWRITE64 ||
               header->event_id == DIO_READV || header->event_id == DIO_WRITEV) {
        const struct dio_data_event *event = &record->data;

        const char *name;
        switch (header->event_id) {
            case DIO_READ: name = "read"; break;
            case DIO_WRITE: name = "write"; break;
            case DIO_PREAD64: name = "pread64"; break;
            case DIO_PWRITE64: name = "pwrite64"; break;
            case DIO_READV: name = "readv"; break;
            default: name = "writev"; break;
        }

        result = add_context(writer, doc, object, name, "FileManagement", "data", &event->base, &event->file, header->flags);
        ok = result == 0 && yyjson_mut_obj_add_sint(doc, args, "file_descriptor", event->file.fd);

        if (header->flags & DIO_F_COUNT) {
            ok = ok && yyjson_mut_obj_add_uint(doc, args, "bytes_requested", event->bytes_requested);
        }

        if ((header->flags & DIO_F_OFFSET) &&
            (event->offset != -1 || header->event_id == DIO_PREAD64 || header->event_id == DIO_PWRITE64)) {
            ok = ok && yyjson_mut_obj_add_sint(doc, args, "offset", event->offset);
        }
    }
    else if (header->event_id == DIO_CLOSE || header->event_id == DIO_FSYNC || header->event_id == DIO_FDATASYNC) {
        const struct dio_fd_event *event = &record->fd;

        const char *name = "close";
        const char *category = "FileManagement";
        const char *type = "metadata";
        if (header->event_id != DIO_CLOSE) {
            name = header->event_id == DIO_FSYNC ? "fsync" : "fdatasync";
            category = "DeviceManagement";
            type = "data";
        }

        result = add_context(writer, doc, object, name, category, type, &event->base, &event->file, header->flags);
        ok = result == 0 && yyjson_mut_obj_add_sint(doc, args, "file_descriptor", event->file.fd);
    }
    else if (header->event_id == DIO_LSEEK) {
        const struct dio_seek_event *event = &record->seek;
        char whence[16];

        result = add_context(writer, doc, object, "lseek", "FileManagement", "metadata", &event->base, &event->file, header->flags);
        ok = result == 0 && yyjson_mut_obj_add_sint(doc, args, "file_descriptor", event->file.fd) &&
                            yyjson_mut_obj_add_sint(doc, args, "offset", event->offset) &&
                            yyjson_mut_obj_add_strcpy(doc, args, "whence", seek_whence(event->whence, whence, sizeof(whence)));
    }

    if (result == 0 && (!ok || !yyjson_mut_obj_add_val(doc, object, "args", args))) {
        result = -ENOMEM;
    }
    return finish_document(writer, doc, result, p, start);
}

int dio_writer_write(struct dio_writer *writer, const union dio_record *record,
                     const struct dio_resolved_path *path) {
    return dio_writer_write_profile(writer, record, path, NULL);
}

int dio_writer_close(struct dio_writer *writer) {
    int error = 0;

    if (writer->output != NULL) {
        if (writer->output_failed) {
            error = EIO;
        }
        else if (fputs("]\n", writer->output) == EOF || fflush(writer->output) != 0) {
            error = errno != 0 ? errno : EIO;
        }
        else if (ferror(writer->output)) {
            error = EIO;
        }

        if (writer->output != stdout && fclose(writer->output) != 0) {
            if (error == 0) {
                error = errno != 0 ? errno : EIO;
            }
        }

        if (error != 0) {
            writer->output_failed = true;
        }

        writer->output = NULL;
        pthread_mutex_destroy(&writer->output_mutex);
    }

    if (error != 0) {
        errno = error;
        return -1;
    }
    return 0;
}
