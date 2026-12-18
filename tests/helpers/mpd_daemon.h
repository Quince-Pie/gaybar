#ifndef GAYBAR_TEST_MPD_DAEMON_H
#define GAYBAR_TEST_MPD_DAEMON_H
#include "../support.h"
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <string.h>
#include <sys/prctl.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <unistd.h>

struct mpd_daemon {
    pid_t pid;
    int control;
    char response[4096];
};
static void mpd_line(struct mpd_daemon *d, char *line, size_t capacity)
{
    size_t length = 0;
    do {
        CHECK(length + 1 < capacity);
        struct pollfd p = {d->control, POLLIN, 0};
        CHECK(poll(&p, 1, 5000) == 1 && recv(d->control, line + length, 1, 0) == 1);
    } while (line[length++] != '\n');
    line[length] = 0;
}
static void mpd_request(struct mpd_daemon *d, const char *command)
{
    size_t length = strlen(command), offset = 0;
    while (offset < length) {
        ssize_t n = send(d->control, command + offset, length - offset, MSG_NOSIGNAL);
        CHECK(n > 0);
        offset += (size_t)n;
    }
    d->response[0] = 0;
    offset = 0;
    for (;;) {
        char line[1024];
        mpd_line(d, line, sizeof(line));
        if (!strcmp(line, "OK\n"))
            return;
        CHECK(strncmp(line, "ACK ", 4));
        length = strlen(line);
        CHECK(offset + length < sizeof(d->response));
        memcpy(d->response + offset, line, length + 1);
        offset += length;
    }
}
static struct mpd_daemon mpd_start(int root, const char *directory, const char *program, bool music,
                                   bool log_connections)
{
    int config = openat(root, "mpd.conf", O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
    if (music)
        CHECK(config >= 0 &&
              dprintf(config, "music_directory \"%s/music\"\ndb_file \"%s/database\"\n", directory,
                      directory) > 0);
    CHECK(config >= 0 &&
          dprintf(config,
                  "bind_to_address \"%s/socket\"\nzeroconf_enabled \"no\"\n"
                  "default_permissions \"\"\nlocal_permissions \"\"\n"
                  "password \"secret@read,add,control,admin\"\naudio_output {\n"
                  " type \"null\"\n name \"controls\"\n mixer_type \"software\"\n}\n",
                  directory) > 0 &&
          !close(config));
    char config_path[256];
    struct sockaddr_un address = {.sun_family = AF_UNIX};
    CHECK(snprintf(config_path, sizeof(config_path), "%s/mpd.conf", directory) > 0 &&
          snprintf(address.sun_path, sizeof(address.sun_path), "%s/socket", directory) > 0);
    int log = openat(root, "mpd.log", O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
    CHECK(log >= 0);
    pid_t parent = getpid();
    struct mpd_daemon d = {.pid = fork(), .control = -1};
    CHECK(d.pid >= 0);
    if (!d.pid) {
        if (prctl(PR_SET_PDEATHSIG, SIGKILL) || getppid() != parent ||
            dup2(log, STDOUT_FILENO) < 0 || dup2(log, STDERR_FILENO) < 0)
            _exit(70);
        if (log_connections)
            execlp(program, program, "--no-daemon", "--stderr", "--verbose", config_path,
                   (char *)nullptr);
        else
            execlp(program, program, "--no-daemon", "--stderr", config_path, (char *)nullptr);
        _exit(70);
    }
    CHECK(!close(log));
    uint64_t end = test_deadline();
    for (;;) {
        CHECK(test_now() < end);
        d.control = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
        CHECK(d.control >= 0);
        if (!connect(d.control, (void *)&address, sizeof(address)))
            break;
        int saved = errno, status;
        CHECK(!close(d.control));
        if (waitpid(d.pid, &status, WNOHANG)) {
            fprintf(stderr, "MPD startup failed; log: %s/mpd.log\n", directory);
            CHECK(false);
        }
        CHECK(saved == ENOENT || saved == ECONNREFUSED);
        struct timespec delay = {.tv_nsec = 1'000'000};
        nanosleep(&delay, nullptr);
    }
    char greeting[128];
    mpd_line(&d, greeting, sizeof(greeting));
    CHECK(!strncmp(greeting, "OK MPD ", 7));
    mpd_request(&d, "password \"secret\"\n");
    mpd_request(&d, "newpartition \"room\"\n");
    mpd_request(&d, "partition \"room\"\n");
    mpd_request(&d, "moveoutput \"controls\"\n");
    mpd_request(&d, "setvol 100\n");
    mpd_request(&d, "status\n");
    CHECK(strstr(d.response, "volume: 100\n"));
    int password = openat(root, "password", O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
    CHECK(password >= 0 && write(password, "secret\n", 7) == 7 && !close(password));
    if (music) {
        mpd_request(&d, "update\n");
        uint64_t deadline = test_deadline();
        do {
            CHECK(test_now() < deadline);
            mpd_request(&d, "status\n");
        } while (strstr(d.response, "updating_db:"));
        mpd_request(&d, "add \"fixture.wav\"\n");
        mpd_request(&d, "play\n");
    }
    return d;
}
static void mpd_stop(struct mpd_daemon *d)
{
    CHECK(!close(d->control) && !kill(d->pid, SIGTERM));
    int status;
    CHECK(waitpid(d->pid, &status, 0) == d->pid && WIFEXITED(status) && !WEXITSTATUS(status));
}
#endif
