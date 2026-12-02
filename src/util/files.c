/* wl-clipboard
 *
 * Copyright © 2018-2026 Sergey Bugaev <bugaevc@gmail.com>
 *
 * This program is free software: you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation, either version 3 of the License, or
 * (at your option) any later version.
 *
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License
 * along with this program.  If not, see <http://www.gnu.org/licenses/>.
 */

#include "util/files.h"
#include "util/string.h"
#include "util/misc.h"

#include "config.h"

#include <stdio.h>
#include <unistd.h>
#include <errno.h>
#include <getopt.h>
#include <string.h>
#include <strings.h>
#include <ctype.h>
#include <fcntl.h>
#include <fnmatch.h>
#include <sys/stat.h> // open
#include <sys/types.h> // open
#include <stdlib.h> // exit
#include <libgen.h> // basename
#include <sys/wait.h>
#include <signal.h>
#include <syslog.h>

#ifdef HAVE_MEMFD
#    include <sys/syscall.h> // syscall, SYS_memfd_create
#endif
#ifdef HAVE_SHM_ANON
#    include <sys/mman.h> // shm_open, SHM_ANON
#endif

#include <wayland-client.h> // wl_display_get_fd


void complain_about_closed_stdio(struct wl_display *wl_display) {
    const char *message = "wl-clipboard has been launched with a closed"
        " standard file descriptor. This is a bug in the software that"
        " has launched wl-clipboard. Aborting.";

    /* See if we can write to stderr */
    if (wl_display_get_fd(wl_display) < STDERR_FILENO) {
        int rc = fcntl(STDERR_FILENO, F_GETFL);
        if (rc > 0) {
            rc &= O_ACCMODE;
            if (rc == O_WRONLY || rc == O_RDWR) {
                /* Yes, we can! */
                fprintf(stderr, "%s\n", message);
                fflush(stderr);
                abort();
            }
        }
    }

    /* Maybe there is a tty we could write to? */
    FILE *tty = fopen("/dev/tty", "w");
    if (tty != NULL) {
        fprintf(tty, "%s\n", message);
        fflush(tty);
        abort();
    }

    /* As a last resort, try syslog */
    openlog("wl-clipboard", LOG_CONS | LOG_PID, LOG_USER);
    syslog(LOG_ERR, "%s", message);
    closelog();
    abort();
}

int create_anonymous_file() {
    int res;
#ifdef HAVE_MEMFD
    res = syscall(SYS_memfd_create, "buffer", 0);
    if (res >= 0) {
        return res;
    }
#endif
#ifdef HAVE_SHM_ANON
    res = shm_open(SHM_ANON, O_RDWR | O_CREAT, 0600);
    if (res >= 0) {
        return res;
    }
#endif
    (void) res;
    return fileno(tmpfile());
}

void trim_trailing_newline(const char *file_path) {
    int fd = open(file_path, O_RDWR);
    if (fd < 0) {
        perror("open file for trimming");
        return;
    }

    int seek_res = lseek(fd, -1, SEEK_END);
    if (seek_res < 0 && errno == EINVAL) {
        /* It was an empty file */
        goto out;
    } else if (seek_res < 0) {
        perror("lseek");
        goto out;
    }
    /* If the seek was successful, seek_res is the
     * new file size after trimming the newline.
     */
    char last_char;
    int read_res = read(fd, &last_char, 1);
    if (read_res != 1) {
        perror("read");
        goto out;
    }
    if (last_char != '\n') {
        goto out;
    }

    int rc = ftruncate(fd, seek_res);
    if (rc < 0) {
        perror("ftruncate");
    }
out:
    close(fd);
}

char *path_for_fd(int fd) {
    char fdpath[64];
    snprintf(fdpath, sizeof(fdpath), "/dev/fd/%d", fd);
    return realpath(fdpath, NULL);
}

char *infer_mime_type_from_contents(const char *file_path) {
    /* Spawn xdg-mime query filetype */
    int pipefd[2];
    int rc = pipe(pipefd);
    if (rc < 0) {
        perror("pipe");
        return NULL;
    }

    pid_t pid = fork();
    if (pid < 0) {
        perror("fork");
        close(pipefd[0]);
        close(pipefd[1]);
        return NULL;
    }
    if (pid == 0) {
        dup2(pipefd[1], STDOUT_FILENO);
        close(pipefd[0]);
        close(pipefd[1]);
        int devnull = open("/dev/null", O_RDONLY);
        if (devnull >= 0) {
            dup2(devnull, STDIN_FILENO);
            close(devnull);
        } else {
            /* If we cannot open /dev/null, just close stdin */
            close(STDIN_FILENO);
        }
        signal(SIGHUP, SIG_DFL);
        signal(SIGPIPE, SIG_DFL);
        execlp("xdg-mime", "xdg-mime", "query", "filetype", file_path, NULL);
        exit(1);
    }

    close(pipefd[1]);
    int wstatus;
    waitpid(pid, &wstatus, 0);

    /* See if that worked */
    if (!WIFEXITED(wstatus) || WEXITSTATUS(wstatus) != 0) {
        close(pipefd[0]);
        return NULL;
    }

    /* Read the result */
    char *res = malloc(256);
    ssize_t len = read(pipefd[0], res, 256);
    close(pipefd[0]);
    if (len <= 0) {
        free(res);
        return NULL;
    }
    /* Trim the newline */
    len--;
    res[len] = 0;

    if (str_has_prefix(res, "inode/")) {
        free(res);
        return NULL;
    }

    return res;
}

static void *xmalloc(size_t size) {
    void *result = malloc(size);
    if (result == NULL) {
        bail("Out of memory");
    }
    return result;
}

static void *xrealloc(void *ptr, size_t size) {
    void *result = realloc(ptr, size);
    if (result == NULL) {
        bail("Out of memory");
    }
    return result;
}

static char *xstrdup(const char *string) {
    char *result = strdup(string);
    if (result == NULL) {
        bail("Out of memory");
    }
    return result;
}

struct mime_type_pair {
    char *child;
    char *parent;
};

static void free_mime_type_pairs(struct mime_type_pair *pairs, size_t count) {
    if (pairs == NULL) {
        return;
    }
    for (size_t i = 0; i < count; i++) {
        free(pairs[i].child);
        free(pairs[i].parent);
    }
    free(pairs);
}

static void remember_mime_type_pair(
    struct mime_type_pair **pairs,
    size_t *count,
    size_t *capacity,
    const char *child,
    const char *parent
) {
    if (*count == *capacity) {
        size_t new_capacity = *capacity == 0 ? 64 : *capacity * 2;
        *pairs = xrealloc(
            *pairs, new_capacity * sizeof(struct mime_type_pair)
        );
        *capacity = new_capacity;
    }

    (*pairs)[*count].child = xstrdup(child);
    (*pairs)[*count].parent = xstrdup(parent);
    (*count)++;
}

static void read_mime_subclasses_file(
    const char *path,
    struct mime_type_pair **pairs,
    size_t *count,
    size_t *capacity
) {
    FILE *f = fopen(path, "r");
    if (f == NULL) {
        return;
    }

    char line[512];
    while (fgets(line, sizeof(line), f) != NULL) {
        if (line[0] == '#') {
            continue;
        }

        /* Each line consists of a child type and its parent type. */
        char child[256];
        char parent[256];
        if (sscanf(line, "%255s %255s", child, parent) != 2) {
            continue;
        }
        remember_mime_type_pair(pairs, count, capacity, child, parent);
    }
    fclose(f);
}

static void read_mime_subclasses_from_dir(
    const char *dir,
    struct mime_type_pair **pairs,
    size_t *count,
    size_t *capacity
) {
    if (dir == NULL || dir[0] == '\0') {
        return;
    }

    static const char suffix[] = "/mime/subclasses";
    size_t path_length = strlen(dir) + sizeof(suffix);
    char *path = xmalloc(path_length);
    snprintf(path, path_length, "%s%s", dir, suffix);
    read_mime_subclasses_file(path, pairs, count, capacity);
    free(path);
}

static void read_mime_subclasses(
    struct mime_type_pair **pairs,
    size_t *count,
    size_t *capacity
) {
    const char *data_home = getenv("XDG_DATA_HOME");
    if (data_home != NULL && data_home[0] != '\0') {
        read_mime_subclasses_from_dir(data_home, pairs, count, capacity);
    } else {
        const char *home = getenv("HOME");
        if (home != NULL && home[0] != '\0') {
            static const char suffix[] = "/.local/share";
            size_t path_length = strlen(home) + sizeof(suffix);
            char *dir = xmalloc(path_length);
            snprintf(dir, path_length, "%s%s", home, suffix);
            read_mime_subclasses_from_dir(dir, pairs, count, capacity);
            free(dir);
        }
    }

    const char *data_dirs = getenv("XDG_DATA_DIRS");
    if (data_dirs == NULL || data_dirs[0] == '\0') {
        data_dirs = "/usr/local/share:/usr/share";
    }
    char *data_dirs_copy = xstrdup(data_dirs);
    char *saveptr = NULL;
    for (
        char *dir = strtok_r(data_dirs_copy, ":", &saveptr);
        dir != NULL;
        dir = strtok_r(NULL, ":", &saveptr)
    ) {
        read_mime_subclasses_from_dir(dir, pairs, count, capacity);
    }
    free(data_dirs_copy);

    /* Also check the system directories in case XDG_DATA_DIRS omits them. */
    read_mime_subclasses_from_dir("/usr/local/share", pairs, count, capacity);
    read_mime_subclasses_from_dir("/usr/share", pairs, count, capacity);
}

static void mime_class_list_add(
    struct mime_class_list **list,
    const char *mime_type
) {
    for (
        struct mime_class_list *item = *list;
        item != NULL;
        item = item->next
    ) {
        if (strcasecmp(item->mime_type, mime_type) == 0) {
            return;
        }
    }

    struct mime_class_list *item = xmalloc(sizeof(struct mime_class_list));
    item->mime_type = xstrdup(mime_type);
    item->next = NULL;

    if (*list == NULL) {
        *list = item;
        return;
    }

    struct mime_class_list *tail = *list;
    while (tail->next != NULL) {
        tail = tail->next;
    }
    tail->next = item;
}

void mime_class_list_free(struct mime_class_list *list) {
    while (list != NULL) {
        struct mime_class_list *next = list->next;
        free(list->mime_type);
        free(list);
        list = next;
    }
}

struct mime_class_list *mime_type_get_superclasses(const char *mime_type) {
    if (mime_type == NULL) {
        return NULL;
    }

    /* Ignore parameters such as the charset when looking up the type. */
    size_t type_length = strcspn(mime_type, ";");
    while (
        type_length > 0 &&
        isspace((unsigned char) mime_type[type_length - 1])
    ) {
        type_length--;
    }
    if (type_length == 0) {
        return NULL;
    }

    char *type = xmalloc(type_length + 1);
    memcpy(type, mime_type, type_length);
    type[type_length] = 0;

    struct mime_type_pair *pairs = NULL;
    size_t pair_count = 0;
    size_t pair_capacity = 0;
    read_mime_subclasses(&pairs, &pair_count, &pair_capacity);

    if (pair_count == 0) {
        free_mime_type_pairs(pairs, pair_count);
        free(type);
        return NULL;
    }

    struct mime_class_list *result = NULL;
    mime_class_list_add(&result, type);
    free(type);

    /* Walk the sub-class-of graph breadth-first. The list starts with the
     * type itself and grows as we discover its superclasses.
     */
    for (
        struct mime_class_list *item = result;
        item != NULL;
        item = item->next
    ) {
        for (size_t j = 0; j < pair_count; j++) {
            if (strcasecmp(pairs[j].child, item->mime_type) != 0) {
                continue;
            }
            mime_class_list_add(&result, pairs[j].parent);
        }
    }

    free_mime_type_pairs(pairs, pair_count);

    /* Drop the type itself from the front of the list. */
    struct mime_class_list *first = result;
    result = first->next;
    free(first->mime_type);
    free(first);
    return result;
}

static char *search_mime_dot_types_for_ext(const char *ext) {
    if (ext == NULL) {
        return NULL;
    }

    FILE *f = fopen("/etc/mime.types", "r");
    if (f == NULL) {
        f = fopen("/usr/local/etc/mime.types", "r");
    }
    if (f == NULL) {
        return NULL;
    }

    for (char line[200]; fgets(line, sizeof(line), f) != NULL;) {
        /* Skip comments and blank lines */
        if (line[0] == '#' || line[0] == '\n') {
            continue;
        }

        /* Each line consists of a mime type and a list of extensions */
        char mime_type[200];
        int consumed;
        if (sscanf(line, "%199s%n", mime_type, &consumed) != 1) {
            /* A malformed line, perhaps? */
            fprintf(stderr, "malformed mime.types line: %s\n", line);
            continue;
        }
        char *lineptr = line + consumed;
        for (char ext_pattern[200]; sscanf(lineptr, "%199s%n", ext_pattern, &consumed) == 1;) {
            if (strcmp(ext_pattern, ext) == 0) {
                fclose(f);
                return strdup(mime_type);
            }
            lineptr += consumed;
        }
    }
    fclose(f);
    return NULL;
}

static char *search_shared_mime_info_globs_for_filename(const char *filename) {
    FILE *f = fopen("/usr/share/mime/globs2", "r");
    if (f == NULL) {
        f = fopen("/usr/local/share/mime/globs2", "r");
    }
    if (f == NULL) {
        return NULL;
    }

    for (char line[200]; fgets(line, sizeof(line), f) != NULL;) {
        /* Skip comments and blank lines */
        if (line[0] == '#' || line[0] == '\n') {
            continue;
        }

        /* Each line consists of colon-separated
         * weight, mime type, and glob pattern.
         * We ignore the weight.
         */
        char mime_type[200];
        char filename_glob[200];
        if (sscanf(line, "%*d:%199[^:]:%199s\n", mime_type, filename_glob) != 2) {
            /* A malformed line, perhaps? */
            fprintf(stderr, "malformed globs2 line: %s\n", line);
            continue;
        }
        if (fnmatch(filename_glob, filename, 0) == 0) {
            fclose(f);
            return strdup(mime_type);
        }
    }
    fclose(f);
    return NULL;
}

char *infer_mime_type_from_name(const char *file_path) {
    const char *ext = get_file_extension(file_path);
    char *file_path_dup = strdup(file_path);
    const char *filename = basename(file_path_dup);
    char *mime_type = search_shared_mime_info_globs_for_filename(filename);
    if (!mime_type) {
        mime_type = search_mime_dot_types_for_ext(ext);
    }
    free(file_path_dup);
    return mime_type;
}

/* Returns the name of a new file */
char *dump_stdin_into_a_temp_file() {
    /* Pick a name for the file we'll be
     * creating inside that directory. We
     * try to preserve the original name for
     * the mime type inference to work.
     */
    char *original_path = path_for_fd(STDIN_FILENO);
    char *name = original_path != NULL ? basename(original_path) : "stdin";

    /* Create a temp directory to host out file */
    const char *tmpdir = getenv("TMPDIR");
    if (tmpdir == NULL) {
        tmpdir = "/tmp";
    }
    size_t tmpdir_len = strlen(tmpdir);
    static const char dir_template[] = "wl-copy-buffer-XXXXXX";
    char *path = malloc(
        tmpdir_len + 1 + strlen(dir_template) + 1 + strlen(name) + 1
    );
    memcpy(path, tmpdir, tmpdir_len);
    path[tmpdir_len] = '/';
    memcpy(path + tmpdir_len + 1, dir_template, strlen(dir_template));
    size_t prefix_len = tmpdir_len + 1 + strlen(dir_template);
    path[prefix_len] = 0;

    if (mkdtemp(path) != path) {
        perror("mkdtemp");
        exit(1);
    }

    path[prefix_len] = '/';
    strcpy(path + prefix_len + 1, name);

    /* Spawn cat to perform the copy */
    pid_t pid = fork();
    if (pid < 0) {
        perror("fork");
        exit(1);
    }
    if (pid == 0) {
        int fd = creat(path, S_IRUSR | S_IWUSR);
        if (fd < 0) {
            perror("creat");
            exit(1);
        }
        dup2(fd, STDOUT_FILENO);
        close(fd);
        signal(SIGHUP, SIG_DFL);
        signal(SIGPIPE, SIG_DFL);
        execlp("cat", "cat", NULL);
        perror("exec cat");
        exit(1);
    }

    int wstatus;
    waitpid(pid, &wstatus, 0);
    free(original_path);
    if (!WIFEXITED(wstatus) || WEXITSTATUS(wstatus) != 0) {
        bail("Failed to copy the file");
    }
    return path;
}
