#ifndef IN_CKSUM_H
#define IN_CKSUM_H

#include <string.h>

static inline unsigned short in_checksum(const void *b, int len)
{
    const unsigned char *p = (const unsigned char *)b;
    unsigned int sum = 0;
    unsigned short word;

    for (; len > 1; len -= 2) {
        memcpy(&word, p, sizeof(word));
        sum += word;
        p += 2;
    }
    if (len) {
        word = 0;
        memcpy(&word, p, 1);
        sum += word;
    }
    while (sum >> 16) {
        sum = (sum & 0xFFFF) + (sum >> 16);
    }

    return (unsigned short)(~sum);
}

#endif