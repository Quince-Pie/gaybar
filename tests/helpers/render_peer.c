#include "support.h"
#include "worker/channel.h"
#include <fcntl.h>
#include <signal.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

int main(int argc, char **argv)
{
    pid_t parent;
    struct gb_worker_header header;
    uint8_t prefix[GB_WORKER_LIMIT_BYTES];
    struct gb_native_limits native;
    CHECK(gb_child_parent(argc, argv, &parent) == 0 &&
          gb_child_bootstrap(parent, &header, prefix, &native) == 0 &&
          (gb_get_u32(prefix + 20) == GB_WORKER_RENDERER ||
           gb_get_u32(prefix + 20) == GB_WORKER_GRAPHITE) &&
          native.resource_bytes);
    header.type = GB_WORKER_READY;
    CHECK(gb_child_reply(&header, nullptr, 0, nullptr) == 0);
    int retained = -1;
    uint64_t sequence = 0;
    for (;;) {
        uint8_t encoded[GB_WORKER_HEADER_BYTES];
        int fd;
        CHECK(gb_child_receive_resource(encoded, sizeof(encoded), &fd) == 0 &&
              gb_worker_decode(encoded, &header) == 0 && header.sequence == ++sequence);
        if (header.type == GB_WORKER_STOP) {
            CHECK(!header.length && fd < 0);
            if (retained >= 0)
                CHECK(close(retained) == 0);
            return 0;
        }
        CHECK((header.type == GB_WORKER_RESOURCE && fd >= 0) ||
              (header.type == GB_WORKER_INVOKE && fd < 0));
        CHECK(header.length && header.length <= gb_get_u32(prefix + 8));
        uint8_t mode;
        CHECK(gb_child_receive_resource(&mode, 1, nullptr) == 0);
        if (mode >= 20 && mode <= 25) {
            CHECK(header.length == 1 && fd < 0);
            struct gb_worker_header event = header;
            event.type = GB_WORKER_GPU_LOSS;
            event.sequence += mode == 22;
            event.epoch += mode == 25;
            uint8_t body[20];
            gb_put_u32(body, 16);
            gb_put_u64(body + 4, 7);
            gb_put_u64(body + 12, mode == 24 ? 0 : 1);
            CHECK(!gb_child_reply(&event, body, sizeof(body), nullptr));
            if (mode != 20)
                for (;;)
                    pause();
            gb_put_u64(body + 4, 9);
            CHECK(!gb_child_reply(&event, body, sizeof(body), nullptr));
            uint8_t result[] = {1, 0, 0, 0, 'R'};
            header.type = GB_WORKER_RESULT;
            CHECK(!gb_child_reply(&header, result, sizeof(result), nullptr));
            continue;
        }
        if (fd >= 0) {
            CHECK(fcntl(fd, F_GETFD) & FD_CLOEXEC);
            if (retained >= 0)
                CHECK(close(retained) == 0);
            retained = fd;
        }
        CHECK(retained >= 0);
        struct stat info;
        uint8_t last;
        CHECK(fstat(retained, &info) == 0 && info.st_size > 0 &&
              pread(retained, &last, 1, info.st_size - 1) == 1);
        uint8_t result[24] = {};
        gb_put_u32(result, 20);
        gb_put_u64(result + 4, sequence);
        gb_put_u64(result + 12, (uint64_t)info.st_size);
        gb_put_u32(result + 20, last);
        header.type = GB_WORKER_RESULT;
        if (mode == 2) {
            CHECK(gb_child_reply(&header, result, sizeof(result), nullptr) == 0);
            for (;;)
                pause();
        }
        if (mode == 3)
            for (;;)
                pause();
        if (mode == 4)
            return 0;
        uint32_t left = header.length - 1, position = 1;
        while (left) {
            uint8_t chunk[4096];
            uint32_t n = left < sizeof(chunk) ? left : sizeof(chunk);
            CHECK(gb_child_receive_resource(chunk, n, nullptr) == 0);
            for (uint32_t i = 0; i < n; ++i)
                CHECK(chunk[i] == (uint8_t)((position + i) * 17));
            left -= n;
            position += n;
        }
        CHECK(gb_child_reply(&header, result, sizeof(result), nullptr) == 0);
    }
}
