#include "transfer.h"
#include <stdlib.h>
#include <string.h>
#include <stdio.h>
#include <errno.h>
#include <ctype.h>
int main(int argc, char **argv)
{
    int sender, cc = SSCP_CC_AIMD, flows = 1;
    uint64_t bytes = UINT64_C(1073741824);
    uint32_t seconds = 0;
    uint64_t amount = 0;
    uint16_t base_port = 6000;
    char *end;
    const char *file_path = NULL;
    const char *peer_ip = "127.0.0.1";
    const char *mode = "aimd";
    int i, pos = 0;
    const char *pos_args[4] = {NULL, NULL, NULL, NULL};

    for (i = 1; i < argc; ++i) {
        if (!strcmp(argv[i], "--file")) {
            if (++i >= argc) goto usage;
            file_path = argv[i];
        } else if (!strcmp(argv[i], "--port")) {
            unsigned long p;
            if (++i >= argc) goto usage;
            p = strtoul(argv[i], &end, 10);
            if (*end || p < 1024 || p > 64000) goto usage;
            base_port = (uint16_t)p;
        } else if (!strcmp(argv[i], "--seconds")) {
            unsigned long s;
            if (++i >= argc) goto usage;
            s = strtoul(argv[i], &end, 10);
            if (*end || !s || s > 86400) goto usage;
            seconds = (uint32_t)s;
        } else if (pos < 4) {
            pos_args[pos++] = argv[i];
        } else {
            goto usage;
        }
    }
    if (pos < 1 || (strcmp(pos_args[0], "A") && strcmp(pos_args[0], "B"))) goto usage;
    sender = !strcmp(pos_args[0], "A");
    if (pos >= 2) peer_ip = pos_args[1];
    if (pos >= 4) mode = pos_args[3];
    if (pos >= 3) {
        errno = 0;
        amount = strtoull(pos_args[2], &end, 10);
        if (errno || !isdigit((unsigned char)pos_args[2][0]) || *end || !amount) goto usage;
    }
    if (file_path && seconds) goto usage;
    if (!strcmp(mode, "prob-prob") || !strcmp(mode, "prob-aimd")) {
        if (file_path) goto usage;
        flows = 2; cc = SSCP_CC_PROB;
        if (pos >= 3 && !seconds) {
            if (amount > 86400) goto usage;
            seconds = (uint32_t)amount;
        } else if (!seconds) {
            seconds = 300;
        }
    } else {
        if (!strcmp(mode, "prob")) cc = SSCP_CC_PROB;
        else if (!strcmp(mode, "cubic")) cc = SSCP_CC_CUBIC;
        else if (strcmp(mode, "aimd") && strcmp(mode, "pacing")) goto usage;
        if (pos >= 3 && !seconds) bytes = amount;
        if (!bytes && !seconds) goto usage;
    }
    setvbuf(stdout, NULL, _IONBF, 0);
    return transfer_udp_run(sender, peer_ip, bytes, cc, flows, seconds,
                            !strcmp(mode, "prob-aimd"), file_path, base_port);
usage:
    fprintf(stderr, "usage: %s A|B [peer-ip] [bytes|seconds] [aimd|prob|cubic|pacing|prob-prob|prob-aimd] [--file path] [--port N] [--seconds S]\n", argv[0]);
    return 2;
}
