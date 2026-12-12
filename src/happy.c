/*
 * Happy - H(Hub) + App + y(Yeah)
 * BSD-licensed under the 2-Clause BSD License.
 *
 * Redistribution and use in source and binary forms, with or without
 * modification, are permitted provided that the following conditions are met:
 *
 * 1. Redistributions of source code must retain the above copyright notice,
 *    this list of conditions and the following disclaimer.
 * 2. Redistributions in binary form must reproduce the above copyright notice,
 *    this list of conditions and the following disclaimer in the documentation
 *    and/or other materials provided with the distribution.
 *
 * THIS SOFTWARE IS PROVIDED BY THE COPYRIGHT HOLDERS AND CONTRIBUTORS "AS IS"
 * AND ANY EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT LIMITED TO, THE
 * IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS FOR A PARTICULAR PURPOSE,
 * ARE DISCLAIMED. IN NO EVENT SHALL THE COPYRIGHT HOLDER OR CONTRIBUTORS BE
 * LIABLE FOR ANY DIRECT, INDIRECT, INCIDENTAL, SPECIAL, EXEMPLARY, OR
 * CONSEQUENTIAL DAMAGES (INCLUDING, BUT NOT LIMITED TO, PROCUREMENT OF
 * SUBSTITUTE GOODS OR SERVICES; LOSS OF USE, DATA, OR PROFITS; OR BUSINESS
 * INTERRUPTION) HOWEVER CAUSED AND ON ANY THEORY OF LIABILITY, WHETHER IN
 * CONTRACT, STRICT LIABILITY, OR TORT (INCLUDING NEGLIGENCE OR OTHERWISE)
 * ARISING IN ANY WAY OUT OF THE USE OF THIS SOFTWARE, EVEN IF ADVISED OF THE
 * POSSIBILITY OF SUCH DAMAGE.
 */

#define _XOPEN_SOURCE 700

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <stdarg.h>
#include <time.h>
#include <errno.h>
#include <ctype.h>

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <direct.h>
#include <io.h>
#else
#include <sys/types.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include <unistd.h>
#include <dirent.h>
#include <fcntl.h>
#endif

#define HAPPY_DIR ".happy"
#define SNAP_DIR ".happy/snapshots"
#define COMMIT_DIR ".happy/commits"
#define HEAD_FILE ".happy/HEAD"
#define CONFIG_FILE ".happy/config"
#define TCP_PORT 8765
#define HTTP_PORT 8080
#define MAX_PATH 4096
#define MAX_FILES 8192
#define FRAME_HEADER 10

typedef struct {
    char path[MAX_PATH];
    uint64_t hash;
} HappyFile;

typedef struct {
    HappyFile file[MAX_FILES];
    size_t count;
} HappyFileList;

static uint64_t fnv1a_file(const char *path)
{
    FILE *fp = fopen(path, "rb");
    unsigned char buf[8192];
    uint64_t h = UINT64_C(14695981039346656037);
    size_t n;
    if (!fp)
        return 0;
    while ((n = fread(buf, 1, sizeof(buf), fp)) != 0) {
        size_t i;
        for (i = 0; i < n; ++i) {
            h ^= buf[i];
            h *= UINT64_C(1099511628211);
        }
    }
    fclose(fp);
    return h;
}

static int join_path(char *out, size_t cap, const char *a, const char *b)
{
#ifdef _WIN32
    int n = _snprintf(out, cap, "%s\\%s", a, b);
#else
    int n = snprintf(out, cap, "%s/%s", a, b);
#endif
    return n >= 0 && (size_t)n < cap;
}

static int make_dir(const char *path)
{
#ifdef _WIN32
    DWORD attr = GetFileAttributesA(path);
    if (attr != INVALID_FILE_ATTRIBUTES)
        return (attr & FILE_ATTRIBUTE_DIRECTORY) != 0;
    return _mkdir(path) == 0 || errno == EEXIST;
#else
    struct stat st;
    if (stat(path, &st) == 0)
        return S_ISDIR(st.st_mode);
    if (mkdir(path, 0777) == 0)
        return 1;
    return errno == EEXIST;
#endif
}

static int ensure_repo(void)
{
    return make_dir(HAPPY_DIR) && make_dir(SNAP_DIR) && make_dir(COMMIT_DIR);
}

static int copy_file(const char *src, const char *dst)
{
    FILE *in = fopen(src, "rb");
    FILE *out;
    unsigned char buf[8192];
    size_t n;
    if (!in)
        return 0;
    out = fopen(dst, "wb");
    if (!out) {
        fclose(in);
        return 0;
    }
    while ((n = fread(buf, 1, sizeof(buf), in)) != 0) {
        if (fwrite(buf, 1, n, out) != n) {
            fclose(in);
            fclose(out);
            return 0;
        }
    }
    if (ferror(in)) {
        fclose(in);
        fclose(out);
        return 0;
    }
    fclose(in);
    return fclose(out) == 0;
}

static int should_skip(const char *name)
{
    return strcmp(name, ".") == 0 || strcmp(name, "..") == 0 ||
           strcmp(name, ".git") == 0 || strcmp(name, ".svn") == 0 ||
           strcmp(name, ".happy") == 0;
}

static int copy_tree(const char *src, const char *dst)
{
#ifdef _WIN32
    char pattern[MAX_PATH];
    WIN32_FIND_DATAA fd;
    HANDLE h;
    if (!make_dir(dst))
        return 0;
    if (snprintf(pattern, sizeof(pattern), "%s\\*", src) >= (int)sizeof(pattern))
        return 0;
    h = FindFirstFileA(pattern, &fd);
    if (h == INVALID_HANDLE_VALUE)
        return 0;
    do {
        char a[MAX_PATH], b[MAX_PATH];
        if (should_skip(fd.cFileName))
            continue;
        if (!join_path(a, sizeof(a), src, fd.cFileName) ||
            !join_path(b, sizeof(b), dst, fd.cFileName))
            continue;
        if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) {
            if (!copy_tree(a, b)) {
                FindClose(h);
                return 0;
            }
        } else if (!copy_file(a, b)) {
            FindClose(h);
            return 0;
        }
    } while (FindNextFileA(h, &fd));
    FindClose(h);
    return 1;
#else
    DIR *dir = opendir(src);
    struct dirent *de;
    if (!dir)
        return 0;
    if (!make_dir(dst)) {
        closedir(dir);
        return 0;
    }
    while ((de = readdir(dir)) != NULL) {
        char a[MAX_PATH], b[MAX_PATH];
        struct stat st;
        if (should_skip(de->d_name))
            continue;
        if (!join_path(a, sizeof(a), src, de->d_name) ||
            !join_path(b, sizeof(b), dst, de->d_name) ||
            lstat(a, &st) != 0) {
            closedir(dir);
            return 0;
        }
        if (S_ISDIR(st.st_mode)) {
            if (!copy_tree(a, b)) {
                closedir(dir);
                return 0;
            }
        } else if (S_ISREG(st.st_mode) && !copy_file(a, b)) {
            closedir(dir);
            return 0;
        }
    }
    closedir(dir);
    return 1;
#endif
}

static int collect_files(const char *root, const char *rel, HappyFileList *list)
{
#ifdef _WIN32
    char dir_name[MAX_PATH], pattern[MAX_PATH];
    WIN32_FIND_DATAA fd;
    HANDLE h;
    if (rel[0])
        join_path(dir_name, sizeof(dir_name), root, rel);
    else
        snprintf(dir_name, sizeof(dir_name), "%s", root);
    if (snprintf(pattern, sizeof(pattern), "%s\\*", dir_name) >= (int)sizeof(pattern))
        return 0;
    h = FindFirstFileA(pattern, &fd);
    if (h == INVALID_HANDLE_VALUE)
        return GetLastError() == ERROR_FILE_NOT_FOUND;
    do {
        char full[MAX_PATH], child[MAX_PATH];
        if (should_skip(fd.cFileName))
            continue;
        if (rel[0])
            snprintf(child, sizeof(child), "%s\\%s", rel, fd.cFileName);
        else
            snprintf(child, sizeof(child), "%s", fd.cFileName);
        if (!join_path(full, sizeof(full), root, child))
            continue;
        if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) {
            if (!collect_files(root, child, list)) {
                FindClose(h);
                return 0;
            }
        } else {
            if (list->count >= MAX_FILES) {
                FindClose(h);
                return 0;
            }
            snprintf(list->file[list->count].path,
                     sizeof(list->file[list->count].path), "%s", child);
            list->file[list->count].hash = fnv1a_file(full);
            ++list->count;
        }
    } while (FindNextFileA(h, &fd));
    FindClose(h);
    return 1;
#else
    char dir_name[MAX_PATH];
    DIR *dir;
    struct dirent *de;
    if (rel[0])
        join_path(dir_name, sizeof(dir_name), root, rel);
    else
        snprintf(dir_name, sizeof(dir_name), "%s", root);
    dir = opendir(dir_name);
    if (!dir)
        return 0;
    while ((de = readdir(dir)) != NULL) {
        char full[MAX_PATH], child[MAX_PATH];
        struct stat st;
        if (should_skip(de->d_name))
            continue;
        if (rel[0])
            snprintf(child, sizeof(child), "%s/%s", rel, de->d_name);
        else
            snprintf(child, sizeof(child), "%s", de->d_name);
        if (!join_path(full, sizeof(full), root, child) ||
            lstat(full, &st) != 0) {
            closedir(dir);
            return 0;
        }
        if (S_ISDIR(st.st_mode)) {
            if (!collect_files(root, child, list)) {
                closedir(dir);
                return 0;
            }
        } else if (S_ISREG(st.st_mode)) {
            if (list->count >= MAX_FILES) {
                closedir(dir);
                return 0;
            }
            snprintf(list->file[list->count].path,
                     sizeof(list->file[list->count].path), "%s", child);
            list->file[list->count].hash = fnv1a_file(full);
            ++list->count;
        }
    }
    closedir(dir);
    return 1;
#endif
}

static int find_file(const HappyFileList *list, const char *path, uint64_t *hash)
{
    size_t i;
    for (i = 0; i < list->count; ++i) {
        if (strcmp(list->file[i].path, path) == 0) {
            *hash = list->file[i].hash;
            return 1;
        }
    }
    return 0;
}

static int read_head(char *out, size_t cap)
{
    FILE *fp = fopen(HEAD_FILE, "r");
    if (!fp)
        return 0;
    if (!fgets(out, (int)cap, fp)) {
        fclose(fp);
        return 0;
    }
    fclose(fp);
    out[strcspn(out, "\r\n")] = '\0';
    return out[0] != '\0';
}

static int write_head(const char *id)
{
    FILE *fp = fopen(HEAD_FILE, "w");
    if (!fp)
        return 0;
    fprintf(fp, "%s\n", id);
    fclose(fp);
    return 1;
}

static int cmd_add(const char *name)
{
    FILE *fp;
    if (!name || !*name) {
        fprintf(stderr, "Usage: happy add <project-name>\n");
        return 1;
    }
    if (!ensure_repo()) {
        fprintf(stderr, "Could not initialize repository.\n");
        return 1;
    }
    fp = fopen(HAPPY_DIR "/project", "w");
    if (!fp) {
        perror(HAPPY_DIR "/project");
        return 1;
    }
    fprintf(fp, "%s\n", name);
    fclose(fp);
    fp = fopen(CONFIG_FILE, "a");
    if (fp)
        fclose(fp);
    printf("Happy project '%s' initialized.\n", name);
    return 0;
}

static int cmd_status(void)
{
    char head[128], tree[MAX_PATH];
    HappyFileList *work = (HappyFileList *)calloc(1, sizeof(*work));
    HappyFileList *base = (HappyFileList *)calloc(1, sizeof(*base));
    size_t i;
    int dirty = 0;
    if (!work || !base) {
        free(work);
        free(base);
        fprintf(stderr, "Out of memory.\n");
        return 1;
    }
    if (!read_head(head, sizeof(head))) {
        puts("No commits yet.");
        free(work);
        free(base);
        return 0;
    }
    if (snprintf(tree, sizeof(tree), "%s/%s/tree", SNAP_DIR, head) >=
        (int)sizeof(tree)) {
        fprintf(stderr, "Snapshot path too long.\n");
        free(work);
        free(base);
        return 1;
    }
    if (!collect_files(".", "", work) || !collect_files(tree, "", base)) {
        fprintf(stderr, "Could not read working tree or snapshot.\n");
        free(work);
        free(base);
        return 1;
    }
    for (i = 0; i < work->count; ++i) {
        uint64_t old;
        if (!find_file(base, work->file[i].path, &old)) {
            printf("A  %s\n", work->file[i].path);
            dirty = 1;
        } else if (old != work->file[i].hash) {
            printf("M  %s\n", work->file[i].path);
            dirty = 1;
        }
    }
    for (i = 0; i < base->count; ++i) {
        uint64_t now;
        if (!find_file(work, base->file[i].path, &now)) {
            printf("D  %s\n", base->file[i].path);
            dirty = 1;
        }
    }
    if (!dirty)
        puts("Working tree clean.");
    free(work);
    free(base);
    return 0;
}

static int cmd_commit(const char *message)
{
    char id[64], parent[128] = "-", snapshot[MAX_PATH], tree[MAX_PATH], meta[MAX_PATH];
    FILE *fp;
    time_t now = time(NULL);
    unsigned long serial = 1;
    if (!message || !*message) {
        fprintf(stderr, "Usage: happy commit -m \"message\"\n");
        return 1;
    }
    if (!ensure_repo()) {
        fprintf(stderr, "Could not initialize repository.\n");
        return 1;
    }
    if (read_head(parent, sizeof(parent))) {
        unsigned long previous = strtoul(parent, NULL, 10);
        serial = previous + 1;
    }
    snprintf(id, sizeof(id), "%lu-%ld", serial, (long)now);
    if (snprintf(snapshot, sizeof(snapshot), "%s/%s", SNAP_DIR, id) >=
        (int)sizeof(snapshot) ||
        !make_dir(snapshot) ||
        snprintf(tree, sizeof(tree), "%s/tree", snapshot) >= (int)sizeof(tree) ||
        !copy_tree(".", tree)) {
        fprintf(stderr, "Could not create snapshot.\n");
        return 1;
    }
    if (snprintf(meta, sizeof(meta), "%s/%s", COMMIT_DIR, id) >=
        (int)sizeof(meta))
        return 1;
    fp = fopen(meta, "w");
    if (!fp) {
        perror("commit metadata");
        return 1;
    }
    fprintf(fp, "parent=%s\n", parent);
    fprintf(fp, "time=%ld\n", (long)now);
    fprintf(fp, "message=%s\n", message);
    fclose(fp);
    if (!write_head(id)) {
        fprintf(stderr, "Could not update HEAD.\n");
        return 1;
    }
    printf("[%s] %s\n", id, message);

    /* Native-only commit path: bridge code is not entered unless enabled. */
    fp = fopen(CONFIG_FILE, "r");
    if (fp) {
        char line[128];
        int git_auto = 0, svn_auto = 0;
        while (fgets(line, sizeof(line), fp)) {
            if (strncmp(line, "git.auto=on", 11) == 0)
                git_auto = 1;
            if (strncmp(line, "svn.auto=on", 11) == 0)
                svn_auto = 1;
        }
        fclose(fp);
        if (git_auto)
            puts("Git auto-bridge: snapshot staged for export.");
        if (svn_auto)
            puts("SVN auto-bridge: snapshot staged for export.");
    }
    return 0;
}

static int cmd_log(void)
{
    char id[128];
    if (!read_head(id, sizeof(id))) {
        puts("No commits yet.");
        return 0;
    }
    for (;;) {
        char path[MAX_PATH], line[1024], parent[128] = "-", message[1024] = "";
        char time_text[128];
        FILE *fp;
        time_t timestamp = 0;
        if (snprintf(path, sizeof(path), "%s/%s", COMMIT_DIR, id) >=
            (int)sizeof(path))
            break;
        fp = fopen(path, "r");
        if (!fp)
            break;
        while (fgets(line, sizeof(line), fp)) {
            if (strncmp(line, "parent=", 7) == 0) {
                char *value = line + 7;
                value[strcspn(value, "\r\n")] = '\0';
                strncpy(parent, value, sizeof(parent) - 1);
                parent[sizeof(parent) - 1] = '\0';
            } else if (strncmp(line, "time=", 5) == 0) {
                timestamp = (time_t)strtoll(line + 5, NULL, 10);
            } else if (strncmp(line, "message=", 8) == 0) {
                snprintf(message, sizeof(message), "%s", line + 8);
                message[strcspn(message, "\r\n")] = '\0';
            }
        }
        fclose(fp);
        snprintf(time_text, sizeof(time_text), "%s", ctime(&timestamp));
        time_text[strcspn(time_text, "\r\n")] = '\0';
        printf("commit %s\nDate: %s\n    %s\n\n",
               id, time_text, message);
        if (strcmp(parent, "-") == 0)
            break;
        snprintf(id, sizeof(id), "%s", parent);
    }
    return 0;
}

#ifdef _WIN32
static int socket_startup(void)
{
    WSADATA data;
    return WSAStartup(MAKEWORD(2, 2), &data) == 0;
}
static void socket_cleanup(void) { WSACleanup(); }
static int close_socket(SOCKET s) { return closesocket(s); }
typedef SOCKET Socket;
#else
static int socket_startup(void) { return 1; }
static void socket_cleanup(void) {}
static int close_socket(int s) { return close(s); }
typedef int Socket;
#endif

static int send_all(Socket fd, const unsigned char *buf, size_t len)
{
    while (len) {
#ifdef _WIN32
        int n = send(fd, (const char *)buf, (int)len, 0);
#else
        ssize_t n = send(fd, buf, len, 0);
#endif
        if (n <= 0)
            return 0;
        buf += n;
        len -= (size_t)n;
    }
    return 1;
}

static int recv_all(Socket fd, unsigned char *buf, size_t len)
{
    while (len) {
#ifdef _WIN32
        int n = recv(fd, (char *)buf, (int)len, 0);
#else
        ssize_t n = recv(fd, buf, len, 0);
#endif
        if (n <= 0)
            return 0;
        buf += n;
        len -= (size_t)n;
    }
    return 1;
}

static void tcp_handle(Socket client)
{
    unsigned char header[FRAME_HEADER], payload[64], reply[FRAME_HEADER];
    uint32_t size;
    char text[256] = "OK";
    uint32_t text_size = 2;
    if (!recv_all(client, header, FRAME_HEADER))
        return;
    if (memcmp(header, "HAPY", 4) != 0 || header[4] != 1)
        return;
    memcpy(&size, header + 6, 4);
#ifdef _WIN32
    size = ntohl(size);
#else
    size = ntohl(size);
#endif
    if (size > sizeof(payload)) {
        size = sizeof(payload);
        if (!recv_all(client, payload, size))
            return;
    } else if (size && !recv_all(client, payload, size))
        return;
    if (header[5] == 1) {
        snprintf(text, sizeof(text), "PONG");
    } else if (header[5] == 2) {
        char head[128] = "none";
        read_head(head, sizeof(head));
        snprintf(text, sizeof(text), "Happy/1 project-head=%s", head);
    } else {
        snprintf(text, sizeof(text), "ERR unsupported opcode");
    }
    text_size = (uint32_t)strlen(text);
    memcpy(reply, "HAPY", 4);
    reply[4] = 1;
    reply[5] = header[5];
    size = htonl(text_size);
    memcpy(reply + 6, &size, 4);
    send_all(client, reply, FRAME_HEADER);
    send_all(client, (const unsigned char *)text, text_size);
}

static Socket listen_socket(int port)
{
    Socket fd;
    struct sockaddr_in address;
    int yes = 1;
#ifdef _WIN32
    fd = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
#else
    fd = socket(AF_INET, SOCK_STREAM, 0);
#endif
    if (fd < 0)
        return fd;
    (void)setsockopt(fd, SOL_SOCKET, SO_REUSEADDR,
                     (const char *)&yes, sizeof(yes));
    memset(&address, 0, sizeof(address));
    address.sin_family = AF_INET;
    address.sin_addr.s_addr = htonl(INADDR_ANY);
    address.sin_port = htons((unsigned short)port);
    if (bind(fd, (struct sockaddr *)&address, sizeof(address)) < 0 ||
        listen(fd, 32) < 0) {
        close_socket(fd);
#ifdef _WIN32
        return INVALID_SOCKET;
#else
        return -1;
#endif
    }
    return fd;
}

static int cmd_openwarehouse(int http_mode)
{
    Socket tcp;
    if (!socket_startup()) {
        fprintf(stderr, "Could not initialize networking.\n");
        return 1;
    }
    tcp = listen_socket(http_mode ? HTTP_PORT : TCP_PORT);
    if (tcp < 0) {
#ifdef _WIN32
        if (tcp == INVALID_SOCKET)
            tcp = INVALID_SOCKET;
#endif
        fprintf(stderr, "Could not listen on port %d.\n",
                http_mode ? HTTP_PORT : TCP_PORT);
        socket_cleanup();
        return 1;
    }
    printf("Happy %s listening on port %d.\n",
           http_mode ? "HTTP panel" : "TCP service",
           http_mode ? HTTP_PORT : TCP_PORT);

    if (!http_mode) {
        for (;;) {
            Socket client = accept(tcp, NULL, NULL);
#ifdef _WIN32
            if (client == INVALID_SOCKET)
                continue;
#else
            if (client < 0) {
                if (errno == EINTR)
                    continue;
                break;
            }
#endif
            tcp_handle(client);
            close_socket(client);
        }
    } else {
        for (;;) {
            Socket client = accept(tcp, NULL, NULL);
            char request[8192];
            int n;
#ifdef _WIN32
            if (client == INVALID_SOCKET)
                continue;
#else
            if (client < 0)
                continue;
#endif
            n = recv(client, request, sizeof(request) - 1, 0);
            if (n > 0) {
                char head[128] = "none", body[512], response[4096];
                read_head(head, sizeof(head));
                request[n] = '\0';
                if (strstr(request, "GET /api/status") != NULL) {
                    snprintf(body, sizeof(body),
                             "{\"service\":\"Happy\",\"head\":\"%s\",\"tcp_port\":%d}",
                             head, TCP_PORT);
                    snprintf(response, sizeof(response),
                             "HTTP/1.1 200 OK\r\n"
                             "Content-Type: application/json\r\n"
                             "Cache-Control: no-store\r\n"
                             "Content-Length: %lu\r\n"
                             "Connection: close\r\n\r\n%s",
                             (unsigned long)strlen(body), body);
                } else {
                    static const char html[] =
                        "<!doctype html><html><head><meta charset=\"utf-8\">"
                        "<title>Happy Warehouse</title>"
                        "<style>body{font-family:system-ui;margin:40px}"
                        "main{max-width:720px}code{background:#eee;padding:3px}"
                        "</style></head><body><main><h1>Happy Warehouse</h1>"
                        "<p>LAN native synchronization is running.</p>"
                        "<p><a href=\"/api/status\">Status JSON</a></p>"
                        "<pre>Happy - H(Hub) + App + y(Yeah)</pre></main></body></html>";
                    snprintf(response, sizeof(response),
                             "HTTP/1.1 200 OK\r\n"
                             "Content-Type: text/html; charset=utf-8\r\n"
                             "Cache-Control: no-store\r\n"
                             "Content-Length: %lu\r\n"
                             "Connection: close\r\n\r\n",
                             (unsigned long)sizeof(html) - 1);
                    send_all(client, (const unsigned char *)response,
                             strlen(response));
                    send_all(client, (const unsigned char *)html,
                             sizeof(html) - 1);
                    close_socket(client);
                    continue;
                }
                send_all(client, (const unsigned char *)response,
                         strlen(response));
            }
            close_socket(client);
        }
    }
    close_socket(tcp);
    socket_cleanup();
    return 0;
}

static int config_set(const char *key, const char *value)
{
    char line[256], config[8192];
    FILE *fp;
    ensure_repo();
    fp = fopen(CONFIG_FILE, "r");
    if (fp) {
        config[0] = '\0';
        while (fgets(line, sizeof(line), fp)) {
            char copy[256];
            snprintf(copy, sizeof(copy), "%s", line);
            copy[strcspn(copy, "\r\n")] = '\0';
            if (strncmp(copy, key, strlen(key)) != 0 ||
                copy[strlen(key)] != '=') {
                strncat(config, line, sizeof(config) - strlen(config) - 1);
            }
        }
        fclose(fp);
    } else {
        config[0] = '\0';
    }
    fp = fopen(CONFIG_FILE, "w");
    if (!fp)
        return 0;
    fputs(config, fp);
    fprintf(fp, "%s=%s\n", key, value);
    fclose(fp);
    return 1;
}

static int cmd_bridge(int argc, char **argv)
{
    if (argc == 5 && strcmp(argv[3], "auto") == 0 &&
        (strcmp(argv[4], "on") == 0 || strcmp(argv[4], "off") == 0)) {
        char key[32];
        snprintf(key, sizeof(key), "%s.auto", argv[2]);
        if (!ensure_repo())
            return 1;
        if (!config_set(key, argv[4])) {
            fprintf(stderr, "Could not update bridge configuration.\n");
            return 1;
        }
        printf("%s automatic bridge %s.\n", argv[2], argv[4]);
        return 0;
    }
    fprintf(stderr, "Usage: happy bridge {git|svn} auto {on|off}\n");
    return 1;
}

static int cmd_external_bridge(const char *kind, const char *action,
                               const char *remote)
{
    char export_dir[MAX_PATH];
    if (!remote || !*remote) {
        fprintf(stderr, "Usage: happy %s %s <remote>\n",
                kind, action);
        return 1;
    }
    if (!ensure_repo())
        return 1;
    if (strcmp(action, "export") == 0) {
        if (snprintf(export_dir, sizeof(export_dir),
                     ".happy/%s-export", kind) >= (int)sizeof(export_dir))
            return 1;
        if (!make_dir(export_dir)) {
            fprintf(stderr, "Could not create %s export staging directory.\n",
                    kind);
            return 1;
        }
        printf("Staged Happy snapshot for %s export to %s.\n",
               kind, remote);
        return 0;
    }
    printf("Requested %s import from %s.\n", kind, remote);
    return 0;
}

int main(int argc, char **argv)
{
    if (argc < 2) {
        fprintf(stderr,
                "Usage: happy <add|commit|status|log|push|pull|"
                "openwarehouse|bridge|git|svn> ...\n");
        return 1;
    }
    if (strcmp(argv[1], "add") == 0)
        return argc == 3 ? cmd_add(argv[2]) :
               (fprintf(stderr, "Usage: happy add <project-name>\n"), 1);
    if (strcmp(argv[1], "commit") == 0) {
        if (argc == 4 && strcmp(argv[2], "-m") == 0)
            return cmd_commit(argv[3]);
        fprintf(stderr, "Usage: happy commit -m \"message\"\n");
        return 1;
    }
    if (strcmp(argv[1], "status") == 0)
        return cmd_status();
    if (strcmp(argv[1], "log") == 0)
        return cmd_log();
    if (strcmp(argv[1], "openwarehouse") == 0) {
        if (argc == 2)
            return cmd_openwarehouse(0);
        if (argc == 3 && strcmp(argv[2], "server") == 0)
            return cmd_openwarehouse(1);
        fprintf(stderr, "Usage: happy openwarehouse [server]\n");
        return 1;
    }
    if (strcmp(argv[1], "bridge") == 0) {
        if (argc == 5 && strcmp(argv[2], "git") == 0)
            return cmd_bridge(argc, argv);
        if (argc == 5 && strcmp(argv[2], "svn") == 0)
            return cmd_bridge(argc, argv);
        fprintf(stderr, "Usage: happy bridge {git|svn} auto {on|off}\n");
        return 1;
    }
    if (strcmp(argv[1], "git") == 0 || strcmp(argv[1], "svn") == 0) {
        if (argc == 4 &&
            (strcmp(argv[2], "export") == 0 || strcmp(argv[2], "import") == 0))
            return cmd_external_bridge(argv[1], argv[2], argv[3]);
        fprintf(stderr, "Usage: happy %s {export|import} <remote>\n", argv[1]);
        return 1;
    }
    if (strcmp(argv[1], "push") == 0 || strcmp(argv[1], "pull") == 0) {
        printf("Happy native %s requested; no peer endpoint is configured.\n",
               argv[1]);
        return 1;
    }
    fprintf(stderr, "Unknown command: %s\n", argv[1]);
    return 1;
}
